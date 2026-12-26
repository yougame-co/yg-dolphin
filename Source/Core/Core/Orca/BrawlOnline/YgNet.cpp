// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BrawlOnline/YgNet.h"

#include <limits>
#include <string>
#include <utility>

#include "Common/Logging/Log.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/SafeJson.h"

namespace Orca::BoMode
{
namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// Events held for connections whose netOpen answer hasn't come, at most (a room's welcome can be
// most of a MiB on its own).
constexpr size_t MAX_HELD_EVENTS = 256;
constexpr size_t MAX_HELD_BYTES = 8 * 1024 * 1024;
// How often a waiting search looks at its cancel switches.
constexpr auto POLL = 50ms;
// A close reason the broker takes (at most 123 bytes; ours are ASCII).
constexpr size_t MAX_REASON = 123;

const picojson::value* Field(const picojson::object& o, const char* key)
{
  const auto it = o.find(key);
  return it == o.end() ? nullptr : &it->second;
}

std::string Str(const picojson::object& o, const char* key)
{
  const picojson::value* v = Field(o, key);
  return v && v->is<std::string>() ? v->get<std::string>() : std::string();
}

// A whole number in [lo, hi], or nullopt.
std::optional<int> Int(const picojson::object& o, const char* key, int lo, int hi)
{
  const picojson::value* v = Field(o, key);
  if (!v || !v->is<double>())
    return std::nullopt;
  const double d = v->get<double>();
  if (!(d >= lo && d <= hi) || d != static_cast<double>(static_cast<int>(d)))
    return std::nullopt;
  return static_cast<int>(d);
}

// The refusal in an answer ({ok: false, error, code?}), or nullopt for {ok: true}.
std::optional<YgRefusal> RefusalOf(const picojson::object& answer)
{
  const picojson::value* ok = Field(answer, "ok");
  if (ok && ok->is<bool>() && ok->get<bool>())
    return std::nullopt;
  YgRefusal refusal;
  refusal.code = Str(answer, "code");
  refusal.error = Str(answer, "error");
  return refusal;
}

// A room frame's JSON object, or nullopt when the text isn't one. Frames come from YouGame's own
// rooms server through the app, which caps them at 1 MiB; ParseJson refuses what picojson can't
// take safely (nesting past its limit, overlong numbers), so such a frame goes unread.
std::optional<picojson::object> FrameOf(const std::string& text)
{
  picojson::value v;
  if (!Json::ParseJson(text, &v, Json::NumberPolicy::Finite) || !v.is<picojson::object>())
    return std::nullopt;
  return v.get<picojson::object>();
}

// The rooms server's own code in a "refused" error's words: "the rooms server answered 403
// [teams_protocol]: ..." (NATIVE_NET.md: read only right after the status).
std::string RefusedSlug(const std::string& message)
{
  constexpr std::string_view LEAD = "the rooms server answered ";
  if (!std::string_view(message).starts_with(LEAD))
    return {};
  size_t i = LEAD.size();
  size_t digits = 0;
  while (i < message.size() && message[i] >= '0' && message[i] <= '9')
  {
    ++i;
    ++digits;
  }
  if (digits != 3 || message.compare(i, 2, " [") != 0)
    return {};
  i += 2;
  const size_t start = i;
  while (i < message.size() && ((message[i] >= 'a' && message[i] <= 'z') || message[i] == '_'))
    ++i;
  const size_t length = i - start;
  if (i >= message.size() || message[i] != ']' || length < 1 || length > 32)
    return {};
  return message.substr(start, length);
}

YgNet* s_test_net = nullptr;

struct Rooms
{
  std::mutex mutex;
  // Oldest first.
  std::deque<std::pair<std::string, std::shared_ptr<YgConn>>> kept;
};
Rooms& KeptRooms()
{
  static auto* const rooms = new Rooms;
  return *rooms;
}
// Matches kept for the session backend at most: one is taken within moments of its match.
constexpr size_t MAX_KEPT_ROOMS = 4;
}  // namespace

// ---- YgNet ----

YgNet::YgNet(RequestFn request, SendFn send_no_reply)
    : m_request(std::move(request)), m_send(std::move(send_no_reply))
{
}

YgNet::~YgNet() = default;

YgNet& YgNet::OverBridge()
{
  static YgNet* const net = [] {
    auto* const made = new YgNet(
        [](picojson::object request, std::chrono::milliseconds timeout,
           const std::function<bool()>& cancelled) {
          return ::Orca::Bridge::Request(std::move(request), timeout, cancelled);
        },
        [](picojson::object request) { return ::Orca::Bridge::SendNoReply(std::move(request)); });
    // For the whole run: the bridge's reader hands every connection event here.
    ::Orca::Bridge::SetNetListener([made](const picojson::object& push) { made->OnPush(push); });
    return made;
  }();
  return *net;
}

void YgNet::OnPush(const picojson::object& push)
{
  std::optional<int> id = Int(push, "conn", 1, std::numeric_limits<int>::max());
  const std::string event = Str(push, "event");
  YgEvent ev;
  if (event == "open")
  {
    ev.kind = YgEvent::Kind::Open;
  }
  else if (event == "message")
  {
    const picojson::value* data = Field(push, "data");
    if (!data || !data->is<std::string>())
      id.reset();
    else
      ev.data = data->get<std::string>();
    ev.kind = YgEvent::Kind::Message;
  }
  else if (event == "error")
  {
    ev.kind = YgEvent::Kind::Error;
    ev.code = Str(push, "code");
    ev.message = Str(push, "message");
  }
  else if (event == "close")
  {
    ev.kind = YgEvent::Kind::Close;
    ev.close_code = Int(push, "code", 0, 65535).value_or(1006);
    ev.reason = Str(push, "reason");
  }
  // Declared before the lock: if this is the last reference, the connection's destructor (which
  // takes the lock to forget its id) runs after the lock is let go.
  std::shared_ptr<YgConn> conn;
  std::lock_guard lock(m_mutex);
  if (!id || event.empty() ||
      (event != "open" && event != "message" && event != "error" && event != "close"))
  {
    ++m_stats.malformed;
    return;
  }
  const auto it = m_conns.find(*id);
  if (it != m_conns.end())
    conn = it->second.lock();
  if (conn)
  {
    const bool last = ev.kind == YgEvent::Kind::Close;
    conn->Deliver(std::move(ev));
    ++m_stats.delivered;
    if (last)
      m_conns.erase(it);
    return;
  }
  if (it != m_conns.end())
    m_conns.erase(it);
  if (m_opening == 0)
  {
    // Nobody here opened it (or its connection is gone): nothing to do with it.
    ++m_stats.unknown;
    return;
  }
  // Its netOpen answer may still be on the way.
  m_held_bytes += ev.data.size();
  m_held.emplace_back(*id, std::move(ev));
  ++m_stats.held;
  while (m_held.size() > MAX_HELD_EVENTS || m_held_bytes > MAX_HELD_BYTES)
  {
    m_held_bytes -= m_held.front().second.data.size();
    m_held.pop_front();
    ++m_stats.unknown;
  }
}

YgNet::Stats YgNet::GetStats() const
{
  std::lock_guard lock(m_mutex);
  return m_stats;
}

void YgNet::BeginOpen()
{
  std::lock_guard lock(m_mutex);
  ++m_opening;
}

void YgNet::Register(int id, const std::shared_ptr<YgConn>& conn)
{
  std::lock_guard lock(m_mutex);
  m_conns[id] = conn;
  // Under the lock, so an event the reader brings meanwhile waits for these, which came first.
  bool closed = false;
  for (auto it = m_held.begin(); it != m_held.end();)
  {
    if (it->first != id)
    {
      ++it;
      continue;
    }
    closed = closed || it->second.kind == YgEvent::Kind::Close;
    m_held_bytes -= it->second.data.size();
    conn->Deliver(std::move(it->second));
    ++m_stats.delivered;
    it = m_held.erase(it);
  }
  if (closed)
    m_conns.erase(id);
}

void YgNet::EndOpen()
{
  std::lock_guard lock(m_mutex);
  if (--m_opening > 0)
    return;
  m_opening = 0;
  // No answer can claim them now.
  m_stats.unknown += m_held.size();
  m_held.clear();
  m_held_bytes = 0;
}

void YgNet::Unregister(int id)
{
  std::lock_guard lock(m_mutex);
  const auto it = m_conns.find(id);
  // Only a dead entry: a destructor can't race a live connection for its own id.
  if (it != m_conns.end() && it->second.expired())
    m_conns.erase(it);
}

// ---- YgConn ----

std::shared_ptr<YgConn> YgConn::Open(YgNet& net, const std::string& ticket,
                                     const std::string& room, std::chrono::milliseconds timeout,
                                     YgRefusal* refusal)
{
  picojson::object request;
  request["type"] = picojson::value(std::string("netOpen"));
  request["ticket"] = picojson::value(ticket);
  if (!room.empty())
    request["room"] = picojson::value(room);
  net.BeginOpen();
  const std::optional<picojson::object> answer = net.m_request(std::move(request), timeout, {});
  YgRefusal why;
  std::optional<int> id;
  if (!answer)
  {
    why.code = "timeout";
  }
  else if (const auto refused = RefusalOf(*answer))
  {
    why = *refused;
  }
  else
  {
    const picojson::value* result = Field(*answer, "result");
    if (result && result->is<picojson::object>())
      id = Int(result->get<picojson::object>(), "conn", 1, std::numeric_limits<int>::max());
    if (!id)
      why.error = "The app's answer had no connection";
  }
  if (!id)
  {
    net.EndOpen();
    WARN_LOG_FMT(NETPLAY, "[YgNet] netOpen refused: {} {}", why.code, why.error);
    if (refusal)
      *refusal = std::move(why);
    return nullptr;
  }
  // The constructor is private: make_shared can't reach it.
  std::shared_ptr<YgConn> conn(new YgConn(net));
  conn->m_id = *id;
  net.Register(*id, conn);
  net.EndOpen();
  INFO_LOG_FMT(NETPLAY, "[YgNet] connection {} opening{}", *id, room.empty() ? "" : " to a room");
  return conn;
}

YgConn::~YgConn()
{
  if (m_id <= 0)
    return;
  if (!m_closed)
    Close(1000, "gone");
  m_net.Unregister(m_id);
}

bool YgConn::Send(std::string_view text)
{
  if (!IsOpen() || text.size() > MAX_MESSAGE)
    return false;
  picojson::object request;
  request["type"] = picojson::value(std::string("netSend"));
  request["conn"] = picojson::value(static_cast<double>(m_id));
  request["data"] = picojson::value(std::string(text));
  return m_net.m_send(std::move(request));
}

void YgConn::Close(int code, std::string reason)
{
  if (m_id <= 0 || m_closed || m_closing.exchange(true))
    return;
  if (code != 1000 && (code < 3000 || code > 4999))
    code = 1000;
  if (reason.size() > MAX_REASON)
    reason.resize(MAX_REASON);
  picojson::object request;
  request["type"] = picojson::value(std::string("netClose"));
  request["conn"] = picojson::value(static_cast<double>(m_id));
  request["code"] = picojson::value(static_cast<double>(code));
  if (!reason.empty())
    request["reason"] = picojson::value(std::move(reason));
  m_net.m_send(std::move(request));
}

std::optional<YgEvent> YgConn::Pop()
{
  std::lock_guard lock(m_mutex);
  if (m_inbox.empty())
    return std::nullopt;
  YgEvent event = std::move(m_inbox.front());
  m_inbox.pop_front();
  return event;
}

std::optional<YgEvent> YgConn::WaitEvent(std::chrono::milliseconds timeout)
{
  std::unique_lock lock(m_mutex);
  if (!m_wake.wait_for(lock, timeout, [this] { return !m_inbox.empty(); }))
    return std::nullopt;
  YgEvent event = std::move(m_inbox.front());
  m_inbox.pop_front();
  return event;
}

void YgConn::PutBack(std::vector<YgEvent> events)
{
  if (events.empty())
    return;
  {
    std::lock_guard lock(m_mutex);
    for (auto it = events.rbegin(); it != events.rend(); ++it)
      m_inbox.push_front(std::move(*it));
  }
  m_wake.notify_all();
}

std::pair<int, std::string> YgConn::CloseStatus() const
{
  std::lock_guard lock(m_mutex);
  return {m_close_code, m_close_reason};
}

size_t YgConn::Waiting() const
{
  std::lock_guard lock(m_mutex);
  return m_inbox.size();
}

void YgConn::Deliver(YgEvent event)
{
  bool overflow = false;
  {
    std::lock_guard lock(m_mutex);
    if (m_closed)
      return;  // close is the last event of a connection
    if (event.kind == YgEvent::Kind::Open)
      m_open = true;
    if (event.kind == YgEvent::Kind::Close)
    {
      m_close_code = event.close_code;
      m_close_reason = event.reason;
      m_closed = true;
    }
    if (event.kind == YgEvent::Kind::Message && m_inbox.size() >= MAX_INBOX)
    {
      // Nobody is reading: the match can't go on with frames missing, so it ends here.
      overflow = !m_overflowed.exchange(true);
    }
    else
    {
      m_inbox.push_back(std::move(event));
    }
  }
  m_wake.notify_all();
  if (overflow)
  {
    ERROR_LOG_FMT(NETPLAY, "[YgNet] connection {}: {} events unread, closing it", m_id,
                  MAX_INBOX);
    Close(1000, "backed up");
  }
}

// ---- The rooms kept for the session backend ----

void KeepRoom(const std::string& match_id, std::shared_ptr<YgConn> conn)
{
  std::vector<std::shared_ptr<YgConn>> dropped;  // closed outside the lock
  {
    Rooms& rooms = KeptRooms();
    std::lock_guard lock(rooms.mutex);
    for (auto it = rooms.kept.begin(); it != rooms.kept.end();)
    {
      if (it->first == match_id)
      {
        dropped.push_back(std::move(it->second));
        it = rooms.kept.erase(it);
      }
      else
      {
        ++it;
      }
    }
    rooms.kept.emplace_back(match_id, std::move(conn));
    while (rooms.kept.size() > MAX_KEPT_ROOMS)
    {
      dropped.push_back(std::move(rooms.kept.front().second));
      rooms.kept.pop_front();
    }
  }
  for (const auto& old : dropped)
  {
    if (old)
      old->Close(1000, "not taken");
  }
}

std::shared_ptr<YgConn> TakeRoom(const std::string& match_id)
{
  Rooms& rooms = KeptRooms();
  std::lock_guard lock(rooms.mutex);
  for (auto it = rooms.kept.begin(); it != rooms.kept.end(); ++it)
  {
    if (it->first == match_id)
    {
      std::shared_ptr<YgConn> conn = std::move(it->second);
      rooms.kept.erase(it);
      return conn;
    }
  }
  return nullptr;
}

// ---- Words ----

std::string YgRefusalWords(const std::string& code, const std::string& fallback)
{
  if (code == "update_required" || code == "old_build" || code == "build_replaced")
    return "Update this game to play online.";
  if (code == "ranked_signed_out")
    return "Sign in to YouGame to play Ranked.";
  if (code == "offline")
    return "This copy plays offline. Start it from YouGame to play online.";
  if (code == "unavailable")
    return "Online play isn't available for this copy right now.";
  if (code == "busy")
    return "YouGame is busy. Try again in a moment.";
  if (code == "timeout")
    return "YouGame didn't answer. Try again.";
  if (code == "rate_opens")
    return "Too many tries at once. Wait a moment and try again.";
  if (code == "unreachable")
    return "Couldn't reach YouGame's servers. Check your connection.";
  if (code == "search_replaced")
    return "You're searching from another window.";
  if (code == "internal_error")
    return "Something went wrong in YouGame. Try again.";
  if (code == "quickplay_full")
    return "The queue is full right now. Try again soon.";
  if (code == "group_too_big")
    return "Your group is too big for this mode.";
  if (code == "peer_timeout")
    return "Your opponent didn't arrive. Try again.";
  if (!fallback.empty())
    return fallback.size() > 120 ? fallback.substr(0, 120) : fallback;
  return "Couldn't go online. Try again.";
}

// ---- YgQueue ----


std::string DirectRoomCode(std::string_view mine, std::string_view theirs)
{
  const auto normalize = [](std::string_view code) {
    std::string out;
    for (const char c : code)
    {
      if (c == ' ' || c == '\t')
        continue;
      out.push_back((c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c);
    }
    return out;
  };
  std::string a = normalize(mine), b = normalize(theirs);
  if (a.empty() || b.empty())
    return {};
  if (b < a)
    std::swap(a, b);
  u64 hash = 14695981039346656037ull;
  for (const char c : a + "|" + b)
  {
    hash ^= static_cast<u8>(c);
    hash *= 1099511628211ull;
  }
  constexpr char DIGITS[] = "0123456789abcdefghijklmnopqrstuvwxyz";
  std::string code = "bo";
  for (int i = 0; i < 10; ++i)
  {
    code.push_back(DIGITS[hash % 36]);
    hash /= 36;
  }
  return code;
}

YgQueue::YgQueue(YgNet& net, Params params) : m_net(net), m_params(std::move(params))
{
  if (m_params.compatibility.empty())
    m_params.compatibility = DefaultCompatibility();
}

YgQueue::~YgQueue()
{
  Cancel();
  if (m_thread.joinable())
    m_thread.join();
}

std::string YgQueue::DefaultCompatibility()
{
  const std::string set = GetEnv("ORCA_BO_COMPAT");
#ifdef ORCA_BO_SERVERS_HERS
  // The hers build (a hand test on Brawl Online's servers) queues in a pool of its own, so its
  // player meets only another copy of it, never an agent seat or a yougame build.
  return set.empty() ? std::string("bo-orca-hers-hand") : set;
#else
  return set.empty() ? std::string("bo-orca-1") : set;
#endif
}

const char* YgQueue::StateName(State state)
{
  switch (state)
  {
  case State::Idle:
    return "idle";
  case State::Minting:
    return "minting";
  case State::Queued:
    return "queued";
  case State::Joining:
    return "joining";
  case State::Ready:
    return "ready";
  case State::Error:
    return "error";
  case State::Cancelled:
    return "cancelled";
  }
  return "?";
}

void YgQueue::SetStateListener(std::function<void(State)> listener)
{
  m_listener = std::move(listener);
}

void YgQueue::Start()
{
  if (m_thread.joinable() || m_ran)
    return;
  m_thread = std::thread([this] { Run(); });
}

void YgQueue::Cancel()
{
  m_cancel = true;
  std::shared_ptr<YgConn> current;
  {
    std::lock_guard lock(m_mutex);
    current = m_current;
  }
  if (current)
    current->Close(1000, "cancelled");
}

std::string YgQueue::ErrorMessage() const
{
  std::lock_guard lock(m_mutex);
  return m_error_message;
}

std::string YgQueue::ErrorCode() const
{
  std::lock_guard lock(m_mutex);
  return m_error_code;
}

std::optional<YgQueue::Matched> YgQueue::TakeMatched()
{
  std::lock_guard lock(m_mutex);
  std::optional<Matched> matched = std::move(m_matched);
  m_matched.reset();
  return matched;
}

picojson::value YgQueue::LastTicket() const
{
  std::lock_guard lock(m_mutex);
  return m_last_ticket;
}

bool YgQueue::Cancelled() const
{
  return m_cancel || (m_params.cancelled && m_params.cancelled());
}

void YgQueue::SetState(State state)
{
  if (m_listener)
    m_listener(state);
  m_state = state;
  INFO_LOG_FMT(NETPLAY, "[YgQueue] {}", StateName(state));
}

void YgQueue::Fail(std::string code, std::string message)
{
  WARN_LOG_FMT(NETPLAY, "[YgQueue] error {}: {}", code, message);
  {
    std::lock_guard lock(m_mutex);
    m_error_code = std::move(code);
    m_error_message = std::move(message);
  }
  SetState(State::Error);
}

void YgQueue::Refused(const YgRefusal& refusal, const char* fallback)
{
  if (Cancelled())
  {
    SetState(State::Cancelled);
    return;
  }
  Fail(refusal.code.empty() ? std::string("refused") : refusal.code,
       YgRefusalWords(refusal.code, refusal.error.empty() ? std::string(fallback) : refusal.error));
}

void YgQueue::SetCurrent(std::shared_ptr<YgConn> conn)
{
  std::lock_guard lock(m_mutex);
  m_current = std::move(conn);
}

std::optional<std::pair<std::string, std::string>> YgQueue::Mint(YgRefusal* refusal)
{
  picojson::object lobby;
  lobby["compatibility"] = picojson::value(m_params.compatibility);
  picojson::object request;
  request["type"] = picojson::value(std::string("mpTicket"));
  request["players"] = picojson::value(2.0);
  request["lobby"] = picojson::value(std::move(lobby));
  switch (m_params.kind)
  {
  case Kind::Unranked:
    request["mode"] = picojson::value(std::string("unranked"));
    request["ranked"] = picojson::value(false);
    break;
  case Kind::Ranked:
    request["mode"] = picojson::value(std::string("ranked"));
    request["ranked"] = picojson::value(true);
    break;
  case Kind::Direct:
    // Direct meets in a private room both players derive from their two codes
    // (DirectRoomCode): BO connect codes are not YouGame's player codes, so the route's own
    // `direct` lookup would never find the other player.
    request["mode"] = picojson::value(std::string("unranked"));
    request["ranked"] = picojson::value(false);
    request["room"] = picojson::value(m_params.direct);
    break;
  }
  const std::optional<picojson::object> answer =
      m_net.m_request(std::move(request), m_params.mint_timeout, [this] { return Cancelled(); });
  if (!answer)
  {
    refusal->code = Cancelled() ? "cancelled" : "timeout";
    return std::nullopt;
  }
  if (const auto refused = RefusalOf(*answer))
  {
    *refusal = *refused;
    return std::nullopt;
  }
  const picojson::value* result = Field(*answer, "result");
  const picojson::object empty;
  const picojson::object& r =
      result && result->is<picojson::object>() ? result->get<picojson::object>() : empty;
  const std::string ticket = Str(r, "ticket");
  if (ticket.empty())
  {
    refusal->error = "The app's answer had no ticket";
    return std::nullopt;
  }
  ++m_tickets;
  {
    std::lock_guard lock(m_mutex);
    m_last_ticket = picojson::value(r);
    const picojson::value* player = Field(r, "player");
    if (player && player->is<picojson::object>())
      m_ticket_name = Str(player->get<picojson::object>(), "name");
  }
  return std::make_pair(ticket, Str(r, "room"));
}

std::shared_ptr<YgConn> YgQueue::OpenConn(const std::string& ticket, const std::string& room)
{
  YgRefusal refusal;
  std::shared_ptr<YgConn> conn =
      YgConn::Open(m_net, ticket, room, m_params.open_timeout, &refusal);
  if (!conn)
  {
    Refused(refusal, "Couldn't reach YouGame's servers. Check your connection.");
    return nullptr;
  }
  SetCurrent(conn);
  // Cancel() looks at m_current after setting its switch, so one of the two closes it.
  if (Cancelled())
  {
    conn->Close(1000, "cancelled");
    SetCurrent(nullptr);
    SetState(State::Cancelled);
    return nullptr;
  }
  return conn;
}

void YgQueue::Lost(const std::string& error_code, const std::string& error_message,
                   const YgEvent& close, bool queue)
{
  SetCurrent(nullptr);
  if (Cancelled())
  {
    SetState(State::Cancelled);
    return;
  }
  if (error_code == "refused")
  {
    const std::string slug = RefusedSlug(error_message);
    Fail(slug.empty() ? error_code : slug,
         YgRefusalWords(slug, queue ? "YouGame's matchmaking turned the search down." :
                                      "The match's room turned you away."));
    return;
  }
  if (!error_code.empty())
  {
    Fail(error_code, YgRefusalWords(error_code, queue ? "Matchmaking closed. Try again." :
                                                        "The match ended before it started."));
    return;
  }
  if (queue && close.reason == "replaced")
  {
    Fail("search_replaced", YgRefusalWords("search_replaced", {}));
    return;
  }
  Fail(queue ? "matchmaking_closed" : "room_closed",
       queue ? "Matchmaking closed. Try again." : "The match ended before it started.");
}

bool YgQueue::AwaitMatched(const std::shared_ptr<YgConn>& conn, std::string* room, int* slot)
{
  std::string error_code, error_message;
  while (true)
  {
    if (Cancelled())
    {
      conn->Close(1000, "cancelled");
      SetCurrent(nullptr);
      SetState(State::Cancelled);
      return false;
    }
    const std::optional<YgEvent> event = conn->WaitEvent(POLL);
    if (!event)
      continue;
    switch (event->kind)
    {
    case YgEvent::Kind::Open:
      break;
    case YgEvent::Kind::Error:
      // A refused send (we send nothing here), or why the close that follows comes.
      error_code = event->code;
      error_message = event->message;
      break;
    case YgEvent::Kind::Close:
      Lost(error_code, error_message, *event, true);
      return false;
    case YgEvent::Kind::Message:
    {
      const std::optional<picojson::object> frame = FrameOf(event->data);
      if (!frame)
        break;
      const std::string t = Str(*frame, "t");
      if (t == "matched")
      {
        const std::string code = Str(*frame, "room");
        if (code.empty())
          break;
        *room = code;
        *slot = Int(*frame, "slot", 0, 15).value_or(0);
        return true;
      }
      if (t == "search-error")
      {
        const std::string code = Str(*frame, "code");
        conn->Close(1000, "search error");
        SetCurrent(nullptr);
        Fail(code.empty() ? std::string("search_error") : code,
             YgRefusalWords(code, "Matchmaking stopped the search. Try again."));
        return false;
      }
      // "searching" and the rest: the search goes on.
      break;
    }
    }
  }
}

bool YgQueue::AwaitRoom(const std::shared_ptr<YgConn>& conn, std::string room, int slot)
{
  const auto deadline = Clock::now() + m_params.room_timeout;
  // Every frame read here goes back to the connection for whoever plays the match (the welcome
  // included): nothing the peer sent early is lost.
  std::vector<YgEvent> seen;
  std::string error_code, error_message;
  bool welcomed = false;
  std::string me;
  std::string host;
  picojson::array roster;
  while (true)
  {
    if (Cancelled())
    {
      conn->Close(1000, "cancelled");
      SetCurrent(nullptr);
      SetState(State::Cancelled);
      return false;
    }
    if (Clock::now() >= deadline)
    {
      conn->Close(1000, "no opponent");
      SetCurrent(nullptr);
      Fail("peer_timeout", YgRefusalWords("peer_timeout", {}));
      return false;
    }
    std::optional<YgEvent> event = conn->WaitEvent(POLL);
    if (!event)
      continue;
    if (event->kind == YgEvent::Kind::Open)
      continue;
    if (event->kind == YgEvent::Kind::Error)
    {
      error_code = event->code;
      error_message = event->message;
      continue;
    }
    if (event->kind == YgEvent::Kind::Close)
    {
      Lost(error_code, error_message, *event, false);
      return false;
    }
    const std::optional<picojson::object> frame = FrameOf(event->data);
    seen.push_back(std::move(*event));
    if (!frame)
      continue;
    const std::string t = Str(*frame, "t");
    const picojson::value* players = Field(*frame, "players");
    if (t == "welcome")
    {
      // rooms/src/index.ts, the welcome: {t, me, room: {code, ...}, players: [{id, name, ...}],
      // host, ...}.
      welcomed = true;
      me = Str(*frame, "me");
      host = Str(*frame, "host");
      const picojson::value* info = Field(*frame, "room");
      if (room.empty() && info && info->is<picojson::object>())
        room = Str(info->get<picojson::object>(), "code");
    }
    else if (!welcomed)
    {
      continue;
    }
    else if (const std::string h = Str(*frame, "host"); !h.empty())
    {
      // join, back, leave and away carry the room's host and roster as they are now.
      host = h;
    }
    if (players && players->is<picojson::array>())
      roster = players->get<picojson::array>();
    if (me.empty())
      continue;
    std::string my_name, peer_id, peer_name;
    for (const picojson::value& p : roster)
    {
      if (!p.is<picojson::object>())
        continue;
      const picojson::object& player = p.get<picojson::object>();
      const std::string id = Str(player, "id");
      if (id.empty())
        continue;
      if (id == me)
        my_name = Str(player, "name");
      else if (peer_id.empty())
      {
        peer_id = id;
        peer_name = Str(player, "name");
      }
    }
    if (peer_id.empty())
      continue;

    // Both in. A Direct room has no queue slot: its host takes slot 0 (both sides see the same
    // host); with no host named, the lower id does.
    if (slot < 0)
      slot = !host.empty() ? (host == me ? 0 : 1) : (me < peer_id ? 0 : 1);
    Matched matched;
    matched.room = room;
    matched.slot = slot;
    matched.my_id = me;
    matched.peer_id = peer_id;
    matched.peer_name = peer_name;
    matched.conn = conn;
    conn->PutBack(std::move(seen));
    {
      std::lock_guard lock(m_mutex);
      matched.my_name = my_name.empty() ? m_ticket_name : my_name;
      m_matched = std::move(matched);
    }
    SetCurrent(nullptr);
    SetState(State::Ready);
    return true;
  }
}

void YgQueue::Run()
{
  if (m_ran.exchange(true))
    return;
  SetState(State::Minting);
  YgRefusal refusal;
  auto minted = Mint(&refusal);
  if (!minted)
  {
    Refused(refusal, "Couldn't start the search.");
    return;
  }
  const auto minted_at = Clock::now();
  std::string ticket = minted->first;
  std::string room = minted->second;
  int slot = -1;
  // A Direct (or room) ticket opens its own room; a queue ticket opens the queue first.
  const bool own_room = m_params.kind == Kind::Direct || !room.empty();
  if (!own_room)
  {
    SetState(State::Queued);
    std::shared_ptr<YgConn> queue = OpenConn(ticket, {});
    if (!queue)
      return;
    if (!AwaitMatched(queue, &room, &slot))
      return;
    // The server closes it right after "matched"; closing it here too frees the slot at once.
    queue->Close(1000, "matched");
    SetCurrent(nullptr);
    queue.reset();
    if (Clock::now() - minted_at > m_params.remint_after)
    {
      // As the web SDK does: a long wait never hands the room an expired ticket. A refusal
      // keeps the first one (good for the room while it lasts).
      YgRefusal ignored;
      if (auto fresh = Mint(&ignored))
        ticket = fresh->first;
      else if (Cancelled())
      {
        SetState(State::Cancelled);
        return;
      }
    }
  }
  if (Cancelled())
  {
    SetState(State::Cancelled);
    return;
  }
  SetState(State::Joining);
  std::shared_ptr<YgConn> conn = OpenConn(ticket, own_room ? std::string() : room);
  if (!conn)
    return;
  AwaitRoom(conn, room, own_room ? -1 : slot);
}

// ---- Tests ----

void SetNetForTests(YgNet* net)
{
  s_test_net = net;
}

YgNet& ActiveNet()
{
  return s_test_net ? *s_test_net : YgNet::OverBridge();
}
}  // namespace Orca::BoMode
