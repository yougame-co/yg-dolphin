// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// ORCA_BO_YOUGAME: BO mode online through the YouGame app's network broker (docs/NATIVE_NET.md in
// the YouGame repo, "net": "yougame"). Orca runs with no network of its own; the app opens
// WebSocket connections to YouGame's rooms server for it, over the stdio bridge (Orca/Bridge.h):
//   netOpen {ticket, room?} -> {conn}; netSend {conn, data}; netClose {conn, code?, reason?};
//   pushes {type: "net", conn, event: "open" | "message" | "error" | "close", ...}.
//
// YgNet: the requests and the dispatch of connection events to their YgConn, by connection id.
// YgConn: one connection, with a thread-safe inbox of its events.
// YgQueue: one search, start to finish: a ticket (mpTicket), YouGame's queue (/match), the match's
// room (/room/<code>), until the room's welcome and the other player are there.
//
// This header carries none of the core's headers: Orca's own files include it.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <picojson.h>

#include "Common/CommonTypes.h"

namespace Orca::BoMode
{
class YgConn;

// One event of a connection, as the app pushed it.
struct YgEvent
{
  enum class Kind
  {
    Open,
    Message,
    Error,
    Close,
  };
  Kind kind = Kind::Message;
  // Message: the frame's text.
  std::string data;
  // Error: the broker's code (too_large, refused, unreachable, ...) and its fixed words.
  std::string code;
  std::string message;
  // Close: the WebSocket close code and reason.
  int close_code = 0;
  std::string reason;
};

// A refused request: the app's code when it gave one (rate_opens, unavailable, offline,
// update_required, ranked_signed_out, ...; "timeout" when no answer came, "cancelled" when the
// caller gave up) and its words.
struct YgRefusal
{
  std::string code;
  std::string error;
};

// The requests and the connections' events. The bridge's own (Bridge()) lives for the whole run;
// a test makes its own with fake requests and feeds OnPush itself.
class YgNet
{
public:
  // Sends a request and waits for its answer ({ok, result} or {ok: false, error, code?}); nullopt
  // when none came in `timeout` or `cancelled` said so. Orca::Bridge::Request's shape.
  using RequestFn = std::function<std::optional<picojson::object>(
      picojson::object, std::chrono::milliseconds, const std::function<bool()>&)>;
  // Sends a request and doesn't wait for its answer (Orca::Bridge::SendNoReply's shape).
  using SendFn = std::function<bool(picojson::object)>;

  YgNet(RequestFn request, SendFn send_no_reply);
  ~YgNet();
  YgNet(const YgNet&) = delete;
  YgNet& operator=(const YgNet&) = delete;

  // Through Orca::Bridge: its requests, and its net listener (set on the first call) feeding
  // OnPush. Never destroyed.
  static YgNet& OverBridge();

  // A {type: "net", conn, event, ...} push. Any thread (the bridge's stdin thread); quick, never
  // blocks on the bridge. Events of one connection reach it in the order they come here. The send
  // function may be called from inside it (a connection closing itself), so a fake one must not
  // call OnPush back on the same thread.
  void OnPush(const picojson::object& push);

  struct Stats
  {
    // Events handed to a connection.
    u64 delivered = 0;
    // Events held for a connection whose netOpen answer hadn't come yet (an answer and its pushes
    // can come in either order), and events for a connection nobody here opened (dropped).
    u64 held = 0;
    u64 unknown = 0;
    // Pushes that weren't a well-formed event.
    u64 malformed = 0;
  };
  Stats GetStats() const;

private:
  friend class YgConn;
  friend class YgQueue;

  // netOpen's bookkeeping: an open is in flight from BeginOpen to EndOpen; Register (between them)
  // makes `id` the connection's and hands it the events held for it.
  void BeginOpen();
  void Register(int id, const std::shared_ptr<YgConn>& conn);
  void EndOpen();
  void Unregister(int id);

  RequestFn m_request;
  SendFn m_send;

  mutable std::mutex m_mutex;
  std::map<int, std::weak_ptr<YgConn>> m_conns;
  int m_opening = 0;
  // Events held while an open is in flight: (connection id, event), oldest first.
  std::deque<std::pair<int, YgEvent>> m_held;
  size_t m_held_bytes = 0;
  Stats m_stats;
};

// One brokered connection. Any thread may send, close or read its inbox; events come in on the
// bridge's thread. Destroying it closes it (if it is still open) and forgets its id.
class YgConn
{
public:
  // netOpen with `ticket` (and `room`, a queue's matched room code, when not empty), waiting at
  // most `timeout` for the app's answer. nullptr when refused (`refusal` says why, when given).
  // The connection is up once its Open event comes (IsOpen); events may already be waiting.
  // Not cancellable: the broker answers at once, and an answer given up on would leave a
  // connection open in the app that nothing here could close.
  static std::shared_ptr<YgConn> Open(YgNet& net, const std::string& ticket,
                                      const std::string& room, std::chrono::milliseconds timeout,
                                      YgRefusal* refusal = nullptr);

  ~YgConn();
  YgConn(const YgConn&) = delete;
  YgConn& operator=(const YgConn&) = delete;

  int Id() const { return m_id; }
  // The Open event came, and neither a Close event nor Close() since.
  bool IsOpen() const { return m_open && !m_closing && !m_closed; }
  // The Close event came: nothing more will.
  bool IsClosed() const { return m_closed; }
  // The Close event's code and reason, once IsClosed (0 and empty before). Readers that see
  // IsClosed before they get to the event itself still know why.
  std::pair<int, std::string> CloseStatus() const;

  // One text frame, at most MAX_MESSAGE bytes, sent without waiting for the app's answer (a
  // refusal comes back as an Error event). False when it wasn't sent: not open yet, closed or
  // closing, too long, or no bridge.
  bool Send(std::string_view text);
  // netClose; the Close event follows. Once only; any thread.
  void Close(int code = 1000, std::string reason = {});

  // The oldest waiting event, or nullopt.
  std::optional<YgEvent> Pop();
  // The oldest waiting event, waiting at most `timeout` for one.
  std::optional<YgEvent> WaitEvent(std::chrono::milliseconds timeout);
  // Puts events read off this connection back at the front of its inbox, in their order: a reader
  // that looked at the first frames (YgQueue, for the room's welcome) hands the stream on whole.
  void PutBack(std::vector<YgEvent> events);
  size_t Waiting() const;

  // The broker's cap on one message to a room (NATIVE_NET.md Caps).
  static constexpr size_t MAX_MESSAGE = 16384;
  // Events kept unread at most; past it the connection is closed rather than grow (a reader that
  // stopped reading). The relay's own rate (120 a second per player) fills it in about a minute.
  static constexpr size_t MAX_INBOX = 8192;

private:
  friend class YgNet;
  explicit YgConn(YgNet& net) : m_net(net) {}
  // From YgNet, on the bridge's thread (or the opener's, for held events).
  void Deliver(YgEvent event);

  YgNet& m_net;
  int m_id = 0;
  std::atomic<bool> m_open{false};
  std::atomic<bool> m_closing{false};
  std::atomic<bool> m_closed{false};
  std::atomic<bool> m_overflowed{false};

  mutable std::mutex m_mutex;
  std::condition_variable m_wake;
  std::deque<YgEvent> m_inbox;
  int m_close_code = 0;
  std::string m_close_reason;
};

// The match id BO mode's matchmaking hands on (the room's code) -> its room's connection, for the
// session backend to take (OrcaLink). At most a few kept; an old one dropped is closed.
void KeepRoom(const std::string& match_id, std::shared_ptr<YgConn> conn);
std::shared_ptr<YgConn> TakeRoom(const std::string& match_id);

// Direct: the room code two players reach from their own connect codes, whichever typed whose:
// "bo" + 10 base-36 digits of FNV-1a-64 over the two normalized codes, sorted. Empty when either
// code is empty after normalizing (upper case, spaces dropped).
std::string DirectRoomCode(std::string_view mine, std::string_view theirs);

// One search on YouGame: a 1v1 queue (Unranked, Ranked) or a Direct match. Runs on its own thread
// (Start) or on the caller's (Run); Cancel from any thread.
//
//   Minting  mpTicket {players: 2, mode, ranked, lobby: {compatibility}} (Direct: room: DirectRoomCode)
//   Queued   netOpen {ticket} on /match, until {"t":"matched","room","slot"}; that connection
//            is closed (the server closes it too)
//   Joining  netOpen {ticket, room} (a Direct or room ticket opens its own room, no room field),
//            until the room's welcome and the other player are in it
//   Ready    TakeMatched() has the room's connection, with every event read so far put back
// or Error (ErrorMessage: plain words for the player; ErrorCode: the code behind them) or
// Cancelled.
class YgQueue
{
public:
  enum class Kind
  {
    Unranked,
    Ranked,
    Direct,
  };
  enum class State
  {
    Idle,
    Minting,
    Queued,
    Joining,
    Ready,
    Error,
    Cancelled,
  };
  struct Params
  {
    Kind kind = Kind::Unranked;
    // The pool's compatibility (lobby.compatibility): builds that can't play each other never
    // meet. DefaultCompatibility() unless a caller knows better.
    std::string compatibility;
    // Direct: the private room both players meet in (DirectRoomCode), 6-12 of [a-z0-9].
    std::string direct;
    std::chrono::milliseconds mint_timeout{30000};
    std::chrono::milliseconds open_timeout{15000};
    // How long the room may take to show its welcome and the other player.
    std::chrono::milliseconds room_timeout{60000};
    // A queue ticket older than this when the match is found is minted again for the room (the
    // web SDK mints one every time; tickets last five minutes).
    std::chrono::milliseconds remint_after{180000};
    // Also cancels the search when it says so (checked as often as Cancel()).
    std::function<bool()> cancelled;
  };
  struct Matched
  {
    std::string room;
    // 0 or 1: the queue's slot (0 waited longest and hosts); Direct: 0 for the room's host.
    int slot = 0;
    std::string my_id;
    std::string my_name;
    std::string peer_id;
    std::string peer_name;
    std::shared_ptr<YgConn> conn;
  };

  YgQueue(YgNet& net, Params params);
  // Cancels and waits for Start's thread.
  ~YgQueue();
  YgQueue(const YgQueue&) = delete;
  YgQueue& operator=(const YgQueue&) = delete;

  // ORCA_BO_COMPAT, or "bo-orca-1".
  static std::string DefaultCompatibility();
  static const char* StateName(State state);

  // Called on the search's thread at each change, before GetState says it.
  void SetStateListener(std::function<void(State)> listener);
  // Runs the search on a thread of its own. Once.
  void Start();
  // Runs the search here, until Ready, Error or Cancelled. Once.
  void Run();
  // Stops the search and closes whatever connection it has open (not one already handed over).
  void Cancel();

  State GetState() const { return m_state.load(); }
  std::string ErrorMessage() const;
  std::string ErrorCode() const;
  // Ready: the match, once (its connection then belongs to the caller).
  std::optional<Matched> TakeMatched();
  // The mpTicket answer's result (diagnostics), null before.
  picojson::value LastTicket() const;
  int Tickets() const { return m_tickets.load(); }

private:
  bool Cancelled() const;
  void SetState(State state);
  void Fail(std::string code, std::string message);
  // mpTicket: the ticket and the answer's room (empty for a queue ticket); nullopt when refused
  // or cancelled (`refusal` says which).
  std::optional<std::pair<std::string, std::string>> Mint(YgRefusal* refusal);
  // A refused ticket or connection: Cancelled when the search was cancelled, else Error.
  void Refused(const YgRefusal& refusal, const char* fallback);
  std::shared_ptr<YgConn> OpenConn(const std::string& ticket, const std::string& room);
  void SetCurrent(std::shared_ptr<YgConn> conn);
  // Queued: until matched; false when the search ended (the state is then set).
  bool AwaitMatched(const std::shared_ptr<YgConn>& conn, std::string* room, int* slot);
  // Joining: until the welcome and the peer; false when the search ended. `slot` -1: from the
  // room's host (Direct).
  bool AwaitRoom(const std::shared_ptr<YgConn>& conn, std::string room, int slot);
  // The connection closed (or was given up on) before the search was through.
  void Lost(const std::string& error_code, const std::string& error_message,
            const YgEvent& close, bool queue);

  YgNet& m_net;
  Params m_params;
  std::atomic<State> m_state{State::Idle};
  std::atomic<bool> m_cancel{false};
  std::atomic<bool> m_ran{false};
  std::atomic<int> m_tickets{0};
  std::thread m_thread;
  std::function<void(State)> m_listener;

  mutable std::mutex m_mutex;  // guards the fields below
  std::string m_error_code;
  std::string m_error_message;
  std::optional<Matched> m_matched;
  picojson::value m_last_ticket;
  // The mpTicket answer's player name.
  std::string m_ticket_name;
  std::shared_ptr<YgConn> m_current;
};

// The player-facing words for a refused ticket or connection: the code's own when it has some,
// else `fallback` (the app's own words when it sent any).
std::string YgRefusalWords(const std::string& code, const std::string& fallback);

// Tests: the YgNet BO mode's matchmaking uses in place of YgNet::Bridge() (nullptr: the bridge's).
void SetNetForTests(YgNet* net);
YgNet& ActiveNet();
}  // namespace Orca::BoMode
