// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/YouGameMatch.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <picojson.h>

#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Common/Thread.h"
#include "Common/Version.h"
#include "Core/Host.h"
#include "Core/Omc/Match.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/SafeJson.h"
#include "omc/brawl_pplus0.h"

// The implementations live in this translation unit only.
#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#define YOUGAME_IMPLEMENTATION
#include <yougame.h>
#define YGNET_IMPLEMENTATION
#include <yougame_net.h>
#include <online/yougame_online.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace Omc::YouGame
{
namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// Who can meet in the queue: only copies that send the same text. It stands for what makes two copies
// able to play each other, not for the program, so different projects' builds share one pool.
constexpr const char* POOL = "omc-0:pplus";

constexpr auto TICK = 10ms;
constexpr auto PING = 5s;
constexpr auto HELLO = 5s;
constexpr int HELLO_TRIES = 6;
// A ticket older than this is asked again before it opens the match's room.
constexpr auto TICKET_FRESH = 180s;
// A search whose connection dropped after this long carries on with a new one.
constexpr auto SEARCH_KEPT = 10s;
// An opponent the queue found who never arrives.
constexpr auto OPPONENT = 60s;
// The app gives up on a link by itself before this.
constexpr auto LINK_WAIT = 22s;
// A link outlives its room's connection by this long.
constexpr auto REJOIN = 20s;
constexpr auto REJOIN_WAIT = 1500ms;

// The messages between the two copies, through the room: {"k": kind, "v": text}.
constexpr const char* WANT = "want";      // player 1 is here and has no join code yet
constexpr const char* CODE = "code";      // player 0's join code
constexpr const char* GOT = "got";        // player 1 has it
constexpr const char* FAILED = "failed";  // player 0 could not make a code
constexpr const char* LINK = "link";      // whether this copy has a working link
constexpr const char* YES = "yes";
constexpr const char* NO = "no";

picojson::object Parse(std::string_view json)
{
  picojson::value value;
  if (!Orca::Json::ParseJson(std::string(json), &value, Orca::Json::NumberPolicy::Finite) ||
      !value.is<picojson::object>())
  {
    return {};
  }
  return value.get<picojson::object>();
}

template <typename T>
T Get(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  return it != object.end() && it->second.is<T>() ? it->second.get<T>() : T{};
}

std::string Text(const picojson::object& object, const char* key)
{
  return Get<std::string>(object, key);
}

picojson::value Value(const char* text)
{
  return picojson::value(std::string(text));
}

std::string Write(picojson::object object)
{
  return picojson::value(std::move(object)).serialize();
}

picojson::object TicketRequest()
{
  picojson::object lobby;
  lobby["version"] = picojson::value(1.0);
  lobby["minPlayers"] = picojson::value(2.0);
  lobby["maxLocalPlayers"] = picojson::value(1.0);
  lobby["compatibility"] = Value(POOL);
  picojson::object request;
  request["players"] = picojson::value(2.0);
  request["mode"] = Value("unranked");
  request["ranked"] = picojson::value(false);
  request["lobby"] = picojson::value(std::move(lobby));
  return request;
}

// What to tell the player. YouGame's own words when it gave some.
std::string Words(std::string_view code, std::string error)
{
  if (code == "notAvailable" || code == "noAnswer")
    return "Open the YouGame app, then try again.";
  if (code == "search_replaced" || code == "replaced")
    return "You're searching from another window.";
  if (code == "unreachable")
    return "Couldn't reach YouGame. Check your connection.";
  return error.empty() ? "Couldn't go online. Try again." : std::move(error);
}

template <typename Bytes>
bool ReadHex(std::string_view hex, Bytes* out)
{
  if (hex.size() != std::size(*out) * 2)
    return false;
  for (size_t i = 0; i < std::size(*out); ++i)
  {
    const char* const at = hex.data() + i * 2;
    if (std::from_chars(at, at + 2, (*out)[i], 16).ptr != at + 2)
      return false;
  }
  return true;
}

// The player's signature for one session key, and YouGame's word on whose key it is.
struct Seat
{
  omc_identity me;
  std::vector<u8> voucher;
};

// Since when, if at all.
class Age
{
public:
  void Start() { m_since = Clock::now(); }
  void Stop() { m_since.reset(); }
  bool Running() const { return m_since.has_value(); }
  bool Past(Clock::duration time) const { return !m_since || Clock::now() - *m_since > time; }

private:
  std::optional<Clock::time_point> m_since;
};

// What crosses threads. Never destroyed: the thread runs until the process ends.
struct Shared
{
  std::mutex mutex;
  std::condition_variable wake;
  std::vector<std::function<void()>> calls;
  std::vector<News> news;
  // Leaves asked for, and done: between the two, news is about a match nobody waits for.
  int left = 0, left_done = 0;
  std::atomic<bool> started = false;
  std::atomic<bool> can_sign_out = false;
  // The app started this copy.
  bool by_app = false;
  // Plays the app's part when none is running. Set before the thread starts.
  const yg_host* online = nullptr;
};
Shared& Common()
{
  static Shared* const shared = new Shared;
  return *shared;
}

void Drop(const News& news)
{
  if (news.link.ctx)
    news.link.done(news.link.ctx);
}

void Tell(News news)
{
  std::lock_guard lock(Common().mutex);
  if (Common().left == Common().left_done)
    Common().news.push_back(std::move(news));
  else
    Drop(news);
}

// All on the one thread.
class Finder
{
public:
  void Run()
  {
    ::Common::SetCurrentThreadName("YouGame");
    const std::string version = ::Common::GetScmDescStr();
    yg_config config{};
    config.game_version = version.c_str();
    config.engine = "dolphin";
    if (!Common().by_app)
    {
      config.game_slug = YOUGAME_GAME_SLUG;
      config.staging = YOUGAME_STAGING;
      config.host = Common().online;
    }
    config.user = this;
    config.log = [](void*, int level, const char* message) {
      if (level == YG_LOG_WARN)
        WARN_LOG_FMT(ROLLBACK, "omc: {}", message);
      else
        INFO_LOG_FMT(ROLLBACK, "omc: {}", message);
    };
    config.on_quit = [](void*) { Host_Message(HostMessageID::WMUserStop); };
    config.on_line = [](void* user, const char* line, size_t len) {
      static_cast<Finder*>(user)->HandleLine({line, len});
    };
    config.on_ready = config.on_player = [](void* user) {
      static_cast<Finder*>(user)->HandleHello(yg_hello_json());
    };
    config.on_push = [](void* user, const char* type, const char* json) {
      static_cast<Finder*>(user)->HandlePush(type, json);
    };
    if (yg_init(&config) != 0)
    {
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame's part did not start");
      return;
    }
    constexpr std::string_view CAPS = "yg {\"caps\":[\"join\"]}\n";
    yg_write_line(CAPS.data(), CAPS.size());
    CreateNet();

    while (true)
    {
      std::vector<std::function<void()>> calls;
      {
        std::unique_lock lock(Common().mutex);
        Common().wake.wait_for(lock, TICK, [] { return !Common().calls.empty(); });
        calls.swap(Common().calls);
      }
      for (const auto& call : calls)
        call();
      yg_update();
      Update(yg_connected() != 0);
    }
  }

  void FindMatch()
  {
    if (!Begin("Looking for an opponent..."))
      return;
    m_ticket_request = TicketRequest();
    Ask("mpTicket", m_ticket_request);
  }

  void SetJoinCode(const std::string& code)
  {
    if (m_phase != Phase::Room || m_player != 0)
      return;
    if (code.empty())
    {
      SendToPeer(FAILED);
      Fail("The match couldn't start.");
      return;
    }
    m_code = code;
    if (!m_peer.empty())
      SendToPeer(CODE, m_code);
  }

  void SendResult(const std::string& receipt)
  {
    picojson::object request;
    request["receipt"] = picojson::value(receipt);
    yg_call(
        "matchReceipt", Write(std::move(request)).c_str(), 0,
        [](void*, const yg_result* result) {
          NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: signed result {}",
                         result->ok ? "sent" : result->code);
        },
        nullptr);
  }

  void SignOut()
  {
    Leave();
    yg_call("signOut", nullptr, 0, nullptr, nullptr);
  }

  void Leave()
  {
    if (m_conn != 0 && m_phase != Phase::Queue)
      ygnet_send(m_net, m_conn, "{\"t\":\"leave\"}");
    CloseLink();
    Disconnect();
    m_phase = Phase::Idle;
    m_ask_id = 0;
    m_seat_ask = 0;
    m_seat = nullptr;
    m_signing_in = false;
    m_ticket_request.clear();
    m_ticket.clear();
    m_friend_room.clear();
    m_queue_room.clear();
    m_me.clear();
    m_peer.clear();
    m_player = -1;
    m_code.clear();
    m_my_link.clear();
    m_peer_link.clear();
    m_ready = false;
    m_dropped.Stop();
    m_rejoin.Stop();
  }

private:
  enum class Phase
  {
    Idle,
    Asking,   // waiting for a ticket
    Queue,    // waiting for an opponent
    Room,     // in the match's room, waiting for the opponent or the join code
    Matched,  // both copies have the code; the room stays, so YouGame knows who plays whom
  };

  void CreateNet()
  {
    ygnet_destroy(m_net);
    m_conn = 0;

    ygnet_config config{};
    config.user = this;
    config.write = [](void*, const char* line, size_t len) { return yg_write_line(line, len); };
    config.next_id = [](void*) { return yg_next_id(); };
    config.on_open = [](void* user, int conn) {
      auto* const self = static_cast<Finder*>(user);
      if (conn != self->m_conn)
        return;
      self->m_ping.Start();
      self->m_dropped.Stop();
    };
    config.on_message = [](void* user, int conn, const char* data, size_t len) {
      auto* const self = static_cast<Finder*>(user);
      if (conn == self->m_conn)
        self->HandleFrame(Parse({data, len}));
    };
    config.on_error = [](void* user, int conn, const char* code, const char* message) {
      auto* const self = static_cast<Finder*>(user);
      if (conn == self->m_conn)
        self->m_conn_error = Words(code, message);
    };
    config.on_close = [](void* user, int conn, int code, const char* reason) {
      auto* const self = static_cast<Finder*>(user);
      if (conn != self->m_conn)
        return;
      self->m_conn = 0;
      // The match itself runs without the room, but a link outlives it only for a while.
      if (self->m_phase == Phase::Matched && self->m_link)
        self->Rejoin();
      else if (self->m_phase == Phase::Matched)
        self->Leave();
      // The search carries on with a new connection, unless this one hardly lasted.
      else if (self->m_phase == Phase::Queue && code == 1006 && self->m_ticket_age.Past(SEARCH_KEPT))
        self->SearchAgain();
      else
        self->Fail(self->m_conn_error.empty() ? Words(reason, {}) : self->m_conn_error);
    };
    m_net = ygnet_create(&config);
  }

  void SearchAgain()
  {
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: the search's connection dropped, searching again");
    m_phase = Phase::Asking;
    Ask("mpTicket", m_ticket_request);
  }

  void HandleHello(std::string_view json)
  {
    ygnet_hello_result(m_net, json.data(), json.size());
    m_hello_age.Start();
    const picojson::object hello = Parse(json);
    ReadLinks(hello);
    // The player came in through a friend's invite.
    JoinRoom(Text(hello, "room"));
  }

  void ReadLinks(const picojson::object& hello)
  {
    const auto broker = Get<picojson::object>(hello, "netBroker");
    const auto direct = broker.find("direct");
    m_links = direct != broker.end() && direct->second.is<picojson::object>();
    const auto app = hello.find("app");
    m_without_app = app != hello.end() && app->second == picojson::value(false);
    m_signed_in = Get<bool>(hello, "signedIn");
  }

  void HandlePush(std::string_view type, const char* json)
  {
    if (type == "signedIn" || type == "signedOut")
      m_signed_in = type == "signedIn";
    // Online play may be there now: ask about it again.
    if (type == "signedIn" || type == "netReady")
      m_hello_tries = 0;
    // The player accepted a friend's invite while the game runs.
    if (type == "join")
      JoinRoom(Text(Parse(json), "room"));
    // The sign-in page is done with.
    else if (type == "signedIn" || type == "signInFailed" || type == "signInExpired")
      HandleSignIn(type == "signedIn");
  }

  // Without the app: on YouGame's page in the player's browser. The search carries on afterwards.
  void SignIn()
  {
    m_signing_in = true;
    Tell({News::Kind::Status, "Sign in to YouGame in your browser..."});
    Ask("signIn", {});
  }

  void HandleSignIn(bool signed_in)
  {
    if (!std::exchange(m_signing_in, false))
      return;
    if (!signed_in)
      return Fail("Couldn't sign in. Try again.");
    Tell({News::Kind::Status, m_status});
    Ask("mpTicket", m_ticket_request);
  }

  void HandleLine(std::string_view line)
  {
    // ygnet_dispatch may change the line in place.
    std::string copy(line);
    const bool online = ygnet_status(m_net) == 1;
    ygnet_dispatch(m_net, copy.data(), copy.size());
    if (!online && ygnet_status(m_net) == 1)
    {
      line.remove_prefix(std::min(line.find('{'), line.size()));
      ReadLinks(Get<picojson::object>(Parse(line), "result"));
    }
  }

  void Update(bool connected)
  {
    if (m_connected && !connected)
    {
      // The app closed: its connections are gone. A new one says hello again.
      CreateNet();
      m_links = false;
      m_without_app = false;
      m_link = nullptr;
      m_channel = nullptr;
      if (m_phase == Phase::Matched)
        Leave();
      else if (m_phase != Phase::Idle)
        Fail("YouGame closed.");
    }
    if (!connected)
      m_hello_tries = 0;
    m_connected = connected;
    Common().can_sign_out = connected && m_without_app && m_signed_in;

    // The app can answer hello before it knows this copy, so online play is asked about again.
    if (connected && ygnet_status(m_net) == YGNET_ENOBROKER && m_hello_tries < HELLO_TRIES &&
        m_hello_age.Past(HELLO))
    {
      ++m_hello_tries;
      m_hello_age.Start();
      ygnet_hello(m_net);
    }
    if (m_conn != 0 && m_ping.Running() && m_ping.Past(PING))
    {
      m_ping.Start();
      ygnet_send(m_net, m_conn, "{\"t\":\"ping\",\"at\":0}");
    }
    if (m_rejoin.Running() && m_rejoin.Past(REJOIN_WAIT))
    {
      m_rejoin.Stop();
      if (m_phase == Phase::Matched && m_conn == 0 && m_ask_id == 0)
        Ask("mpTicket", m_ticket_request);
    }
    CheckLink();
    if (m_phase == Phase::Room && !m_ready && !m_queue_room.empty() && m_room_age.Past(OPPONENT))
      Fail("Your opponent didn't arrive. Try again.");
  }

  bool Begin(const char* status)
  {
    Leave();
    if (!yg_connected() || ygnet_status(m_net) == 0)
    {
      Fail("Open the YouGame app, then try again.");
      return false;
    }
    if (ygnet_status(m_net) != 1)
    {
      Fail("Online play through YouGame isn't available for this copy right now.");
      return false;
    }
    m_phase = Phase::Asking;
    m_status = status;
    Tell({News::Kind::Status, m_status});
    return true;
  }

  void JoinRoom(const std::string& room)
  {
    // YouGame may name the same room twice.
    if (room.empty() || room == m_friend_room || !Begin("Waiting for your friend..."))
      return;
    m_friend_room = room;
    m_ticket_request = TicketRequest();
    m_ticket_request["room"] = picojson::value(room);
    Ask("mpTicket", m_ticket_request);
  }

  void Ask(const char* type, const picojson::object& request)
  {
    m_ask_id = yg_call(
        type, Write(request).c_str(), 0,
        [](void* user, const yg_result* result) { static_cast<Finder*>(user)->HandleAnswer(result); },
        this);
    if (m_ask_id == 0 && m_phase == Phase::Matched)
      Rejoin();
    else if (m_ask_id == 0)
      Fail(Words("notAvailable", {}));
  }

  void HandleAnswer(const yg_result* result)
  {
    if (result->id != m_ask_id)
      return;
    m_ask_id = 0;

    // A long wait in the queue, or a match whose connection dropped, asked for a fresh ticket: a
    // refusal keeps the first one.
    const bool renewed = !m_queue_room.empty() || m_phase == Phase::Matched;
    if (!result->ok && !renewed)
    {
      // Find was pressed again while the sign-in page opens: the search carries on after it.
      if (m_signing_in && std::string_view(result->code) == "busy")
        return;
      if (m_without_app && !m_signing_in && std::string_view(result->code) == "signedOut")
        return SignIn();
      return Fail(Words(result->code, result->error));
    }
    if (std::string_view(result->type) == "signIn")
    {
      // No browser opened: the player can enter the code on any device.
      const auto code = Get<picojson::object>(Parse(result->result_json), "code");
      if (!code.empty())
        Tell({News::Kind::Status, fmt::format("Open {} and enter the code {}", Text(code, "verify_url"),
                                              Text(code, "user_code"))});
      return;
    }
    if (result->ok)
    {
      m_ticket = result->result_json;
      m_ticket_age.Start();
    }
    if (renewed)
      return Connect(m_queue_room);
    AskSeat();
    // A friend's ticket opens its own room; any other opens the queue first.
    m_phase = Text(Parse(result->result_json), "room").empty() ? Phase::Queue : Phase::Room;
    Connect({});
  }

  // So the match's result can be signed. No answer, or a refusal, only means that it isn't.
  void AskSeat()
  {
    m_seat = std::make_shared<Seat>();
    if (omc_identity_new(&m_seat->me, nullptr) != 0)
      return;
    picojson::object request;
    request["profile"] = Value(OMC_BPP0_PROFILE);
    request["session"] = picojson::value(Common::BytesToHexString(m_seat->me.session.id));
    m_seat_ask = yg_call(
        "playerSeat", Write(std::move(request)).c_str(), 0,
        [](void* user, const yg_result* result) {
          static_cast<Finder*>(user)->HandleSeat(result);
        },
        this);
  }

  void HandleSeat(const yg_result* result)
  {
    if (result->id != m_seat_ask)
      return;
    m_seat_ask = 0;
    const picojson::object answer = Parse(result->result_json);
    omc_seat& seat = m_seat->me.seats[0];
    if (!result->ok || !ReadHex(Text(answer, "player"), &seat.player) ||
        !ReadHex(Text(answer, "delegation"), &seat.delegation))
    {
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame: results won't be signed ({})", result->code);
      return;
    }
    seat.not_after = static_cast<u64>(std::max(0.0, Get<double>(answer, "notAfter")));
    const std::string voucher = Text(answer, "voucher");
    m_seat->voucher.resize(voucher.size() / 2);
    if (!voucher.empty() && ReadHex(voucher, &m_seat->voucher))
    {
      seat.voucher[0] = m_seat->voucher.data();
      seat.voucher_len[0] = m_seat->voucher.size();
      seat.n_vouchers = 1;
    }
    m_seat->me.n_seats = 1;
  }

  std::shared_ptr<const omc_identity> Me() const
  {
    if (!m_seat || m_seat->me.n_seats == 0)
      return nullptr;
    return {m_seat, &m_seat->me};
  }

  void Connect(const std::string& room)
  {
    ygnet_open_opts opts{};
    opts.room = room.c_str();
    m_conn_error.clear();
    m_ping.Stop();
    const int conn = ygnet_open(m_net, m_ticket.c_str(), room.empty() ? nullptr : &opts);
    if (conn > 0)
    {
      m_conn = conn;
      return;
    }
    WARN_LOG_FMT(ROLLBACK, "omc: no connection through YouGame ({})", ygnet_strerror(conn));
    if (m_phase == Phase::Matched)
      Rejoin();
    else
      Fail(Words({}, {}));
  }

  void HandleFrame(const picojson::object& frame)
  {
    const std::string type = Text(frame, "t");
    if (m_phase == Phase::Queue && type == "matched")
    {
      m_queue_room = Text(frame, "room");
      m_player = Get<double>(frame, "slot") == 0 ? 0 : 1;
      const std::string ticket = Text(frame, "ticket");
      Disconnect();
      m_phase = Phase::Room;
      m_room_age.Start();
      Tell({News::Kind::Status, "Opponent found. Starting the match..."});
      // After a long search, "matched" carries a renewed ticket for the room. The other side of ygnet
      // has seen it and uses it by itself: ygnet_open takes only the game's own tickets.
      if (ticket.empty() && m_ticket_age.Past(TICKET_FRESH))
        return Ask("mpTicket", m_ticket_request);
      Connect(m_queue_room);
    }
    else if (type == "search-error")
    {
      Fail(Words(Text(frame, "code"), Text(frame, "message")));
    }
    else if (type == "msg")
    {
      if (!m_peer.empty() && Text(frame, "from") == m_peer)
        HandlePeer(Get<picojson::object>(frame, "d"));
    }
    else if (frame.contains("players"))
    {
      // welcome, then join, back, leave and away: all with the room's players as they are now.
      if (type == "welcome")
        m_me = Text(frame, "me");
      HandlePlayers(frame);
    }
  }

  void HandlePlayers(const picojson::object& frame)
  {
    if (m_phase != Phase::Room || m_me.empty())
      return;

    std::string peer;
    for (const picojson::value& player : Get<picojson::array>(frame, "players"))
    {
      const std::string id =
          player.is<picojson::object>() ? Text(player.get<picojson::object>(), "id") : "";
      if (!id.empty() && id != m_me && peer.empty())
        peer = id;
    }
    if (peer == m_peer)
      return;
    m_peer = peer;
    if (peer.empty())
    {
      if (!m_queue_room.empty())
        Fail("Your opponent left.");
      return;
    }

    // The queue numbered its two players. In a friend's room the host is player 0.
    if (m_queue_room.empty())
    {
      const std::string host = Text(frame, "host");
      m_player = (host.empty() ? m_me < peer : host == m_me) ? 0 : 1;
    }
    OpenLink();
    if (m_player == 1)
      SendToPeer(WANT);
    else if (m_code.empty())
      Tell({News::Kind::CodeNeeded});
    else
      SendToPeer(CODE, m_code);
  }

  void HandlePeer(const picojson::object& message)
  {
    const std::string kind = Text(message, "k"), text = Text(message, "v");
    if (kind == LINK)
    {
      m_peer_link = text;
      StartMatch();
    }
    else if (m_player == 0)
    {
      if (kind == WANT && !m_code.empty())
        SendToPeer(CODE, m_code);
      else if (kind == GOT && !m_code.empty())
        Ready();
    }
    else if (kind == CODE && !text.empty())
    {
      m_code = text;
      SendToPeer(GOT);
      Ready();
    }
    else if (kind == FAILED && m_phase == Phase::Room)
    {
      Fail("Your opponent's copy couldn't start the match.");
    }
  }

  void Ready()
  {
    m_ready = true;
    StartMatch();
  }

  void StartMatch()
  {
    // The other side may send its message twice.
    if (m_phase != Phase::Room || !m_ready || m_my_link.empty() || m_peer_link.empty())
      return;
    // The match never connects to an address the other copy sent.
    if (!m_link || m_my_link != YES || m_peer_link != YES)
      return Fail("YouGame couldn't connect you to your opponent. Please try again.");
    m_phase = Phase::Matched;
    m_given = m_link;
    NOTICE_LOG_FMT(ROLLBACK, "omc: YouGame: a match is ready, as player {}", m_player);
    Tell({News::Kind::Matched, m_code, m_player, YouGameLink::Give(m_link), Me()});
  }

  // ---- the link ----

  void OpenLink()
  {
    CloseLink();
    m_my_link.clear();
    m_peer_link.clear();
    m_link_age.Start();
    AttachLink();
  }

  void AttachLink()
  {
    if (!m_links)
      return SettleLink(false);
    // The last match still has the link: CheckLink asks again.
    if (m_given.expired())
      AskLink("directAttach", {});
  }

  void AskLink(const char* type, picojson::object request)
  {
    m_link_ask = yg_call(
        type, Write(std::move(request)).c_str(), 0,
        [](void* user, const yg_result* result) {
          static_cast<Finder*>(user)->HandleLinkAnswer(result);
        },
        this);
    if (m_link_ask == 0)
      SettleLink(false);
  }

  void HandleLinkAnswer(const yg_result* result)
  {
    picojson::object answer = Parse(result->result_json);
    const bool opened = std::string_view(result->type) == "directOpen";
    // On a Mac the app names file descriptors, by what this side does with them.
    if (const auto fds = Get<picojson::object>(answer, "posix"); !fds.empty())
    {
      answer["section"] = picojson::value(Get<double>(fds, "section"));
      answer["toApp"] = picojson::value(Get<double>(fds, "wake"));
      answer["toGame"] = picojson::value(Get<double>(fds, "wait"));
    }
    const auto number = [&answer](const char* name) {
      return static_cast<u64>(std::max(0.0, Get<double>(answer, name)));
    };
    if (result->id != m_link_ask)
    {
      // Nobody waits for this link any more.
      if (result->ok && opened)
        CloseLink(static_cast<u16>(number("link")));
      return;
    }
    m_link_ask = 0;
    if (!result->ok)
    {
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame: no link ({})", result->code);
      return SettleLink(false);
    }
    if (opened)
    {
      m_link = std::make_shared<YouGameLink>(m_channel, static_cast<u16>(number("link")));
      return;
    }

    // The app names the same handles every time.
    if (!m_channel || m_channel->Section() != number("section"))
      m_channel = YouGameChannel::Open(number("section"), number("toApp"), number("toGame"));
    const ygnet__conn* const conn = ygnet__by_handle(m_net, m_conn);
    if (!m_channel || !conn)
      return SettleLink(false);
    picojson::object request;
    request["conn"] = picojson::value(static_cast<double>(conn->app));
    request["peer"] = picojson::value(m_peer);
    AskLink("directOpen", std::move(request));
  }

  void CheckLink()
  {
    if (m_link && m_link->Finished())
      CloseLink();
    if (m_phase != Phase::Room || m_peer.empty())
      return;
    if (m_my_link.empty())
    {
      using State = YouGameChannel::State;
      const State state = m_link ? m_link->State() : State::Connecting;
      if (state != State::Connecting || m_link_age.Past(LINK_WAIT))
        SettleLink(state == State::Up);
      else if (!m_link && m_link_ask == 0)
        AttachLink();
    }
    else if (m_peer_link.empty() && m_ready && m_link_age.Past(LINK_WAIT + PING))
    {
      m_peer_link = NO;
      StartMatch();
    }
  }

  void SettleLink(bool up)
  {
    m_my_link = up ? YES : NO;
    SendToPeer(LINK, m_my_link);
    StartMatch();
  }

  void CloseLink()
  {
    m_link_ask = 0;
    if (!m_link)
      return;
    CloseLink(m_link->Id());
    m_link = nullptr;
  }

  static void CloseLink(u16 id)
  {
    picojson::object request;
    request["link"] = picojson::value(static_cast<double>(id));
    yg_call("directClose", Write(std::move(request)).c_str(), 0, nullptr, nullptr);
  }

  void Rejoin()
  {
    if (!m_dropped.Running())
      m_dropped.Start();
    if (m_dropped.Past(REJOIN))
      return Leave();
    m_rejoin.Start();
  }

  // ---- the room ----

  void SendToPeer(const char* kind, const std::string& text = {})
  {
    if (m_conn == 0)
      return;
    picojson::object message, frame;
    message["k"] = Value(kind);
    message["v"] = picojson::value(text);
    frame["t"] = Value("msg");
    frame["d"] = picojson::value(std::move(message));
    const int error = ygnet_send(m_net, m_conn, Write(std::move(frame)).c_str());
    if (error != 0)
      WARN_LOG_FMT(ROLLBACK, "omc: YouGame: a message did not go out ({})", ygnet_strerror(error));
  }

  void Disconnect()
  {
    // Cleared first: the close this causes is not news.
    const int conn = std::exchange(m_conn, 0);
    if (conn != 0)
      ygnet_close(m_net, conn, 1000, "left");
  }

  void Fail(std::string message)
  {
    Leave();
    Tell({News::Kind::Failed, std::move(message)});
  }

  ygnet* m_net = nullptr;
  bool m_connected = false;
  // No YouGame app is running, and the online library answers in its place.
  bool m_without_app = false;
  bool m_signed_in = false;
  Age m_hello_age;
  int m_hello_tries = 0;

  Phase m_phase = Phase::Idle;
  // The newest question to the app: an answer to an older one is dropped.
  long long m_ask_id = 0;
  int m_conn = 0;
  Age m_ping;
  // Why the connection is about to close, as its error said.
  std::string m_conn_error;

  // The player is on the sign-in page. m_ticket_request is sent once they are signed in.
  bool m_signing_in = false;
  std::string m_status;

  picojson::object m_ticket_request;
  std::string m_ticket;
  Age m_ticket_age;
  // The friend's room this copy is in, or joining.
  std::string m_friend_room;
  // The room the queue picked; empty in a friend's room.
  std::string m_queue_room;
  Age m_room_age;

  std::shared_ptr<Seat> m_seat;
  long long m_seat_ask = 0;

  std::string m_me, m_peer;
  int m_player = -1;
  std::string m_code;

  // Whether the app offers links. The channel is this copy's for as long as the app is there.
  bool m_links = false;
  std::shared_ptr<YouGameChannel> m_channel;
  std::shared_ptr<YouGameLink> m_link;
  // The link the last match was given: a new one waits until that match lets go of it.
  std::weak_ptr<YouGameLink> m_given;
  long long m_link_ask = 0;
  Age m_link_age;
  // Whether each copy has a working link, empty until known. It is used only if both have.
  std::string m_my_link, m_peer_link;
  // Both copies have the join code; the match waits for the link.
  bool m_ready = false;
  // The room's connection dropped during a match, and is being opened again.
  Age m_dropped, m_rejoin;
};

Finder& TheFinder()
{
  static Finder* const finder = new Finder;
  return *finder;
}

void Post(std::function<void()> call)
{
  if (!Common().started)
    return;
  {
    std::lock_guard lock(Common().mutex);
    Common().calls.push_back(std::move(call));
  }
  Common().wake.notify_one();
}
}  // namespace

void Start()
{
  // Embedded or driven by a test, Orca's own bridge reads the app's lines.
  if (Orca::Bridge::Ready() || Started())
    return;
  Common().by_app = EnvVar("YOUGAME_STDIO") == "1";
  if (!Common().by_app)
    Common().online = yg_online_host();
  if (!Common().by_app && !Common().online)
    return;
  Common().started = true;
  std::thread([] { TheFinder().Run(); }).detach();
}

bool Started()
{
  return Common().started;
}

bool StartedByApp()
{
  return Started() && Common().by_app;
}

bool CanSignOut()
{
  return Common().can_sign_out;
}

void SignOut()
{
  Post([] { TheFinder().SignOut(); });
}

void FindMatch()
{
  Post([] { TheFinder().FindMatch(); });
}

void SetJoinCode(std::string code)
{
  Post([code = std::move(code)] { TheFinder().SetJoinCode(code); });
}

void SendResult(std::span<const u8> receipt)
{
  Post([receipt = Common::BytesToHexString(receipt)] { TheFinder().SendResult(receipt); });
}

void Leave()
{
  if (!Started())
    return;
  {
    std::lock_guard lock(Common().mutex);
    ++Common().left;
    for (const News& news : std::exchange(Common().news, {}))
      Drop(news);
  }
  Post([] {
    TheFinder().Leave();
    std::lock_guard lock(Common().mutex);
    ++Common().left_done;
  });
}

std::vector<News> Take()
{
  std::lock_guard lock(Common().mutex);
  return std::exchange(Common().news, {});
}
}  // namespace Omc::YouGame
