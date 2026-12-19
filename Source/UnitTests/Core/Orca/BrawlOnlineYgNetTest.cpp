// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The bridge's side of the app's network broker (netOpen/netSend/netClose and the "net" pushes),
// and BO mode's connections and queue on it (BrawlOnline/YgNet.h), against a fake app: lines go
// through Bridge::Route as the stdin reader would hand them over, requests are caught where Orca
// writes them, and the queue's requests go to an answering function in place of the bridge.

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <picojson.h>

#include "Core/Orca/Bridge.h"

#ifdef ORCA_BO_YOUGAME
#include "BrawlOnline/Online/Matchmaking.h"
#include "BrawlOnline/Online/OnlineSession.h"
#include "Core/Orca/BrawlOnline/YgNet.h"
#endif

namespace
{
using namespace std::chrono_literals;

void SetEnv(const char* name, const char* value)
{
#ifdef _WIN32
  _putenv_s(name, value ? value : "");
#else
  if (value)
    setenv(name, value, 1);
  else
    unsetenv(name);
#endif
}

// Sets a variable for one scope, then puts back what was there.
class ScopedEnv
{
public:
  ScopedEnv(const char* name, const char* value) : m_name(name)
  {
    if (const char* old = std::getenv(name))
      m_old = old;
    SetEnv(name, value);
  }
  ~ScopedEnv() { SetEnv(m_name, m_old ? m_old->c_str() : nullptr); }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
  const char* m_name;
  std::optional<std::string> m_old;
};

bool WaitUntil(const std::function<bool()>& done, std::chrono::milliseconds timeout = 5000ms)
{
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!done())
  {
    if (std::chrono::steady_clock::now() >= deadline)
      return false;
    std::this_thread::sleep_for(2ms);
  }
  return true;
}

picojson::object Obj(const std::string& json)
{
  picojson::value v;
  const std::string error = picojson::parse(v, json);
  EXPECT_TRUE(error.empty()) << error << " in " << json;
  return v.is<picojson::object>() ? v.get<picojson::object>() : picojson::object();
}

std::string StrOf(const picojson::object& o, const char* key)
{
  const auto it = o.find(key);
  return it != o.end() && it->second.is<std::string>() ? it->second.get<std::string>() : "";
}

double NumOf(const picojson::object& o, const char* key)
{
  const auto it = o.find(key);
  return it != o.end() && it->second.is<double>() ? it->second.get<double>() : -1.0;
}

// What Orca wrote to stdout, as the app would read it.
struct Written
{
  std::mutex mutex;
  std::vector<std::string> lines;
};
Written& Out()
{
  static Written written;
  return written;
}
void CaptureLine(const std::string& line)
{
  Written& w = Out();
  std::lock_guard lock(w.mutex);
  w.lines.push_back(line);
}
std::vector<std::string> WrittenLines()
{
  Written& w = Out();
  std::lock_guard lock(w.mutex);
  return w.lines;
}
// The request in a written line ("yg {...}").
picojson::object RequestIn(const std::string& line)
{
  return Obj(line.substr(Orca::Bridge::PREFIX.size()));
}

// YOUGAME_STDIO=1, the counters at zero, and Orca's lines caught.
class OrcaYgNetBridge : public ::testing::Test
{
protected:
  void SetUp() override
  {
    Orca::Bridge::ResetForTests();
    {
      std::lock_guard lock(Out().mutex);
      Out().lines.clear();
    }
    Orca::Bridge::SetWriter(&CaptureLine);
  }
  void TearDown() override
  {
    Orca::Bridge::SetWriter(nullptr);
    Orca::Bridge::ResetForTests();
  }

  ScopedEnv m_stdio{"YOUGAME_STDIO", "1"};
};
}  // namespace

// ---- The bridge ----

TEST_F(OrcaYgNetBridge, NetPushesGoToTheNetListener)
{
  std::vector<picojson::object> got;
  const u64 token =
      Orca::Bridge::SetNetListener([&got](const picojson::object& push) { got.push_back(push); });
  const std::vector<std::string> rest = Orca::Bridge::Route({
      R"(yg {"push":{"type":"net","conn":3,"event":"open"}})",
      "embed line",
      R"(yg {"push":{"type":"net","conn":3,"event":"message","data":"{\"t\":\"welcome\"}"}})",
      // A page's push never reaches the listener, even one that says "net".
      R"(yg {"push":{"slug":"bo","type":"net","conn":3,"event":"close"}})",
  });
  Orca::Bridge::ClearNetListener(token);
  ASSERT_EQ(rest, std::vector<std::string>{"embed line"});
  ASSERT_EQ(got.size(), 2u);
  EXPECT_EQ(NumOf(got[0], "conn"), 3.0);
  EXPECT_EQ(StrOf(got[0], "event"), "open");
  EXPECT_EQ(StrOf(got[1], "data"), R"({"t":"welcome"})");
  const Orca::Bridge::Stats stats = Orca::Bridge::GetStats();
  EXPECT_EQ(stats.net, 2u);
  EXPECT_EQ(stats.ignored, 1u);  // the page's, with no push handler set

  // With no listener the event is dropped and counted.
  Orca::Bridge::Route({R"(yg {"push":{"type":"net","conn":3,"event":"open"}})"});
  EXPECT_EQ(Orca::Bridge::GetStats().net, 2u);
  EXPECT_EQ(Orca::Bridge::GetStats().ignored, 2u);
}

TEST_F(OrcaYgNetBridge, OnlyNetEventsMayBeBig)
{
  // A room's welcome of 1 MiB, whole in one event.
  const std::string frame = R"({"t":"welcome","pad":")" + std::string(1024 * 1024, 'x') + R"("})";
  // As the app writes it: "type" first (picojson would sort the keys).
  const std::string body = R"({"push":{"type":"net","conn":1,"event":"message","data":)" +
                           picojson::value(frame).serialize() + "}}";
  const std::string line = std::string(Orca::Bridge::PREFIX) + body;
  ASSERT_TRUE(line.starts_with(Orca::Bridge::NET_PUSH_PREFIX));
  ASSERT_GT(line.size(), Orca::Bridge::MAX_LINE);

  const Orca::Bridge::Inbound in = Orca::Bridge::Parse(line);
  ASSERT_EQ(in.kind, Orca::Bridge::Inbound::Kind::Net);
  EXPECT_EQ(StrOf(in.body.get<picojson::object>(), "data"), frame);

  // Any other push that long is dropped, as before.
  const std::string other = R"(yg {"push":{"slug":"bo","cmd":"leave","pad":")" +
                            std::string(Orca::Bridge::MAX_INBOUND, 'x') + R"("}})";
  EXPECT_EQ(Orca::Bridge::Parse(other).kind, Orca::Bridge::Inbound::Kind::Ignored);
  // And so is a net event past its own limit.
  const std::string huge = std::string(Orca::Bridge::NET_PUSH_PREFIX) +
                           R"(,"conn":1,"event":"message","data":")" +
                           std::string(Orca::Bridge::MAX_NET_INBOUND, 'x') + R"("}})";
  EXPECT_EQ(Orca::Bridge::Parse(huge).kind, Orca::Bridge::Inbound::Kind::Ignored);

  // The stdin reader's splitter keeps the big event whole, in pieces as reads bring it, and still
  // drops any other line past MAX_LINE.
  Orca::Bridge::LineSplitter splitter(Orca::Bridge::MAX_LINE, Orca::Bridge::NET_PUSH_PREFIX,
                                      Orca::Bridge::MAX_NET_LINE);
  const std::string long_other = "yg " + std::string(Orca::Bridge::MAX_LINE + 10, 'y');
  const std::string stream = line + "\n" + long_other + "\nshort\n";
  std::vector<std::string> out;
  for (size_t at = 0; at < stream.size(); at += 4096)
  {
    for (std::string& l : splitter.Feed(std::string_view(stream).substr(at, 4096)))
      out.push_back(std::move(l));
  }
  ASSERT_EQ(out.size(), 2u);
  EXPECT_EQ(out[0], line);
  EXPECT_EQ(out[1], "short");
  EXPECT_EQ(splitter.Dropped(), 1u);

  // The plain splitter is unchanged: the big event is dropped too.
  Orca::Bridge::LineSplitter plain(Orca::Bridge::MAX_LINE);
  EXPECT_EQ(plain.Feed(line + "\nok\n"), std::vector<std::string>{"ok"});
}

TEST_F(OrcaYgNetBridge, SendNoReplyDropsItsAnswer)
{
  picojson::object send;
  send["type"] = picojson::value(std::string("netSend"));
  send["conn"] = picojson::value(4.0);
  send["data"] = picojson::value(std::string("hi"));
  ASSERT_TRUE(Orca::Bridge::SendNoReply(send));
  const std::vector<std::string> lines = WrittenLines();
  ASSERT_EQ(lines.size(), 1u);
  const picojson::object written = RequestIn(lines[0]);
  EXPECT_EQ(StrOf(written, "type"), "netSend");
  EXPECT_EQ(StrOf(written, "data"), "hi");
  const double id = NumOf(written, "id");
  ASSERT_GE(id, 1.0);

  // The broker refuses it (not open yet): dropped and counted, never "unmatched".
  const std::string answer = "yg {\"re\":" + std::to_string(static_cast<u64>(id)) +
                             R"(,"ok":false,"error":"not open","code":"not_open"})";
  Orca::Bridge::Route({answer});
  Orca::Bridge::Stats stats = Orca::Bridge::GetStats();
  EXPECT_EQ(stats.no_reply, 1u);
  EXPECT_EQ(stats.no_reply_refused, 1u);
  EXPECT_EQ(stats.unmatched, 0u);
  // A second answer to it is just unmatched.
  Orca::Bridge::Route({answer});
  EXPECT_EQ(Orca::Bridge::GetStats().unmatched, 1u);

  // Only the requests Orca makes, and nothing past the netSend limit.
  picojson::object other;
  other["type"] = picojson::value(std::string("openUrl"));
  EXPECT_FALSE(Orca::Bridge::SendNoReply(other));
  send["data"] = picojson::value(std::string(Orca::Bridge::MAX_NET_OUTBOUND, 'z'));
  EXPECT_FALSE(Orca::Bridge::SendNoReply(send));
  EXPECT_EQ(WrittenLines().size(), 1u);
  for (const char* type : {"netOpen", "netSend", "netClose", "mpQueue", "mpResult"})
    EXPECT_TRUE(Orca::Bridge::AllowedRequest(type)) << type;
}

#ifdef ORCA_BO_YOUGAME
namespace
{
using Orca::BoMode::YgConn;
using Orca::BoMode::YgEvent;
using Orca::BoMode::YgNet;
using Orca::BoMode::YgQueue;

void PushEvent(YgNet& net, int conn, const std::string& event)
{
  picojson::object p;
  p["type"] = picojson::value(std::string("net"));
  p["conn"] = picojson::value(static_cast<double>(conn));
  p["event"] = picojson::value(event);
  net.OnPush(p);
}

void PushMessage(YgNet& net, int conn, const std::string& data)
{
  picojson::object p;
  p["type"] = picojson::value(std::string("net"));
  p["conn"] = picojson::value(static_cast<double>(conn));
  p["event"] = picojson::value(std::string("message"));
  p["data"] = picojson::value(data);
  net.OnPush(p);
}

void PushError(YgNet& net, int conn, const std::string& code, const std::string& message)
{
  picojson::object p;
  p["type"] = picojson::value(std::string("net"));
  p["conn"] = picojson::value(static_cast<double>(conn));
  p["event"] = picojson::value(std::string("error"));
  p["code"] = picojson::value(code);
  p["message"] = picojson::value(message);
  net.OnPush(p);
}

void PushClose(YgNet& net, int conn, int code, const std::string& reason)
{
  picojson::object p;
  p["type"] = picojson::value(std::string("net"));
  p["conn"] = picojson::value(static_cast<double>(conn));
  p["event"] = picojson::value(std::string("close"));
  p["code"] = picojson::value(static_cast<double>(code));
  p["reason"] = picojson::value(reason);
  net.OnPush(p);
}

// The app's broker and ticket minting, answering at once. Connection ids count up from 1; tickets
// are "T1", "T2", ... unless `ticket_answer` is set.
class FakeApp
{
public:
  FakeApp()
      : net(
            [this](picojson::object request, std::chrono::milliseconds,
                   const std::function<bool()>&) { return Answer(std::move(request)); },
            [this](picojson::object request) {
              std::lock_guard lock(m_mutex);
              m_sends.push_back(std::move(request));
              return true;
            })
  {
  }

  std::optional<picojson::object> ticket_answer;
  std::string ticket_room;

  size_t Count(const std::string& type)
  {
    std::lock_guard lock(m_mutex);
    size_t n = 0;
    for (const picojson::object& r : m_requests)
      n += StrOf(r, "type") == type ? 1 : 0;
    return n;
  }
  // The nth request of a type (0-based).
  picojson::object Request(const std::string& type, size_t nth)
  {
    std::lock_guard lock(m_mutex);
    for (const picojson::object& r : m_requests)
    {
      if (StrOf(r, "type") == type && nth-- == 0)
        return r;
    }
    return {};
  }
  // The netClose requests sent for a connection.
  std::vector<picojson::object> Closes(int conn)
  {
    std::lock_guard lock(m_mutex);
    std::vector<picojson::object> out;
    for (const picojson::object& s : m_sends)
    {
      if (StrOf(s, "type") == "netClose" && NumOf(s, "conn") == conn)
        out.push_back(s);
    }
    return out;
  }

  // Its functions use the members below; nothing calls them while it is made or destroyed.
  YgNet net;

private:
  std::optional<picojson::object> Answer(picojson::object request)
  {
    std::lock_guard lock(m_mutex);
    const std::string type = StrOf(request, "type");
    m_requests.push_back(request);
    if (type == "mpTicket")
    {
      if (ticket_answer)
        return ticket_answer;
      ++m_tickets;
      picojson::object player;
      player["name"] = picojson::value(std::string("Ann"));
      picojson::object result;
      result["ticket"] = picojson::value("T" + std::to_string(m_tickets));
      result["player"] = picojson::value(player);
      if (!ticket_room.empty())
        result["room"] = picojson::value(ticket_room);
      picojson::object answer;
      answer["ok"] = picojson::value(true);
      answer["result"] = picojson::value(result);
      return answer;
    }
    if (type == "netOpen")
    {
      picojson::object result;
      result["conn"] = picojson::value(static_cast<double>(++m_conns));
      picojson::object answer;
      answer["ok"] = picojson::value(true);
      answer["result"] = picojson::value(result);
      return answer;
    }
    return std::nullopt;
  }

  std::mutex m_mutex;
  std::vector<picojson::object> m_requests;
  std::vector<picojson::object> m_sends;
  int m_tickets = 0;
  int m_conns = 0;
};

constexpr char WELCOME_P2[] =
    R"({"t":"welcome","me":"p2","room":{"code":"ROOM1","size":2},"players":[{"id":"p2","name":"Ann"}],"host":"p2","state":"lobby"})";
constexpr char JOIN_P1[] =
    R"({"t":"join","player":{"id":"p1","name":"Bob"},"players":[{"id":"p2","name":"Ann"},{"id":"p1","name":"Bob"}],"host":"p2"})";
}  // namespace

TEST(OrcaYgNetQueue, UnrankedFromTicketToRoom)
{
  ScopedEnv compat("ORCA_BO_COMPAT", nullptr);
  FakeApp app;
  std::mutex states_mutex;
  std::vector<YgQueue::State> states;
  std::shared_ptr<YgConn> room;
  {
    YgQueue queue(app.net, YgQueue::Params{});
    queue.SetStateListener([&](YgQueue::State s) {
      std::lock_guard lock(states_mutex);
      states.push_back(s);
    });
    queue.Start();

    // Minted, then queued on /match.
    ASSERT_TRUE(WaitUntil([&] { return app.Count("netOpen") == 1; }));
    const picojson::object ticket = app.Request("mpTicket", 0);
    EXPECT_EQ(NumOf(ticket, "players"), 2.0);
    EXPECT_EQ(StrOf(ticket, "mode"), "unranked");
    ASSERT_TRUE(ticket.count("ranked"));
    EXPECT_FALSE(ticket.at("ranked").get<bool>());
    ASSERT_TRUE(ticket.count("lobby") && ticket.at("lobby").is<picojson::object>());
    EXPECT_EQ(StrOf(ticket.at("lobby").get<picojson::object>(), "compatibility"), "bo-orca-1");
    const picojson::object open_queue = app.Request("netOpen", 0);
    EXPECT_EQ(StrOf(open_queue, "ticket"), "T1");
    EXPECT_FALSE(open_queue.count("room"));

    PushEvent(app.net, 1, "open");
    PushMessage(app.net, 1, R"({"t":"searching"})");
    PushMessage(app.net, 1, R"({"t":"matched","room":"ROOM1","slot":1,"ticket":"rt"})");

    // The queue's connection closes; the room opens with the same ticket and its code.
    ASSERT_TRUE(WaitUntil([&] { return app.Count("netOpen") == 2; }));
    const picojson::object open_room = app.Request("netOpen", 1);
    EXPECT_EQ(StrOf(open_room, "ticket"), "T1");
    EXPECT_EQ(StrOf(open_room, "room"), "ROOM1");
    ASSERT_EQ(app.Closes(1).size(), 1u);
    EXPECT_EQ(NumOf(app.Closes(1)[0], "code"), 1000.0);
    EXPECT_EQ(app.Count("mpTicket"), 1u);

    // The welcome alone isn't a match: the other player isn't in yet.
    PushEvent(app.net, 2, "open");
    PushMessage(app.net, 2, WELCOME_P2);
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(queue.GetState(), YgQueue::State::Joining);
    PushMessage(app.net, 2, JOIN_P1);
    ASSERT_TRUE(WaitUntil([&] { return queue.GetState() == YgQueue::State::Ready; }));

    std::optional<YgQueue::Matched> matched = queue.TakeMatched();
    ASSERT_TRUE(matched.has_value());
    EXPECT_EQ(matched->room, "ROOM1");
    EXPECT_EQ(matched->slot, 1);
    EXPECT_EQ(matched->my_id, "p2");
    EXPECT_EQ(matched->my_name, "Ann");
    EXPECT_EQ(matched->peer_id, "p1");
    EXPECT_EQ(matched->peer_name, "Bob");
    EXPECT_EQ(queue.Tickets(), 1);
    room = std::move(matched->conn);
  }
  ASSERT_TRUE(room);
  EXPECT_TRUE(room->IsOpen());
  EXPECT_EQ(room->Id(), 2);
  // The frames read on the way are left for whoever plays the match, in order.
  ASSERT_EQ(room->Waiting(), 2u);
  const std::optional<YgEvent> first = room->Pop();
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->kind, YgEvent::Kind::Message);
  EXPECT_EQ(first->data, WELCOME_P2);
  EXPECT_TRUE(room->Send(R"({"t":"msg","d":1})"));
  EXPECT_FALSE(room->Send(std::string(YgConn::MAX_MESSAGE + 1, 'x')));
  room.reset();
  EXPECT_EQ(app.Closes(2).size(), 1u);  // dropped: closed for the app too
  {
    std::lock_guard lock(states_mutex);
    EXPECT_EQ(states, (std::vector<YgQueue::State>{YgQueue::State::Minting,
                                                    YgQueue::State::Queued,
                                                    YgQueue::State::Joining,
                                                    YgQueue::State::Ready}));
  }
}

TEST(OrcaYgNetQueue, DirectOpensItsOwnRoom)
{
  FakeApp app;
  YgQueue::Params params;
  params.kind = YgQueue::Kind::Direct;
  params.direct = "bo0123456789";
  params.compatibility = "bo-test";
  YgQueue queue(app.net, std::move(params));
  queue.Start();
  ASSERT_TRUE(WaitUntil([&] { return app.Count("netOpen") == 1; }));
  const picojson::object ticket = app.Request("mpTicket", 0);
  EXPECT_EQ(StrOf(ticket, "room"), "bo0123456789");
  EXPECT_FALSE(ticket.count("direct"));
  EXPECT_EQ(StrOf(ticket, "mode"), "unranked");
  ASSERT_TRUE(ticket.count("ranked"));
  EXPECT_FALSE(ticket.at("ranked").get<bool>());
  EXPECT_EQ(StrOf(ticket.at("lobby").get<picojson::object>(), "compatibility"), "bo-test");
  EXPECT_FALSE(app.Request("netOpen", 0).count("room"));
  // Events before the answer is in hand are kept for it.
  PushEvent(app.net, 1, "open");
  PushMessage(app.net, 1,
              R"({"t":"welcome","me":"p1","room":{"code":"DUO"},"players":[{"id":"p1","name":"Ann"},{"id":"p2","name":"Bob"}],"host":"p1"})");
  ASSERT_TRUE(WaitUntil([&] { return queue.GetState() == YgQueue::State::Ready; }));
  std::optional<YgQueue::Matched> matched = queue.TakeMatched();
  ASSERT_TRUE(matched.has_value());
  EXPECT_EQ(matched->room, "DUO");
  EXPECT_EQ(matched->slot, 0);  // the room's host
  EXPECT_EQ(matched->peer_name, "Bob");
  EXPECT_EQ(app.Count("netOpen"), 1u);
}

TEST(OrcaYgNetQueue, DirectRoomCodeIsTheSameFromBothSides)
{
  const std::string a = Orca::BoMode::DirectRoomCode("ANNX#12", "bobx#7");
  EXPECT_EQ(a, Orca::BoMode::DirectRoomCode("BOBX#7", " annx#12"));
  ASSERT_EQ(a.size(), 12u);
  EXPECT_EQ(a.substr(0, 2), "bo");
  for (const char c : a)
    EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'));
  EXPECT_NE(a, Orca::BoMode::DirectRoomCode("ANNX#12", "BOBX#8"));
  EXPECT_TRUE(Orca::BoMode::DirectRoomCode("", "BOBX#7").empty());
}

TEST(OrcaYgNetQueue, CancelMidQueueClosesTheConnection)
{
  FakeApp app;
  YgQueue queue(app.net, YgQueue::Params{});
  queue.Start();
  ASSERT_TRUE(WaitUntil([&] {
    return app.Count("netOpen") == 1 && queue.GetState() == YgQueue::State::Queued;
  }));
  PushEvent(app.net, 1, "open");
  PushMessage(app.net, 1, R"({"t":"searching"})");
  queue.Cancel();
  ASSERT_TRUE(WaitUntil([&] { return queue.GetState() == YgQueue::State::Cancelled; }));
  const std::vector<picojson::object> closes = app.Closes(1);
  ASSERT_EQ(closes.size(), 1u);
  EXPECT_EQ(NumOf(closes[0], "code"), 1000.0);
  EXPECT_EQ(StrOf(closes[0], "reason"), "cancelled");
  EXPECT_FALSE(queue.TakeMatched().has_value());
  EXPECT_EQ(app.Count("netOpen"), 1u);
}

TEST(OrcaYgNetQueue, CancelSwitchStopsTheSearch)
{
  FakeApp app;
  std::atomic<bool> stop{false};
  YgQueue::Params params;
  params.cancelled = [&stop] { return stop.load(); };
  YgQueue queue(app.net, std::move(params));
  queue.Start();
  ASSERT_TRUE(WaitUntil([&] { return queue.GetState() == YgQueue::State::Queued; }));
  stop = true;
  ASSERT_TRUE(WaitUntil([&] { return queue.GetState() == YgQueue::State::Cancelled; }));
  EXPECT_EQ(app.Closes(1).size(), 1u);
}

TEST(OrcaYgNetQueue, RefusedTicketIsAnErrorWithItsCode)
{
  FakeApp app;
  app.ticket_answer =
      Obj(R"({"re":1,"ok":false,"error":"This build is too old","code":"update_required"})");
  YgQueue queue(app.net, YgQueue::Params{});
  queue.Run();
  EXPECT_EQ(queue.GetState(), YgQueue::State::Error);
  EXPECT_EQ(queue.ErrorCode(), "update_required");
  EXPECT_EQ(queue.ErrorMessage(), "Update this game to play online.");
  EXPECT_EQ(app.Count("netOpen"), 0u);

  // An unknown code keeps the app's words.
  FakeApp other;
  other.ticket_answer = Obj(R"({"re":1,"ok":false,"error":"Pick a listing first"})");
  YgQueue second(other.net, YgQueue::Params{});
  second.Run();
  EXPECT_EQ(second.GetState(), YgQueue::State::Error);
  EXPECT_EQ(second.ErrorCode(), "refused");
  EXPECT_EQ(second.ErrorMessage(), "Pick a listing first");
}

TEST(OrcaYgNetQueue, RoomsServerRefusalNamesItsCode)
{
  FakeApp app;
  YgQueue queue(app.net, YgQueue::Params{});
  queue.Start();
  ASSERT_TRUE(WaitUntil([&] { return app.Count("netOpen") == 1; }));
  PushError(app.net, 1, "refused", "the rooms server answered 403 [rate_opens]: slow down");
  PushClose(app.net, 1, 1006, "");
  ASSERT_TRUE(WaitUntil([&] { return queue.GetState() == YgQueue::State::Error; }));
  EXPECT_EQ(queue.ErrorCode(), "rate_opens");
  EXPECT_EQ(queue.ErrorMessage(), "Too many tries at once. Wait a moment and try again.");
}

TEST(OrcaYgNetQueue, SearchErrorFrameEndsTheSearch)
{
  FakeApp app;
  YgQueue queue(app.net, YgQueue::Params{});
  queue.Start();
  ASSERT_TRUE(WaitUntil([&] { return app.Count("netOpen") == 1; }));
  PushEvent(app.net, 1, "open");
  PushMessage(app.net, 1, R"({"t":"search-error","code":"quickplay_full"})");
  ASSERT_TRUE(WaitUntil([&] { return queue.GetState() == YgQueue::State::Error; }));
  EXPECT_EQ(queue.ErrorCode(), "quickplay_full");
  EXPECT_EQ(app.Closes(1).size(), 1u);
}

TEST(OrcaYgNetConn, UnknownAndMalformedEventsAreIgnored)
{
  FakeApp app;
  PushMessage(app.net, 99, "{}");
  PushEvent(app.net, 98, "close");
  picojson::object no_conn = Obj(R"({"type":"net","event":"open"})");
  app.net.OnPush(no_conn);
  picojson::object bad_event = Obj(R"({"type":"net","conn":1,"event":"explode"})");
  app.net.OnPush(bad_event);
  picojson::object no_data = Obj(R"({"type":"net","conn":1,"event":"message"})");
  app.net.OnPush(no_data);
  YgNet::Stats stats = app.net.GetStats();
  EXPECT_EQ(stats.unknown, 2u);
  EXPECT_EQ(stats.malformed, 3u);
  EXPECT_EQ(stats.delivered, 0u);

  // A connection's events stop at its close; later ones for its id are unknown.
  std::shared_ptr<YgConn> conn = YgConn::Open(app.net, "T", "", 1000ms);
  ASSERT_TRUE(conn);
  EXPECT_FALSE(conn->IsOpen());
  EXPECT_FALSE(conn->Send("early"));  // not open yet
  PushEvent(app.net, conn->Id(), "open");
  EXPECT_TRUE(conn->IsOpen());
  PushClose(app.net, conn->Id(), 4000, "bye");
  PushMessage(app.net, conn->Id(), "late");
  EXPECT_TRUE(conn->IsClosed());
  ASSERT_EQ(conn->Waiting(), 2u);
  EXPECT_EQ(conn->Pop()->kind, YgEvent::Kind::Open);
  const std::optional<YgEvent> close = conn->Pop();
  ASSERT_TRUE(close.has_value());
  EXPECT_EQ(close->kind, YgEvent::Kind::Close);
  EXPECT_EQ(close->close_code, 4000);
  EXPECT_EQ(close->reason, "bye");
  EXPECT_EQ(app.net.GetStats().unknown, 3u);
  conn.reset();
  EXPECT_TRUE(app.Closes(1).empty());  // closed by the app already: nothing to send back
}

// The connection over the real bridge: the request is written, the events and the answer come back
// through Route, the events first (the broker may send them before its answer).
TEST_F(OrcaYgNetBridge, ConnectionOverTheBridge)
{
  YgNet net(
      [](picojson::object request, std::chrono::milliseconds timeout,
         const std::function<bool()>& cancelled) {
        return Orca::Bridge::Request(std::move(request), timeout, cancelled);
      },
      [](picojson::object request) { return Orca::Bridge::SendNoReply(std::move(request)); });
  struct Listening
  {
    u64 token;
    ~Listening() { Orca::Bridge::ClearNetListener(token); }
  } listening{
      Orca::Bridge::SetNetListener([&net](const picojson::object& push) { net.OnPush(push); })};
  std::shared_ptr<YgConn> conn;
  std::thread opener([&] { conn = YgConn::Open(net, "TK", "ROOM9", 2000ms); });
  if (!WaitUntil([] { return !WrittenLines().empty(); }))
  {
    opener.join();
    FAIL() << "no netOpen written";
  }
  const picojson::object open = RequestIn(WrittenLines()[0]);
  EXPECT_EQ(StrOf(open, "type"), "netOpen");
  EXPECT_EQ(StrOf(open, "ticket"), "TK");
  EXPECT_EQ(StrOf(open, "room"), "ROOM9");
  const std::string id = std::to_string(static_cast<u64>(NumOf(open, "id")));
  Orca::Bridge::Route({
      R"(yg {"push":{"type":"net","conn":7,"event":"open"}})",
      R"(yg {"push":{"type":"net","conn":7,"event":"message","data":"{\"t\":\"welcome\"}"}})",
      "yg {\"re\":" + id + R"(,"ok":true,"result":{"conn":7}})",
  });
  opener.join();
  ASSERT_TRUE(conn);
  EXPECT_EQ(conn->Id(), 7);
  EXPECT_TRUE(conn->IsOpen());
  ASSERT_EQ(conn->Waiting(), 2u);
  EXPECT_EQ(conn->Pop()->kind, YgEvent::Kind::Open);
  EXPECT_EQ(conn->Pop()->data, R"({"t":"welcome"})");
  EXPECT_EQ(net.GetStats().held, 2u);

  ASSERT_TRUE(conn->Send(R"({"t":"msg","d":"hi"})"));
  conn->Close(4001, "done");
  const std::vector<std::string> lines = WrittenLines();
  ASSERT_EQ(lines.size(), 3u);
  const picojson::object send = RequestIn(lines[1]);
  EXPECT_EQ(StrOf(send, "type"), "netSend");
  EXPECT_EQ(NumOf(send, "conn"), 7.0);
  EXPECT_EQ(StrOf(send, "data"), R"({"t":"msg","d":"hi"})");
  const picojson::object close = RequestIn(lines[2]);
  EXPECT_EQ(StrOf(close, "type"), "netClose");
  EXPECT_EQ(NumOf(close, "code"), 4001.0);
  EXPECT_EQ(StrOf(close, "reason"), "done");
  conn.reset();
  EXPECT_EQ(WrittenLines().size(), 3u);  // closed once
}

// ---- Online::Matchmaking on the queue ----

namespace
{
// The queue's network for one test.
class UseNet
{
public:
  explicit UseNet(YgNet& net) { Orca::BoMode::SetNetForTests(&net); }
  ~UseNet() { Orca::BoMode::SetNetForTests(nullptr); }
  UseNet(const UseNet&) = delete;
  UseNet& operator=(const UseNet&) = delete;
};
}  // namespace

TEST(OrcaYgNetMatchmaking, UnrankedMatchConnects)
{
  using Online::Matchmaking;
  FakeApp app;
  UseNet use(app.net);
  std::atomic<int> connected{0};
  std::optional<Online::Match> handed;
  std::mutex handed_mutex;
  {
    Matchmaking mm(nullptr, [&](const Online::Match& match, Online::P2PLink&) {
      {
        std::lock_guard lock(handed_mutex);
        handed = match;
      }
      ++connected;
    });
    Matchmaking::SearchSettings settings;
    settings.mode = Matchmaking::Mode::Unranked;
    mm.FindMatch(settings);
    EXPECT_TRUE(mm.IsSearching());
    ASSERT_TRUE(WaitUntil([&] {
      return mm.GetState() == Matchmaking::State::Matchmaking && app.Count("netOpen") == 1;
    }));
    PushEvent(app.net, 1, "open");
    PushMessage(app.net, 1, R"({"t":"matched","room":"ROOM1","slot":0})");
    ASSERT_TRUE(WaitUntil([&] { return app.Count("netOpen") == 2; }));
    ASSERT_TRUE(
        WaitUntil([&] { return mm.GetState() == Matchmaking::State::OpponentConnecting; }));
    PushEvent(app.net, 2, "open");
    PushMessage(
        app.net, 2,
        R"({"t":"welcome","me":"p1","room":{"code":"ROOM1"},"players":[{"id":"p1","name":"Ann"},{"id":"p2","name":"Bob"}],"host":"p1"})");
    ASSERT_TRUE(WaitUntil([&] { return connected.load() == 1; }));
    EXPECT_EQ(mm.GetState(), Matchmaking::State::ConnectionSuccess);
    EXPECT_FALSE(mm.IsSearching());
    EXPECT_EQ(mm.GetTicketCount(), 1);
    EXPECT_EQ(mm.GetConnectAttempts(), 1);
    EXPECT_EQ(mm.LocalPlayerIndex(), 0);
    EXPECT_EQ(mm.RemotePlayerCount(), 1);
    EXPECT_FALSE(mm.TakeLink().IsOpen());
    const std::optional<Online::Match> match = mm.GetMatch();
    ASSERT_TRUE(match.has_value());
    EXPECT_EQ(match->match_id, "ROOM1");
    EXPECT_EQ(match->mode, static_cast<int>(Matchmaking::Mode::Unranked));
    EXPECT_TRUE(match->is_host);
    ASSERT_EQ(match->players.size(), 2u);
    EXPECT_EQ(match->players[0].uid, "yg:p1");
    EXPECT_EQ(match->players[0].display_name, "Ann");
    EXPECT_EQ(match->players[0].port, 1);
    EXPECT_TRUE(match->players[0].is_local);
    EXPECT_EQ(match->players[1].uid, "yg:p2");
    EXPECT_EQ(match->players[1].display_name, "Bob");
    EXPECT_EQ(match->players[1].port, 2);
    EXPECT_FALSE(match->players[1].is_local);
    EXPECT_FALSE(match->players[1].chat_messages.empty());
    std::lock_guard lock(handed_mutex);
    ASSERT_TRUE(handed.has_value());
    EXPECT_EQ(handed->match_id, "ROOM1");
  }
  // The room is kept for the session backend, once.
  std::shared_ptr<YgConn> room = Orca::BoMode::TakeRoom("ROOM1");
  ASSERT_TRUE(room);
  EXPECT_TRUE(room->IsOpen());
  EXPECT_EQ(room->Id(), 2);
  EXPECT_FALSE(Orca::BoMode::TakeRoom("ROOM1"));
}

TEST(OrcaYgNetMatchmaking, ShuttingDownMidSearchClosesTheQueue)
{
  using Online::Matchmaking;
  FakeApp app;
  UseNet use(app.net);
  auto mm = std::make_unique<Matchmaking>(nullptr);
  Matchmaking::SearchSettings settings;
  settings.mode = Matchmaking::Mode::Ranked;
  mm->FindMatch(settings);
  ASSERT_TRUE(WaitUntil([&] {
    return mm->GetState() == Matchmaking::State::Matchmaking && app.Count("netOpen") == 1;
  }));
  const picojson::object ticket = app.Request("mpTicket", 0);
  EXPECT_EQ(StrOf(ticket, "mode"), "ranked");
  EXPECT_TRUE(ticket.at("ranked").get<bool>());
  mm.reset();
  EXPECT_EQ(app.Closes(1).size(), 1u);
}

TEST(OrcaYgNetMatchmaking, RefusedTicketIsTheTicketsError)
{
  using Online::Matchmaking;
  FakeApp app;
  app.ticket_answer = Obj(R"({"re":1,"ok":false,"error":"x","code":"ranked_signed_out"})");
  UseNet use(app.net);
  Matchmaking mm(nullptr);
  Matchmaking::SearchSettings settings;
  settings.mode = Matchmaking::Mode::Ranked;
  mm.FindMatch(settings);
  ASSERT_TRUE(
      WaitUntil([&] { return mm.GetState() == Matchmaking::State::ErrorEncountered; }));
  EXPECT_EQ(mm.GetErrorSource(), Matchmaking::ErrorSource::CreateTicket);
  EXPECT_EQ(mm.GetErrorMessage(), "Sign in to YouGame to play Ranked.");
  EXPECT_FALSE(mm.GetMatch().has_value());

  // A new search after an error starts over.
  app.ticket_answer.reset();
  settings.mode = Matchmaking::Mode::Unranked;
  mm.FindMatch(settings);
  ASSERT_TRUE(WaitUntil([&] { return mm.GetState() == Matchmaking::State::Matchmaking; }));
  EXPECT_EQ(mm.GetErrorSource(), Matchmaking::ErrorSource::None);
}
#endif
