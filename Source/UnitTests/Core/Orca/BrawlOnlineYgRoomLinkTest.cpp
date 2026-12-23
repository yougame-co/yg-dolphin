// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// BO mode's link to the other player over the match's YouGame room (BrawlOnline/YgRoomLink.h),
// against a fake relay: two YgNets, one per player, whose netSend requests a relay thread turns
// into the room's frames for the other player (rooms/src/index.ts, case "msg": {"t":"msg","d",
// "to"} in, {"t":"msg","from","d"} out), and whose netClose becomes the other player's "leave".

#include <gtest/gtest.h>

#ifdef ORCA_BO_YOUGAME

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <picojson.h>

#include "Core/Orca/BrawlOnline/YgNet.h"
#include "Core/Orca/BrawlOnline/YgRoomLink.h"
#include "Core/Orca/Engine/MatchTypes.h"

namespace
{
using namespace std::chrono_literals;
using Orca::BoMode::Base64Decode;
using Orca::BoMode::Base64Encode;
using Orca::BoMode::RankedFinish;
using Orca::BoMode::RankedWinFromGames;
using Orca::BoMode::YgConn;
using Orca::BoMode::YgNet;
using Orca::BoMode::YgRoomLink;
using Orca::BoMode::YgSendBudget;
using Clock = std::chrono::steady_clock;

bool WaitUntil(const std::function<bool()>& done, std::chrono::milliseconds timeout = 5000ms)
{
  const auto deadline = Clock::now() + timeout;
  while (!done())
  {
    if (Clock::now() >= deadline)
      return false;
    std::this_thread::sleep_for(2ms);
  }
  return true;
}

std::optional<picojson::object> ParseObject(const std::string& text)
{
  picojson::value v;
  if (!picojson::parse(v, text).empty() || !v.is<picojson::object>())
    return std::nullopt;
  return v.get<picojson::object>();
}

std::string StrOf(const picojson::object& o, const char* key)
{
  const auto it = o.find(key);
  return it != o.end() && it->second.is<std::string>() ? it->second.get<std::string>() :
                                                         std::string();
}

double NumOf(const picojson::object& o, const char* key)
{
  const auto it = o.find(key);
  return it != o.end() && it->second.is<double>() ? it->second.get<double>() : -1.0;
}

picojson::object NetPush(int conn, const std::string& event)
{
  picojson::object p;
  p["type"] = picojson::value(std::string("net"));
  p["conn"] = picojson::value(static_cast<double>(conn));
  p["event"] = picojson::value(event);
  return p;
}

void PushMessage(YgNet& net, int conn, const std::string& data)
{
  picojson::object p = NetPush(conn, "message");
  p["data"] = picojson::value(data);
  net.OnPush(p);
}

void PushClose(YgNet& net, int conn, int code, const std::string& reason)
{
  picojson::object p = NetPush(conn, "close");
  p["code"] = picojson::value(static_cast<double>(code));
  p["reason"] = picojson::value(reason);
  net.OnPush(p);
}

std::string LeaveFrame(const std::string& id)
{
  picojson::object player;
  player["id"] = picojson::value(id);
  player["name"] = picojson::value(std::string("someone"));
  picojson::object frame;
  frame["t"] = picojson::value(std::string("leave"));
  frame["reason"] = picojson::value(std::string("left"));
  frame["player"] = picojson::value(player);
  frame["host"] = picojson::value(std::string("pa"));
  return picojson::value(frame).serialize();
}

std::string RelayedFrame(const std::string& from, const std::string& d)
{
  picojson::object frame;
  frame["t"] = picojson::value(std::string("msg"));
  frame["from"] = picojson::value(from);
  frame["d"] = picojson::value(d);
  return picojson::value(frame).serialize();
}

// One netSend as the broker got it.
struct Sent
{
  Clock::time_point at;
  int side = 0;
  std::string data;
};

// Two players in one room: side 0 is "pa", side 1 is "pb". Each side's YgNet answers netOpen
// with connection 1; its netSend and netClose requests go to the relay thread, which plays the
// room: a "msg" frame addressed to the other player reaches it as {"t":"msg","from","d"}, and a
// netClose closes that side's connection and tells the other player it left.
class FakeRoom
{
public:
  static constexpr int CONN = 1;
  static constexpr std::array<const char*, 2> IDS{"pa", "pb"};

  FakeRoom() : m_nets{MakeNet(0), MakeNet(1)}
  {
    m_thread = std::thread([this] { Relay(); });
  }
  ~FakeRoom()
  {
    {
      std::lock_guard lock(m_mutex);
      m_stop = true;
    }
    m_wake.notify_all();
    m_thread.join();
  }
  FakeRoom(const FakeRoom&) = delete;
  FakeRoom& operator=(const FakeRoom&) = delete;

  YgNet& Net(int side) { return *m_nets[side]; }

  // Side's room connection, open.
  std::shared_ptr<YgConn> Open(int side)
  {
    std::shared_ptr<YgConn> conn = YgConn::Open(Net(side), "T", "ROOM", 1000ms);
    if (conn)
      Net(side).OnPush(NetPush(CONN, "open"));
    return conn;
  }

  std::vector<Sent> Sends()
  {
    std::lock_guard lock(m_mutex);
    return m_sent;
  }
  // The netSend frames from one side, as text.
  std::vector<std::string> FramesFrom(int side)
  {
    std::vector<std::string> out;
    for (const Sent& s : Sends())
    {
      if (s.side == side)
        out.push_back(s.data);
    }
    return out;
  }

private:
  std::unique_ptr<YgNet> MakeNet(int side)
  {
    return std::make_unique<YgNet>(
        [](picojson::object request, std::chrono::milliseconds,
           const std::function<bool()>&) -> std::optional<picojson::object> {
          if (StrOf(request, "type") != "netOpen")
            return std::nullopt;
          picojson::object result;
          result["conn"] = picojson::value(static_cast<double>(CONN));
          picojson::object answer;
          answer["ok"] = picojson::value(true);
          answer["result"] = picojson::value(result);
          return answer;
        },
        [this, side](picojson::object request) {
          {
            std::lock_guard lock(m_mutex);
            if (StrOf(request, "type") == "netSend")
              m_sent.push_back({Clock::now(), side, StrOf(request, "data")});
            m_queue.emplace_back(side, std::move(request));
          }
          m_wake.notify_all();
          return true;
        });
  }

  // Never on the sender's thread: a link sends while it holds its own lock.
  void Relay()
  {
    std::unique_lock lock(m_mutex);
    while (true)
    {
      m_wake.wait(lock, [this] { return m_stop || !m_queue.empty(); });
      if (m_stop)
        return;
      auto [side, request] = std::move(m_queue.front());
      m_queue.pop_front();
      lock.unlock();
      const int other = 1 - side;
      const std::string type = StrOf(request, "type");
      if (type == "netSend")
      {
        const std::optional<picojson::object> frame = ParseObject(StrOf(request, "data"));
        if (frame && StrOf(*frame, "t") == "msg" && StrOf(*frame, "to") == IDS[other])
          PushMessage(Net(other), CONN, RelayedFrame(IDS[side], StrOf(*frame, "d")));
      }
      else if (type == "netClose")
      {
        PushClose(Net(side), CONN, static_cast<int>(NumOf(request, "code")),
                  StrOf(request, "reason"));
        PushMessage(Net(other), CONN, LeaveFrame(IDS[side]));
      }
      lock.lock();
    }
  }

  std::array<std::unique_ptr<YgNet>, 2> m_nets;
  std::mutex m_mutex;
  std::condition_variable m_wake;
  std::deque<std::pair<int, picojson::object>> m_queue;
  std::vector<Sent> m_sent;
  bool m_stop = false;
  std::thread m_thread;
};

YgRoomLink::Options FastOptions()
{
  YgRoomLink::Options options;
  options.messages_per_second = 1e6;
  options.message_burst = 1e6;
  options.bytes_per_second = 1e10;
  options.byte_burst = 1e10;
  return options;
}

std::string RandomBytes(size_t size, unsigned seed)
{
  std::mt19937 rng(seed);
  std::string out(size, '\0');
  for (char& c : out)
    c = static_cast<char>(rng() & 0xff);
  return out;
}

// Checks timed sends against a token bucket: false at the first one it couldn't have afforded,
// beyond `slack_messages` and `slack_bytes` (the times are taken as the broker gets each frame,
// a little after the link spent for it).
bool FitsBucket(const std::vector<Sent>& sends, double message_rate, double message_burst,
                double byte_rate, double byte_burst, double slack_messages, double slack_bytes,
                std::string* why)
{
  double messages = message_burst;
  double bytes = byte_burst;
  std::optional<Clock::time_point> at;
  for (size_t i = 0; i < sends.size(); ++i)
  {
    const Sent& s = sends[i];
    if (at && s.at > *at)
    {
      const double dt = std::chrono::duration<double>(s.at - *at).count();
      messages = std::min(message_burst, messages + dt * message_rate);
      bytes = std::min(byte_burst, bytes + dt * byte_rate);
    }
    if (!at || s.at > *at)
      at = s.at;
    messages -= 1.0;
    bytes -= static_cast<double>(s.data.size());
    if (messages < -slack_messages || bytes < -slack_bytes)
    {
      *why = "send " + std::to_string(i) + " of " + std::to_string(sends.size()) +
             " overdraws: messages " + std::to_string(messages) + ", bytes " +
             std::to_string(bytes);
      return false;
    }
  }
  return true;
}
}  // namespace

TEST(OrcaYgRoomLink, Base64)
{
  EXPECT_EQ(Base64Encode(""), "");
  EXPECT_EQ(Base64Encode("f"), "Zg==");
  EXPECT_EQ(Base64Encode("fo"), "Zm8=");
  EXPECT_EQ(Base64Encode("foo"), "Zm9v");
  EXPECT_EQ(Base64Encode("foobar"), "Zm9vYmFy");
  EXPECT_EQ(Base64Decode("Zm9vYmE="), std::optional<std::string>("fooba"));
  for (size_t size = 0; size < 40; ++size)
  {
    const std::string bytes = RandomBytes(size, static_cast<unsigned>(size + 1));
    const std::string text = Base64Encode(bytes);
    EXPECT_EQ(text.size() % 4, 0u);
    EXPECT_EQ(Base64Decode(text), std::optional<std::string>(bytes)) << size;
  }
  // Not canonical padded base64.
  for (const char* bad : {"Zg=", "Zg", "Zh==", "Zm9=", "Z===", "=Zg=", "Zg==Zg==", "Zm 9", "Zm9v\n",
                          "Zg=a", "Zm-v"})
  {
    EXPECT_FALSE(Base64Decode(bad).has_value()) << bad;
  }
}

TEST(OrcaYgRoomLink, MsgFrameShape)
{
  const std::string frame = YgRoomLink::MsgFrame(R"("pb")", "s+/9=.AAAA");
  EXPECT_EQ(frame, R"({"t":"msg","d":"s+/9=.AAAA","to":"pb"})");
  const std::optional<picojson::object> parsed = ParseObject(frame);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(StrOf(*parsed, "d"), "s+/9=.AAAA");
  EXPECT_EQ(StrOf(*parsed, "to"), "pb");
}

TEST(OrcaYgRoomLink, SendBudget)
{
  YgSendBudget budget(10, 10, 1000, 1000);
  const Clock::time_point t0 = Clock::now();
  for (int i = 0; i < 10; ++i)
    EXPECT_TRUE(budget.TrySpend(10, t0)) << i;
  EXPECT_FALSE(budget.TrySpend(10, t0));
  // A tenth of a second: one more message.
  EXPECT_TRUE(budget.TrySpend(10, t0 + 100ms));
  EXPECT_FALSE(budget.TrySpend(10, t0 + 100ms));
  // Time going back refills nothing.
  EXPECT_FALSE(budget.TrySpend(10, t0 + 50ms));
  // Full again; a message over the byte burst never goes, and spending fails whole.
  const Clock::time_point t1 = t0 + 10s;
  EXPECT_FALSE(budget.TrySpend(1001, t1));
  EXPECT_TRUE(budget.TrySpend(1000, t1));
  EXPECT_FALSE(budget.TrySpend(1, t1));
  EXPECT_TRUE(budget.TrySpend(0, t1));
  // Half a second: 500 bytes back.
  EXPECT_FALSE(budget.TrySpend(501, t1 + 500ms));
  EXPECT_TRUE(budget.TrySpend(500, t1 + 500ms));
}

TEST(OrcaYgRoomLink, NoRoomStartsDown)
{
  YgRoomLink link(nullptr, "pa", "pb");
  EXPECT_FALSE(link.Connected());
  EXPECT_FALSE(link.DownReason().empty());
  EXPECT_FALSE(link.SendRoomFrame(R"({"t":"ready"})"));
  link.SendControl("nothing");
  link.SendSession("nothing");
  const auto start = Clock::now();
  EXPECT_FALSE(link.WaitControl(2000ms).has_value());
  EXPECT_LT(Clock::now() - start, 1000ms);
}

TEST(OrcaYgRoomLink, ControlAndSessionRoundTrip)
{
  FakeRoom room;
  std::shared_ptr<YgConn> conn_a = room.Open(0);
  std::shared_ptr<YgConn> conn_b = room.Open(1);
  ASSERT_TRUE(conn_a && conn_b);
  ASSERT_TRUE(conn_a->IsOpen() && conn_b->IsOpen());
  YgRoomLink a(conn_a, "pa", "pb");
  YgRoomLink b(conn_b, "pb", "pa");
  ASSERT_TRUE(a.Connected());
  ASSERT_TRUE(b.Connected());

  // Control, both ways: JSON, and bytes JSON would need escaped.
  const std::string hello = R"({"t":"hello","profile":"P+ 3.2.1","build":"a/b"})";
  a.SendControl(hello);
  EXPECT_EQ(b.WaitControl(2000ms), std::optional<std::string>(hello));
  std::string binary("\0\x01\"\\/\xff\n{}", 10);
  b.SendControl(binary);
  EXPECT_EQ(a.WaitControl(2000ms), std::optional<std::string>(binary));
  a.SendControl("");
  EXPECT_EQ(b.WaitControl(2000ms), std::optional<std::string>(""));

  // Session packets, in order, none lost.
  std::vector<std::string> sent;
  for (int i = 0; i < 60; ++i)
  {
    sent.push_back(RandomBytes(1 + static_cast<size_t>(i % 37), static_cast<unsigned>(100 + i)));
    a.SendSession(sent.back());
  }
  std::vector<std::string> got;
  ASSERT_TRUE(WaitUntil([&] {
    for (std::string& packet : b.TakeSession())
      got.push_back(std::move(packet));
    return got.size() >= sent.size();
  }));
  EXPECT_EQ(got, sent);
  b.SendSession("back");
  std::vector<std::string> back;
  ASSERT_TRUE(WaitUntil([&] {
    back = a.TakeSession();
    return !back.empty();
  }));
  EXPECT_EQ(back, std::vector<std::string>{"back"});

  // Every frame on the wire is the relay's "msg" to the other player, JSON, under the caps.
  for (const Sent& s : room.Sends())
  {
    const std::optional<picojson::object> frame = ParseObject(s.data);
    ASSERT_TRUE(frame) << s.data;
    EXPECT_EQ(StrOf(*frame, "t"), "msg");
    EXPECT_EQ(StrOf(*frame, "to"), FakeRoom::IDS[1 - s.side]);
    const std::string d = StrOf(*frame, "d");
    ASSERT_FALSE(d.empty());
    EXPECT_TRUE(d[0] == 'c' || d[0] == 's') << d;
    EXPECT_LE(s.data.size(), 12u * 1024);
  }
  const YgRoomLink::Stats stats = a.GetStats();
  EXPECT_EQ(stats.session_sent, sent.size());
  EXPECT_EQ(stats.session_dropped, 0u);
  EXPECT_EQ(stats.control_sent, 2u);
  EXPECT_EQ(stats.errors, 0u);
  EXPECT_EQ(b.GetStats().malformed, 0u);
}

TEST(OrcaYgRoomLink, ChunksABigSave)
{
  FakeRoom room;
  YgRoomLink a(room.Open(0), "pa", "pb", FastOptions());
  YgRoomLink b(room.Open(1), "pb", "pa", FastOptions());
  ASSERT_TRUE(a.Connected() && b.Connected());

  const std::string save = RandomBytes(3u << 20, 7);
  a.SendControl(R"({"t":"save"})");
  a.SendControl(save);
  a.SendControl(R"({"t":"after"})");
  EXPECT_EQ(b.WaitControl(5000ms), std::optional<std::string>(R"({"t":"save"})"));
  const std::optional<std::string> got = b.WaitControl(30000ms);
  ASSERT_TRUE(got);
  EXPECT_EQ(got->size(), save.size());
  EXPECT_TRUE(*got == save);
  EXPECT_EQ(b.WaitControl(5000ms), std::optional<std::string>(R"({"t":"after"})"));

  const std::vector<std::string> frames = room.FramesFrom(0);
  // 3 MB at about 9 KB a chunk.
  EXPECT_GT(frames.size(), 300u);
  for (const std::string& frame : frames)
  {
    EXPECT_LE(frame.size(), 12u * 1024);
    EXPECT_LE(frame.size(), YgConn::MAX_MESSAGE);
  }
  // The first chunk says how many there are.
  const std::optional<picojson::object> first = ParseObject(frames[1]);
  ASSERT_TRUE(first);
  const std::string d = StrOf(*first, "d");
  EXPECT_EQ(d.rfind("c0/", 0), 0u) << d.substr(0, 20);
  EXPECT_EQ(b.GetStats().control_received, 3u);
  EXPECT_EQ(b.GetStats().malformed, 0u);
}

TEST(OrcaYgRoomLink, IgnoresFramesNotFromThePeer)
{
  FakeRoom room;
  YgRoomLink a(room.Open(0), "pa", "pb");
  YgRoomLink b(room.Open(1), "pb", "pa");
  YgNet& net_b = room.Net(1);

  // A third player's messages, the room's own frames, and junk.
  PushMessage(net_b, FakeRoom::CONN, RelayedFrame("pc", "c0/1:" + Base64Encode("not yours")));
  PushMessage(net_b, FakeRoom::CONN, RelayedFrame("pc", "s" + Base64Encode("not yours")));
  PushMessage(net_b, FakeRoom::CONN, R"({"t":"msg","d":"c0/1:aGk="})");
  PushMessage(net_b, FakeRoom::CONN, R"({"t":"msg","from":"pa","d":5})");
  PushMessage(net_b, FakeRoom::CONN, R"({"t":"join","player":{"id":"pc","name":"C"}})");
  PushMessage(net_b, FakeRoom::CONN, R"({"t":"ping","ts":1})");
  PushMessage(net_b, FakeRoom::CONN, "not json");
  ASSERT_TRUE(WaitUntil([&] { return b.GetStats().ignored >= 7; }));

  a.SendControl("from the peer");
  a.SendSession("peer packet");
  EXPECT_EQ(b.WaitControl(2000ms), std::optional<std::string>("from the peer"));
  std::vector<std::string> session;
  ASSERT_TRUE(WaitUntil([&] {
    for (std::string& packet : b.TakeSession())
      session.push_back(std::move(packet));
    return !session.empty();
  }));
  EXPECT_EQ(session, std::vector<std::string>{"peer packet"});
  EXPECT_TRUE(b.TakeControl().empty());
  // Garbage from the peer is counted, not delivered.
  PushMessage(net_b, FakeRoom::CONN, RelayedFrame("pa", "c0/1:!!!!"));
  PushMessage(net_b, FakeRoom::CONN, RelayedFrame("pa", "x"));
  ASSERT_TRUE(WaitUntil([&] { return b.GetStats().malformed >= 2; }));
  EXPECT_TRUE(b.TakeControl().empty());
  EXPECT_TRUE(b.Connected());
}

TEST(OrcaYgRoomLink, PeerLeaveTakesTheLinkDown)
{
  FakeRoom room;
  YgRoomLink a(room.Open(0), "pa", "pb");
  YgRoomLink b(room.Open(1), "pb", "pa");
  YgNet& net_b = room.Net(1);

  // Someone else leaving changes nothing.
  PushMessage(net_b, FakeRoom::CONN, LeaveFrame("pc"));
  std::this_thread::sleep_for(50ms);
  EXPECT_TRUE(b.Connected());

  // What came before the leave is still read; then the link is down and waits end at once.
  a.SendControl("last words");
  ASSERT_TRUE(WaitUntil([&] { return b.ControlWaiting(); }));
  PushMessage(net_b, FakeRoom::CONN, LeaveFrame("pa"));
  ASSERT_TRUE(WaitUntil([&] { return !b.Connected(); }));
  EXPECT_NE(b.DownReason().find("left"), std::string::npos) << b.DownReason();
  EXPECT_EQ(b.WaitControl(2000ms), std::optional<std::string>("last words"));
  const auto start = Clock::now();
  EXPECT_FALSE(b.WaitControl(2000ms).has_value());
  EXPECT_LT(Clock::now() - start, 1000ms);
  // Nothing more goes out.
  const size_t frames = room.FramesFrom(1).size();
  b.SendControl("too late");
  b.SendSession("too late");
  EXPECT_FALSE(b.SendRoomFrame(R"({"t":"ready"})"));
  std::this_thread::sleep_for(30ms);
  EXPECT_EQ(room.FramesFrom(1).size(), frames);
}

TEST(OrcaYgRoomLink, ConnectionCloseTakesTheLinkDown)
{
  FakeRoom room;
  YgRoomLink a(room.Open(0), "pa", "pb");
  YgRoomLink b(room.Open(1), "pb", "pa");
  PushClose(room.Net(1), FakeRoom::CONN, 1006, "gone");
  ASSERT_TRUE(WaitUntil([&] { return !b.Connected(); }));
  EXPECT_NE(b.DownReason().find("1006"), std::string::npos) << b.DownReason();
  EXPECT_TRUE(a.Connected());
}

TEST(OrcaYgRoomLink, CloseSendsWhatIsQueuedThenLeaves)
{
  FakeRoom room;
  YgRoomLink a(room.Open(0), "pa", "pb");
  YgRoomLink b(room.Open(1), "pb", "pa");
  a.SendControl(R"({"t":"bye","why":"done"})");
  EXPECT_TRUE(a.SendRoomFrame(R"({"t":"finish","winner":"pa"})"));
  a.Close("done");
  EXPECT_FALSE(a.SendRoomFrame(R"({"t":"ready"})"));
  EXPECT_EQ(b.WaitControl(2000ms), std::optional<std::string>(R"({"t":"bye","why":"done"})"));
  ASSERT_TRUE(WaitUntil([&] { return !b.Connected() && !a.Connected(); }));
  // The room frame went out as it was, after the control message.
  const std::vector<std::string> frames = room.FramesFrom(0);
  ASSERT_EQ(frames.size(), 2u);
  EXPECT_EQ(frames[1], R"({"t":"finish","winner":"pa"})");
}

TEST(OrcaYgRoomLink, BudgetHoldsUnderABurst)
{
  FakeRoom room;
  const YgRoomLink::Options options;
  YgRoomLink a(room.Open(0), "pa", "pb");
  YgRoomLink b(room.Open(1), "pb", "pa");

  // About 180 frames and 300 KB at once: more than one second of either bucket.
  std::vector<std::string> sent;
  for (int i = 0; i < 150; ++i)
  {
    sent.push_back(R"({"t":"n","i":)" + std::to_string(i) + "}");
    a.SendControl(sent.back());
    if (i % 25 == 0)
    {
      sent.push_back(RandomBytes(36 * 1024, static_cast<unsigned>(i + 9)));
      a.SendControl(sent.back());
    }
    a.SendSession("input " + std::to_string(i));
  }
  std::vector<std::string> got;
  const auto deadline = Clock::now() + 15s;
  while (got.size() < sent.size() && Clock::now() < deadline)
  {
    if (std::optional<std::string> message = b.WaitControl(500ms))
      got.push_back(std::move(*message));
  }
  ASSERT_EQ(got.size(), sent.size());
  EXPECT_TRUE(got == sent);

  const std::vector<Sent> all = room.Sends();
  std::vector<Sent> from_a;
  for (const Sent& s : all)
  {
    if (s.side == 0)
      from_a.push_back(s);
  }
  std::string why;
  // Our own bucket, and the room's (rooms/src/index.ts: 120 a second with 5 s of burst, 256 KB a
  // second with 2 s of burst), which closes the connection when overdrawn.
  EXPECT_TRUE(FitsBucket(from_a, options.messages_per_second, options.message_burst,
                         options.bytes_per_second, options.byte_burst, 3,
                         3.0 * static_cast<double>(options.max_frame), &why))
      << why;
  EXPECT_TRUE(FitsBucket(from_a, 120, 600, 256.0 * 1024, 512.0 * 1024, 0, 0, &why)) << why;
  // It did have to wait: the burst is more than the buckets hold.
  ASSERT_GE(from_a.size(), 2u);
  EXPECT_GT(from_a.back().at - from_a.front().at, 500ms);
  for (const Sent& s : from_a)
    EXPECT_LE(s.data.size(), options.max_frame);

  // Session packets that waited past their age were dropped, never sent late. The ones held
  // behind the last control chunks are still queued when b reads its last message; the reader
  // drops them on its next pass.
  EXPECT_TRUE(WaitUntil([&] {
    const YgRoomLink::Stats s = a.GetStats();
    return s.session_sent + s.session_dropped >= 150u;
  }));
  const YgRoomLink::Stats stats = a.GetStats();
  EXPECT_EQ(stats.errors, 0u);
  EXPECT_EQ(stats.session_sent + stats.session_dropped, 150u);
  EXPECT_TRUE(b.Connected());
}

// Ranked results: each seat reports the winner's room id from its own view, once per match.
namespace
{
using GameResult = Orca::Engine::GameResult;

GameResult Win(int port)
{
  GameResult g;
  g.kind = GameResult::Kind::Win;
  g.winner_port = port;
  return g;
}

GameResult Draw()
{
  GameResult g;
  g.kind = GameResult::Kind::Draw;
  return g;
}

GameResult Void(const char* why)
{
  GameResult g;
  g.why = why;
  return g;
}
}  // namespace

TEST(OrcaYgRoomLink, RankedWinIsTheFirstGameWithAWinner)
{
  EXPECT_FALSE(RankedWinFromGames({}, 0).has_value());
  EXPECT_FALSE(RankedWinFromGames({Void("nocontest"), Draw(), Void("ports")}, 0).has_value());
  // Port 1 (seat 0) won: seat 0 won, seat 1 lost.
  EXPECT_EQ(RankedWinFromGames({Win(0)}, 0), std::optional<bool>(true));
  EXPECT_EQ(RankedWinFromGames({Win(0)}, 1), std::optional<bool>(false));
  // Draws and void games before it rate nothing; a later winner doesn't change the first.
  const std::vector<GameResult> games{Void("nocontest"), Draw(), Win(1), Win(0)};
  EXPECT_EQ(RankedWinFromGames(games, 1), std::optional<bool>(true));
  EXPECT_EQ(RankedWinFromGames(games, 0), std::optional<bool>(false));
  // Not a 1v1 on ports 1 and 2.
  GameResult four = Win(0);
  four.players = 4;
  EXPECT_FALSE(RankedWinFromGames({four, Win(5), Win(-1)}, 0).has_value());
}

TEST(OrcaYgRoomLink, FinishFrameShape)
{
  EXPECT_EQ(RankedFinish::FinishFrame("pa"), R"({"t":"finish","winner":"pa"})");
  const std::optional<picojson::object> odd = ParseObject(RankedFinish::FinishFrame("a\"b"));
  ASSERT_TRUE(odd.has_value());
  EXPECT_EQ(StrOf(*odd, "winner"), "a\"b");
}

TEST(OrcaYgRoomLink, RankedFinishOncePerMatchAndBothSeatsAgree)
{
  FakeRoom room;
  auto a = std::make_shared<YgRoomLink>(room.Open(0), "pa", "pb");
  auto b = std::make_shared<YgRoomLink>(room.Open(1), "pb", "pa");
  RankedFinish seat0, seat1;
  // No match yet.
  EXPECT_FALSE(seat0.Report(true));
  seat0.Begin(a, true);
  seat1.Begin(b, true);
  // Port 1 won the game: seat 0 won, seat 1 lost; both name "pa".
  const std::vector<GameResult> games{Draw(), Win(0)};
  EXPECT_TRUE(seat0.Report(*RankedWinFromGames(games, 0)));
  EXPECT_TRUE(seat1.Report(*RankedWinFromGames(games, 1)));
  // Once per match, whatever comes later.
  EXPECT_FALSE(seat0.Report(true));
  EXPECT_FALSE(seat0.Report(false));
  EXPECT_FALSE(seat1.Report(true));
  ASSERT_TRUE(
      WaitUntil([&] { return !room.FramesFrom(0).empty() && !room.FramesFrom(1).empty(); }));
  EXPECT_EQ(room.FramesFrom(0), std::vector<std::string>{R"({"t":"finish","winner":"pa"})"});
  EXPECT_EQ(room.FramesFrom(1), std::vector<std::string>{R"({"t":"finish","winner":"pa"})"});

  // The next match reports again; a match that ended (its room left) doesn't.
  seat0.Begin(a, true);
  seat0.End(a);
  EXPECT_FALSE(seat0.Report(true));
  seat0.Begin(a, true);
  EXPECT_TRUE(seat0.Report(false));
  ASSERT_TRUE(WaitUntil([&] { return room.FramesFrom(0).size() == 2; }));
  EXPECT_EQ(room.FramesFrom(0)[1], R"({"t":"finish","winner":"pb"})");
}

TEST(OrcaYgRoomLink, UnrankedReportsNothing)
{
  FakeRoom room;
  auto a = std::make_shared<YgRoomLink>(room.Open(0), "pa", "pb");
  auto b = std::make_shared<YgRoomLink>(room.Open(1), "pb", "pa");
  RankedFinish seat0;
  seat0.Begin(a, false);
  EXPECT_FALSE(seat0.Report(true));
  EXPECT_FALSE(seat0.Report(false));
  // Something else does go out, so the empty list below isn't just the relay being slow.
  a->SendControl("after");
  EXPECT_EQ(b->WaitControl(2000ms), std::optional<std::string>("after"));
  for (const std::string& frame : room.FramesFrom(0))
    EXPECT_EQ(frame.find("finish"), std::string::npos) << frame;
}

#endif  // ORCA_BO_YOUGAME
