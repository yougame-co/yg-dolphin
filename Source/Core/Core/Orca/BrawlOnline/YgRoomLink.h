// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// BO mode's link to the other player, as the "orca" session backend (OrcaLink.h) uses it:
//   control messages: whole messages of any bytes (JSON, a packed save), reliable and in order;
//   session packets: Orca's direct packets, one at a time, late ones dropped.
//
// PeerLink is that surface. OrcaLink has two: the core's ENet connection (its loopback tests,
// ORCA_TEST_BO_SESSION_LINK) and, on the YouGame network (ORCA_BO_YOUGAME), YgRoomLink: the match's
// YouGame room, through the app's network broker (YgNet.h).
//
// YgRoomLink's wire, on the room's relay (rooms/src/index.ts, case "msg"; web/public/sdk.js
// room.send): everything goes as
//   {"t":"msg","d":"<kind><payload>","to":"<the other player's id>"}
// and arrives as {"t":"msg","from":"<sender's id>","d":...}. Frames from anyone but the other
// player are ignored. `d` is a string:
//   "s<b64>[.<b64>...]"  session packets, each base64 (standard, padded); the packets queued when
//                        a frame goes out share it
//   "c<i>/<n>:<b64>"     chunk i (from 0) of n of one control message, base64. The relay is one
//                        WebSocket, so chunks come in order; a chunk out of order drops the message
//                        it belongs to
// The room's own frames: {"t":"leave","player":{"id"}} for the other player (or the connection
// closing) is the link going down.
//
// Caps (YouGame docs/NATIVE_NET.md "Caps"): text frames only, 16384 bytes a message, 120 messages
// and 256 KB a second per connection (token buckets, 5 s and 2 s of burst). YgRoomLink keeps every
// frame at 12 KB or less and spends from its own buckets (100 a second and 200 KB a second, one
// second of burst each), so neither the broker nor the room ever refuses it (rate_messages,
// rate_bytes) or closes it (1008).

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Orca/BrawlOnline/YgNet.h"
#include "Core/Orca/Engine/MatchTypes.h"

namespace Orca::BoMode
{
// The link to the other player, as OrcaLink uses it. Any thread.
class PeerLink
{
public:
  virtual ~PeerLink() = default;
  // One whole message, any bytes; reliable and in order.
  virtual void SendControl(std::string message) = 0;
  // One session packet; may be lost (and is, when it can't go out in time).
  virtual void SendSession(std::string packet) = 0;
  // The messages and packets received since the last call, oldest first.
  virtual std::vector<std::string> TakeControl() = 0;
  virtual std::vector<std::string> TakeSession() = 0;
  // The next control message, waiting at most `timeout`; nullopt when none came or the link went
  // down with none waiting.
  virtual std::optional<std::string> WaitControl(std::chrono::milliseconds timeout) = 0;
  virtual bool Connected() const = 0;
  // A control message is waiting to be taken.
  virtual bool ControlWaiting() const = 0;
};

// Standard base64 with padding.
std::string Base64Encode(std::string_view bytes);
// nullopt when `text` isn't canonical padded base64.
std::optional<std::string> Base64Decode(std::string_view text);

// Two token buckets, messages and bytes, both full at the start.
class YgSendBudget
{
public:
  using Clock = std::chrono::steady_clock;

  YgSendBudget(double messages_per_second, double message_burst, double bytes_per_second,
               double byte_burst);

  // Spends one message of `bytes` at `now` when both buckets hold it; otherwise spends nothing.
  bool TrySpend(size_t bytes, Clock::time_point now);

private:
  void Refill(Clock::time_point now);

  double m_message_rate;
  double m_message_burst;
  double m_byte_rate;
  double m_byte_burst;
  double m_messages;
  double m_bytes;
  std::optional<Clock::time_point> m_at;
};

class YgRoomLink final : public PeerLink
{
public:
  using Clock = std::chrono::steady_clock;

  struct Options
  {
    double messages_per_second = 100;
    double message_burst = 100;
    double bytes_per_second = 200.0 * 1024;
    double byte_burst = 200.0 * 1024;
    // A frame's whole text, at most.
    size_t max_frame = 12 * 1024;
    // A received control message, at most (a packed save is capped at 64 MiB before packing).
    size_t max_control = 80u << 20;
    // Session packets still waiting this long (the budget was spent) are dropped, not sent late.
    std::chrono::milliseconds session_max_age{250};
    // Session packets waiting, at most; the oldest go first.
    size_t max_session_queue = 256;
    // Received session packets kept untaken, at most; the oldest go first.
    size_t max_session_inbox = 4096;
    // Close: how long the control messages still queued may take to go out first.
    std::chrono::milliseconds close_flush{3000};
  };

  struct Stats
  {
    u64 frames_sent = 0;
    u64 bytes_sent = 0;
    u64 session_sent = 0;
    u64 session_dropped = 0;
    u64 control_sent = 0;
    u64 control_received = 0;
    u64 session_received = 0;
    // Frames ignored: from someone else, or not ours.
    u64 ignored = 0;
    // Our frames that didn't decode, and control chunks out of order.
    u64 malformed = 0;
    // Frames lost on the way out: the broker refused them (its error events) or none could be
    // written.
    u64 errors = 0;
  };

  // The room's connection (from TakeRoom), this player's room id and the other player's. Starts
  // reading the connection at once: everything already in its inbox (the welcome and whatever the
  // other player sent early) is read first.
  YgRoomLink(std::shared_ptr<YgConn> conn, std::string my_id, std::string peer_id);
  YgRoomLink(std::shared_ptr<YgConn> conn, std::string my_id, std::string peer_id,
             Options options);
  // Stops reading and closes the connection (without waiting for what is queued).
  ~YgRoomLink() override;
  YgRoomLink(const YgRoomLink&) = delete;
  YgRoomLink& operator=(const YgRoomLink&) = delete;

  void SendControl(std::string message) override;
  void SendSession(std::string packet) override;
  std::vector<std::string> TakeControl() override;
  std::vector<std::string> TakeSession() override;
  std::optional<std::string> WaitControl(std::chrono::milliseconds timeout) override;
  bool Connected() const override;
  bool ControlWaiting() const override;

  // A frame of the room's own (`finish`), sent as it is, in order with the control messages and
  // from the same budget. Must be at most max_frame.
  bool SendRoomFrame(std::string text);
  // Sends the control messages and room frames still queued (at most close_flush), drops the
  // session packets, then closes the room's connection. Returns at once.
  void Close(std::string reason);

  const std::string& MyId() const { return m_my_id; }
  const std::string& PeerId() const { return m_peer_id; }
  // Why the link went down; empty while it is up.
  std::string DownReason() const;
  Stats GetStats() const;

  // A frame's text: {"t":"msg","d":"<d>","to":<to_json>}. `d` must need no JSON escaping (ours
  // are kind letters, digits, '/', ':', '.' and base64).
  static std::string MsgFrame(std::string_view to_json, std::string_view d);

private:
  void Run();
  void Handle(const YgEvent& event);
  void HandleFrame(const std::string& text);
  void HandleControlChunk(std::string_view payload);
  // Sends what the budget allows now. Any thread.
  void Flush();
  void Down(std::string reason);
  // The longest raw control chunk whose frame fits max_frame, whatever its index and count.
  size_t ChunkRaw() const;

  const std::shared_ptr<YgConn> m_conn;
  const std::string m_my_id;
  const std::string m_peer_id;
  // The other player's id as JSON text, for "to".
  const std::string m_to_json;
  const Options m_options;

  // Outgoing, and the budget: Flush holds it while it sends.
  mutable std::mutex m_out_mutex;
  YgSendBudget m_budget;
  // Frames that go in order (control chunks, room frames), whole texts.
  std::deque<std::string> m_ordered;
  // Session packets as base64, with when they were queued.
  std::deque<std::pair<Clock::time_point, std::string>> m_session_out;
  std::optional<std::string> m_close_reason;
  Clock::time_point m_close_by{};
  bool m_conn_closed = false;

  // Incoming.
  mutable std::mutex m_in_mutex;
  std::condition_variable m_arrived;
  std::deque<std::string> m_control_in;
  std::deque<std::string> m_session_in;
  // The control message being put together: its chunk count, the next chunk's index, the bytes.
  size_t m_rx_count = 0;
  size_t m_rx_next = 0;
  std::string m_rx_buffer;
  std::string m_down_reason;
  std::atomic<bool> m_connected{true};

  mutable std::mutex m_stats_mutex;
  Stats m_stats;

  std::atomic<bool> m_stop{false};
  std::thread m_thread;
};

// A Ranked match's report to its room (rooms/src/index.ts, case "finish"; sdk.js room.finish sends
// the same frame): {"t":"finish","winner":"<the winner's room player id>"}. Each seat reports from
// its own view and the room rates the match once both reports name the same winner; with no
// report (a disconnect or a desync first) the room voids the match. Any thread.
class RankedFinish
{
public:
  // A new match on `link`: only a `ranked` one is reported. Forgets the last match's report.
  void Begin(const std::shared_ptr<YgRoomLink>& link, bool ranked);
  // The match on `link` is over (its room is being left).
  void End(const std::shared_ptr<YgRoomLink>& link);
  // This seat's report, once per match: the local player won (`i_won`) or the other player did.
  // False with no Ranked match, once already reported, or when the room is gone.
  bool Report(bool i_won);

  // The frame for the winner's room player id.
  static std::string FinishFrame(const std::string& winner_id);

private:
  std::mutex m_mutex;
  std::weak_ptr<YgRoomLink> m_link;
  bool m_ranked = false;
  bool m_reported = false;
};

// Who won a Ranked match, from the games Orca's results reader confirmed (Games/Brawl/Results.h:
// Judge over ResultsTracker::Confirm, the same final frames on both machines): the first game with
// a winner. A draw or a void game (no contest, not exactly two humans on ports 1 and 2) rates
// nothing; a later game decides. Seat s plays port s. True when `local_seat` won, nullopt while
// no game in `games` has a winner.
std::optional<bool> RankedWinFromGames(const std::vector<Orca::Engine::GameResult>& games,
                                       int local_seat);
}  // namespace Orca::BoMode
