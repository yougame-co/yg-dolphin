// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Bridge.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <utility>

#include "Common/Logging/Log.h"
#include "Core/Omc/KitCaps.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/SafeJson.h"
#include "Core/Orca/UX/Controllers.h"
#include "Core/Orca/UX/TextEntry.h"

namespace Orca::Bridge
{
namespace
{
// How a controller snapshot push starts as the app writes it (JSON.stringify keeps key order), so
// the older ones of one read can be skipped unparsed. Only a shortcut: a line that doesn't match is
// parsed like any other.
constexpr std::string_view CONTROLLERS_PREFIX = R"(yg {"push":{"type":"controllers")";
// JSON numbers are doubles: ids stay exact up to 2^53.
constexpr double MAX_ID = 9007199254740991.0;

struct Counters
{
  std::atomic<u64> replies{0}, unmatched{0}, controllers{0}, coalesced{0}, pushes{0}, net{0},
      no_reply{0}, no_reply_refused{0}, ignored{0}, requests{0}, unanswered{0};
};
Counters& Count()
{
  static Counters* const counters = new Counters;
  return *counters;
}

// Requests waiting for their reply. Never destroyed: the stdin thread may outlive main.
struct Waiting
{
  std::mutex mutex;
  std::condition_variable wake;
  std::map<u64, std::optional<picojson::object>> replies;
  // SendNoReply's requests whose answers haven't come: dropped when they do. Bounded (the oldest
  // go first), so an app that never answers can't grow it.
  std::set<u64> no_reply;
  u64 next_id = 0;
  void (*online)(std::string&) = nullptr;
  bool closed = false;
  void (*writer)(const std::string&) = nullptr;
};
Waiting& Wait()
{
  static Waiting* const waiting = new Waiting;
  return *waiting;
}

template <typename T>
struct Handler
{
  std::mutex mutex;  // held through a call, so clearing waits it out
  std::function<void(const T&)> fn;
  u64 token = 0;
};
Handler<picojson::object>& Pushes()
{
  static auto* const handler = new Handler<picojson::object>;
  return *handler;
}
Handler<picojson::value>& Pads()
{
  static auto* const handler = new Handler<picojson::value>;
  return *handler;
}
Handler<picojson::object>& Net()
{
  static auto* const handler = new Handler<picojson::object>;
  return *handler;
}

// SendNoReply's waiting answers kept at most (a netSend every frame for a minute is 3600; the app
// answers each in well under a second).
constexpr size_t MAX_NO_REPLY = 4096;

std::atomic<u64> s_next_token{0};

template <typename T>
u64 SetHandler(Handler<T>& h, std::function<void(const T&)> fn)
{
  std::lock_guard lock(h.mutex);
  h.fn = std::move(fn);
  h.token = ++s_next_token;
  return h.token;
}

template <typename T>
void ClearHandler(Handler<T>& h, u64 token)
{
  std::lock_guard lock(h.mutex);
  if (h.token != token)
    return;
  h.fn = nullptr;
  h.token = 0;
}

template <typename T>
bool CallHandler(Handler<T>& h, const T& arg)
{
  std::lock_guard lock(h.mutex);
  if (!h.fn)
    return false;
  h.fn(arg);
  return true;
}

void Deliver(Inbound in)
{
  Counters& c = Count();
  switch (in.kind)
  {
  case Inbound::Kind::Reply:
  {
    Waiting& w = Wait();
    std::lock_guard lock(w.mutex);
    if (w.no_reply.erase(in.re))
    {
      ++c.no_reply;
      const picojson::object& reply = in.body.get<picojson::object>();
      const auto ok = reply.find("ok");
      if (ok != reply.end() && ok->second.is<bool>() && !ok->second.get<bool>())
        ++c.no_reply_refused;
      return;
    }
    const auto it = w.replies.find(in.re);
    if (it == w.replies.end() || it->second)
    {
      ++c.unmatched;
      return;
    }
    it->second = std::move(in.body.get<picojson::object>());
    ++c.replies;
    w.wake.notify_all();
    return;
  }
  case Inbound::Kind::Controllers:
    if (CallHandler(Pads(), in.body))
      ++c.controllers;
    else
      ++c.ignored;
    return;
  case Inbound::Kind::Push:
    if (CallHandler(Pushes(), in.body.get<picojson::object>()))
      ++c.pushes;
    else
      ++c.ignored;
    return;
  case Inbound::Kind::Net:
    if (CallHandler(Net(), in.body.get<picojson::object>()))
      ++c.net;
    else
      ++c.ignored;
    return;
  case Inbound::Kind::Ignored:
    break;
  }
  ++c.ignored;
}
}  // namespace

bool Enabled()
{
  return GetEnv("YOUGAME_STDIO") == "1";
}

bool Ready()
{
  if (!Enabled())
    return false;
  Waiting& w = Wait();
  std::lock_guard lock(w.mutex);
  return w.writer != nullptr;
}

bool AllowedRequest(std::string_view type)
{
  return type == "hello" || type == "mpTicket" || type == "mpRoom" || type == "mpQueue" ||
         type == "mpResult" || type == "netOpen" || type == "netSend" || type == "netClose";
}

bool LineSplitter::IsBig(std::string_view next) const
{
  if (m_big_prefix.empty())
    return false;
  // The prefix is shorter than m_max, so whenever this is asked the line's start is all there.
  const size_t from_pending = std::min(m_pending.size(), m_big_prefix.size());
  if (std::string_view(m_pending).substr(0, from_pending) != m_big_prefix.substr(0, from_pending))
    return false;
  const std::string_view rest = m_big_prefix.substr(from_pending);
  return next.substr(0, rest.size()) == rest;
}

std::vector<std::string> LineSplitter::Feed(std::string_view bytes)
{
  // Lines can carry what the app forwards from its keyboard (UX/TextEntry.h AppLine), so none is
  // copied on the way: the vector never grows once filling, the pending line grows by hand and
  // wipes the buffer it leaves, and each line moved out wipes the bytes it left behind.
  std::vector<std::string> lines;
  lines.reserve(static_cast<size_t>(std::count(bytes.begin(), bytes.end(), '\n')));
  while (!bytes.empty())
  {
    const size_t newline = bytes.find('\n');
    const std::string_view piece = bytes.substr(0, newline);
    if (m_skipping)
    {
      // The rest of a line already dropped.
    }
    else if (m_pending.size() + piece.size() > (IsBig(piece) ? m_big_max : m_max))
    {
      UX::TextEntry::WipeBytes(m_pending.data(), m_pending.capacity());
      m_pending.clear();
      m_skipping = true;
      ++m_dropped;
    }
    else
    {
      if (m_pending.size() + piece.size() > m_pending.capacity())
      {
        std::string grown;
        grown.reserve(std::max(m_pending.capacity() * 2, m_pending.size() + piece.size()));
        grown.append(m_pending);
        UX::TextEntry::WipeBytes(m_pending.data(), m_pending.capacity());
        m_pending.swap(grown);
      }
      m_pending.append(piece);
    }
    if (newline == std::string_view::npos)
      break;
    bytes.remove_prefix(newline + 1);
    if (m_skipping)
    {
      m_skipping = false;
      continue;
    }
    if (!m_pending.empty() && m_pending.back() == '\r')
      m_pending.pop_back();
    lines.push_back(std::exchange(m_pending, {}));
    UX::TextEntry::WipeBytes(m_pending.data(), m_pending.capacity());
  }
  return lines;
}

Inbound Parse(std::string_view line)
{
  Inbound in;
  if (!line.starts_with(PREFIX))
    return in;
  // Only a connection event may be long: it carries a room's frame whole.
  const bool net_shaped = line.starts_with(NET_PUSH_PREFIX);
  const size_t max = net_shaped ? MAX_NET_INBOUND : MAX_INBOUND;
  line.remove_prefix(PREFIX.size());
  if (line.size() > max || !Orca::UX::SafeJson(line, max))
    return in;
  picojson::value root;
  if (!Json::ParseJson(std::string(line), &root, Json::NumberPolicy::Finite) ||
      !root.is<picojson::object>())
    return in;
  const picojson::object& o = root.get<picojson::object>();
  if (const auto re = o.find("re"); re != o.end())
  {
    const auto ok = o.find("ok");
    if (!re->second.is<double>() || ok == o.end() || !ok->second.is<bool>())
      return in;
    const double id = re->second.get<double>();
    if (!(id >= 1 && id <= MAX_ID) || id != static_cast<double>(static_cast<u64>(id)))
      return in;
    in.kind = Inbound::Kind::Reply;
    in.re = static_cast<u64>(id);
    in.body = std::move(root);
    return in;
  }
  if (const auto push = o.find("push"); push != o.end() && o.size() == 1)
  {
    if (!push->second.is<picojson::object>())
      return in;
    const picojson::object& p = push->second.get<picojson::object>();
    const auto type = p.find("type");
    const std::string type_name =
        type != p.end() && type->second.is<std::string>() ? type->second.get<std::string>() : "";
    // The page's lobby commands name their game; a controller snapshot or a connection event (the
    // app's own: it drops a page's push of type "net") never does.
    const bool app_own = !p.count("slug");
    if (app_own && type_name == "net")
      in.kind = Inbound::Kind::Net;
    else if (app_own && type_name == "controllers")
      in.kind = Inbound::Kind::Controllers;
    else if (line.size() > MAX_INBOUND)
      return in;  // only a connection event may be that long
    else
      in.kind = Inbound::Kind::Push;
    picojson::value body = push->second;
    in.body = std::move(body);
    return in;
  }
  return in;
}

std::vector<std::string> Route(std::vector<std::string> lines, bool replies_only)
{
  std::vector<std::string> rest;
  size_t newest_pad = lines.size();
  for (size_t i = 0; i < lines.size(); ++i)
  {
    if (lines[i].starts_with(CONTROLLERS_PREFIX))
      newest_pad = i;
  }
  const bool enabled = Enabled();
  for (size_t i = 0; i < lines.size(); ++i)
  {
    std::string& line = lines[i];
    if (!line.starts_with(PREFIX))
    {
      if (!replies_only)
        rest.push_back(std::move(line));
      continue;
    }
    if (!enabled)
    {
      ++Count().ignored;
      continue;
    }
    if (i < newest_pad && line.starts_with(CONTROLLERS_PREFIX))
    {
      ++Count().coalesced;
      continue;
    }
    Inbound in = Parse(line);
    if (replies_only && in.kind != Inbound::Kind::Reply)
      continue;
    // Page commands never enter the SDK. Keep invites and leaves in the overlay's
    // cancellable join slot, including while the SDK is still waiting for hello.
    bool sdk_push = false;
    if (in.kind == Inbound::Kind::Push && !in.body.contains("slug"))
    {
      const auto& type = in.body.get("type");
      sdk_push = type.is<std::string>() && type.get<std::string>() != "join" &&
                 type.get<std::string>() != "leave";
    }
    if (in.kind == Inbound::Kind::Reply || in.kind == Inbound::Kind::Net || sdk_push)
    {
      Waiting& w = Wait();
      std::lock_guard lock(w.mutex);
      if (w.online)
      {
        w.online(line);
        continue;
      }
    }
    Deliver(std::move(in));
  }
  return rest;
}

bool BeginQuit()
{
  Waiting& w = Wait();
  std::lock_guard lock(w.mutex);
  if (w.online && !w.closed)
    return true;
  w.closed = true;
  w.wake.notify_all();
  return false;
}

void Close()
{
  Waiting& w = Wait();
  std::lock_guard lock(w.mutex);
  w.closed = true;
  w.wake.notify_all();
}

void SetWriter(void (*writer)(const std::string& line))
{
  Waiting& w = Wait();
  std::lock_guard lock(w.mutex);
  w.writer = writer;
}

bool OpenOnline(void (*receive)(std::string&))
{
  Waiting& w = Wait();
  std::unique_lock lock(w.mutex);
  if (w.closed || !w.writer || w.online || !w.replies.empty() || !w.no_reply.empty())
    return false;
  w.online = receive;
  const auto writer = w.writer;
  lock.unlock();
  // The SDK queues hello at init. Advertise the gate before draining that queue.
  writer(Omc::YouGame::KitCaps::Bridge);
  return true;
}

bool WriteOnline(std::string_view line)
{
  Waiting& w = Wait();
  std::unique_lock lock(w.mutex);
  if (w.closed || !w.writer || !w.online)
    return false;
  const auto writer = w.writer;
  lock.unlock();
  if (line.ends_with('\n'))
    line.remove_suffix(1);  // Embed::Out adds its own newline.
  writer(std::string(line));
  return true;
}

void CloseOnline()
{
  Waiting& w = Wait();
  std::lock_guard lock(w.mutex);
  w.online = nullptr;
}

std::optional<picojson::object> Request(picojson::object request, std::chrono::milliseconds timeout,
                                        const std::function<bool()>& cancelled)
{
  const auto type = request.find("type");
  if (type == request.end() || !type->second.is<std::string>() ||
      !AllowedRequest(type->second.get<std::string>()) || request.count("id") ||
      request.count("re"))
  {
    ERROR_LOG_FMT(NETPLAY, "Orca bridge: refused to send a request it never makes");
    return std::nullopt;
  }
  Waiting& w = Wait();
  u64 id;
  void (*writer)(const std::string&);
  {
    std::lock_guard lock(w.mutex);
    if (w.online)
      return std::nullopt;
    if (w.closed || !w.writer)
    {
      WARN_LOG_FMT(NETPLAY, "Orca bridge: no {} to the app", w.closed ? "stdin" : "stdout");
      return std::nullopt;
    }
    id = ++w.next_id;
    writer = w.writer;
    w.replies.emplace(id, std::nullopt);
  }
  request["id"] = picojson::value(static_cast<double>(id));
  std::string line = std::string(PREFIX) + picojson::value(request).serialize();
  const auto forget = [&w, id] {
    std::lock_guard lock(w.mutex);
    w.replies.erase(id);
  };
  if (line.size() > MAX_OUTBOUND)
  {
    ERROR_LOG_FMT(NETPLAY, "Orca bridge: a {} request of {} bytes is too long to send",
                  type->second.get<std::string>(), line.size());
    forget();
    return std::nullopt;
  }
  ++Count().requests;
  writer(line);

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  std::unique_lock lock(w.mutex);
  while (true)
  {
    auto it = w.replies.find(id);
    if (it->second)
    {
      picojson::object reply = std::move(*it->second);
      w.replies.erase(it);
      return reply;
    }
    if (w.closed || std::chrono::steady_clock::now() >= deadline)
      break;
    if (cancelled)
    {
      lock.unlock();
      const bool stop = cancelled();
      lock.lock();
      if (stop)
        break;
      if (w.replies.find(id)->second)
        continue;
    }
    w.wake.wait_for(lock, std::chrono::milliseconds(20));
  }
  w.replies.erase(id);
  ++Count().unanswered;
  return std::nullopt;
}

bool SendNoReply(picojson::object request)
{
  const auto type = request.find("type");
  if (type == request.end() || !type->second.is<std::string>() ||
      !AllowedRequest(type->second.get<std::string>()) || request.count("id") ||
      request.count("re"))
  {
    ERROR_LOG_FMT(NETPLAY, "Orca bridge: refused to send a request it never makes");
    return false;
  }
  const std::string type_name = type->second.get<std::string>();
  Waiting& w = Wait();
  u64 id;
  void (*writer)(const std::string&);
  {
    std::lock_guard lock(w.mutex);
    if (w.closed || !w.writer || w.online)
      return false;
    id = ++w.next_id;
    writer = w.writer;
  }
  request["id"] = picojson::value(static_cast<double>(id));
  const std::string line = std::string(PREFIX) + picojson::value(request).serialize();
  if (line.size() > (type_name == "netSend" ? MAX_NET_OUTBOUND : MAX_OUTBOUND))
  {
    ERROR_LOG_FMT(NETPLAY, "Orca bridge: a {} request of {} bytes is too long to send", type_name,
                  line.size());
    return false;
  }
  {
    // Registered before it is written: the answer can come back before writer returns.
    std::lock_guard lock(w.mutex);
    w.no_reply.insert(id);
    while (w.no_reply.size() > MAX_NO_REPLY)
      w.no_reply.erase(w.no_reply.begin());
  }
  ++Count().requests;
  writer(line);
  return true;
}

u64 SetPushHandler(std::function<void(const picojson::object&)> handler)
{
  return SetHandler(Pushes(), std::move(handler));
}

u64 NewRoomGeneration(bool stdio)
{
  // Share the token sequence so a hosted handler can also supersede a pending room.
  return stdio ? SetPushHandler({}) : ++s_next_token;
}

void InstallRoomPushHandler(u64 generation, std::function<void(const picojson::object&)> handler)
{
  auto& pushes = Pushes();
  std::lock_guard lock(pushes.mutex);
  if (generation && pushes.token == generation)
    pushes.fn = std::move(handler);
}

void ClearPushHandler(u64 token)
{
  ClearHandler(Pushes(), token);
}

u64 SetControllersHandler(std::function<void(const picojson::value&)> handler)
{
  return SetHandler(Pads(), std::move(handler));
}

void ClearControllersHandler(u64 token)
{
  ClearHandler(Pads(), token);
}

u64 SetNetListener(std::function<void(const picojson::object&)> listener)
{
  return SetHandler(Net(), std::move(listener));
}

void ClearNetListener(u64 token)
{
  ClearHandler(Net(), token);
}

Stats GetStats()
{
  const Counters& c = Count();
  Stats s;
  s.replies = c.replies;
  s.unmatched = c.unmatched;
  s.controllers = c.controllers;
  s.coalesced = c.coalesced;
  s.pushes = c.pushes;
  s.net = c.net;
  s.no_reply = c.no_reply;
  s.no_reply_refused = c.no_reply_refused;
  s.ignored = c.ignored;
  s.requests = c.requests;
  s.unanswered = c.unanswered;
  return s;
}

void ResetForTests()
{
  Counters& c = Count();
  c.replies = c.unmatched = c.controllers = c.coalesced = c.pushes = c.net = c.no_reply =
      c.no_reply_refused = c.ignored = c.requests = c.unanswered = 0;
  Waiting& w = Wait();
  std::lock_guard lock(w.mutex);
  w.closed = false;
  w.replies.clear();
  w.no_reply.clear();
}

bool Heartbeat::Due(std::chrono::steady_clock::time_point now)
{
  if (m_next && now < *m_next)
    return false;
  m_next = now + HEARTBEAT_PERIOD;
  return true;
}
}  // namespace Orca::Bridge
