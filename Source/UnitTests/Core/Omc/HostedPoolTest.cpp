// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <yougame.h>
#include <online/yougame_online.h>

#include "Common/FileUtil.h"
#include "Common/StringUtil.h"
#include "Core/Omc/YouGameMatch.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/SafeJson.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Status.h"
#include "omc/brawl_pplus0.h"

namespace
{
namespace Bridge = Orca::Bridge;
namespace Online = Orca::Online;
namespace Status = Orca::Status;
namespace YG = Omc::YouGame;
using namespace std::chrono_literals;

void SetOption(const char* name, const char* value)
{
#ifdef _WIN32
  _putenv_s(name, value);
#else
  if (*value)
    setenv(name, value, 1);
  else
    unsetenv(name);
#endif
}

picojson::value Request(const std::string& line)
{
  picojson::value value;
  EXPECT_TRUE(line.starts_with("yg "));
  EXPECT_TRUE(Orca::Json::ParseJson(line.substr(3), &value, Orca::Json::NumberPolicy::Finite));
  return value;
}

// One fake desktop. Hold hello, tickets and opens for the test thread so that it can
// race overlay commands against them. All replies and pushes go through the real reader.
std::mutex s_mutex;
std::condition_variable s_ready;
std::deque<picojson::value> s_requests;
std::vector<std::string> s_types;
bool s_pool = false, s_signed_in = true;
std::atomic<bool> s_online{false};
std::atomic<int> s_prompts{0}, s_refused{0}, s_opened{0}, s_receipts{0}, s_players{0};
std::atomic<int> s_sent{0}, s_closed{0}, s_heard{0};

void Send(const std::string& line)
{
  Bridge::Route({line});
}

void Answer(const picojson::value& request, const std::string& result)
{
  Send("yg {\"re\":" + request.get("id").serialize() + ",\"ok\":true,\"result\":" + result + "}");
}

void Refuse(const picojson::value& request, const std::string& code)
{
  Send("yg {\"re\":" + request.get("id").serialize() +
       ",\"ok\":false,\"error\":\"Unavailable\",\"code\":\"" + code + "\"}");
}

void PlayerSeat(const picojson::value& request)
{
  EXPECT_EQ(request.get("ask_sign_in"), picojson::value(false));
  EXPECT_EQ(request.get("profile").to_str(), OMC_BPP0_PROFILE);
  const std::string hex = request.get("session").to_str();
  u8 session[32];
  ASSERT_EQ(hex.size(), sizeof(session) * 2);
  for (size_t i = 0; i < sizeof(session); ++i)
  {
    const char* at = hex.data() + 2 * i;
    ASSERT_EQ(std::from_chars(at, at + 2, session[i], 16).ptr, at + 2);
  }
  ++s_players;
  if (!s_signed_in)
    return Refuse(request, "signedOut");

  omc_key player{};
  ASSERT_EQ(omc_key_new(&player), 0);
  omc_seat seat{};
  const u64 expires = std::time(nullptr) + 2 * 3600;
  ASSERT_EQ(omc_seat_sign(&seat, &player, OMC_BPP0_PROFILE, session, 0, expires), 0);
  Answer(request, R"({"player":")" + Common::BytesToHexString(player.id) +
                      R"(","delegation":")" + Common::BytesToHexString(seat.delegation) +
                      R"(","notAfter":)" + std::to_string(seat.not_after) + "}");
}

void App(const std::string& line)
{
  const auto request = Request(line);
  if (request.contains("caps"))
  {
    EXPECT_EQ(line, R"(yg {"caps":["join","match","online"]})");
    s_online = line == R"(yg {"caps":["join","match","online"]})";
    return;
  }
  ASSERT_TRUE(request.contains("id"));
  const auto type = request.get("type").to_str();
  {
    std::lock_guard lock(s_mutex);
    s_types.push_back(type);
  }
  if (!s_pool || !s_online)
  {
    ++s_refused;
    if (type == "hello")
      return Answer(request, "{}");  // The legacy hello has no broker.
    return Refuse(request, "notAvailable");
  }
  // Only the hosted broker requests and main.ts's two native handlers may succeed.
  if (type == "hello" || type == "mpTicket" || type == "netOpen")
  {
    if (type == "netOpen")
      ++s_opened;
    std::lock_guard lock(s_mutex);
    s_requests.push_back(request);
    s_ready.notify_one();
    return;
  }
  if (type == "playerSeat")
    return PlayerSeat(request);
  if (type == "matchReceipt")
  {
    EXPECT_EQ(request.get("receipt").to_str(), "010203");
    EXPECT_EQ(request.get("ended"), picojson::value(true));
    EXPECT_FALSE(request.contains("file"));
    ++s_receipts;
  }
  else if (type == "netSend")
  {
    ++s_sent;
    // Echo the simulated match packet as the other seat, through the real reader.
    if (request.get("data").to_str() == R"({"t":"omc","to":"peer","d":"AQID"})")
      Send(R"(yg {"push":{"type":"net","conn":2,"event":"message","data":"{\"t\":\"omc\",\"from\":\"peer\",\"d\":\"AQID\"}"}})");
  }
  else if (type == "netClose")
    ++s_closed;
  else
  {
    ++s_refused;
    if (type == "signIn")
      ++s_prompts;
    ADD_FAILURE() << "Unknown request: " << type;
    return Send("yg {\"re\":" + request.get("id").serialize() +
                R"(,"ok":false,"error":"Unknown request"})");
  }
  Answer(request, "{}");
}

picojson::value Next(const std::string& type)
{
  std::unique_lock lock(s_mutex);
  if (!s_ready.wait_for(lock, 5s, [] { return !s_requests.empty(); }))
  {
    ADD_FAILURE() << "No app request for " << type;
    return picojson::value(picojson::object{});
  }
  auto request = std::move(s_requests.front());
  s_requests.pop_front();
  EXPECT_EQ(request.get("type").to_str(), type);
  return request;
}

void Launch(const std::string& pool, bool shared)
{
  s_pool = shared;
  SetOption("YOUGAME_STDIO", "1");
  SetOption("ORCA_SESSION", "1");
  SetOption("OMC_POOL", pool.c_str());
  SetOption("YOUGAME_GAME", "test-listing");
  SetOption("ORCA_JOIN", "");
  File::SetUserPath(F_WIISDCARDIMAGE_IDX, "missing-hosted-pool-test-card.raw");
  Bridge::ResetForTests();
  Bridge::SetWriter(App);
  ASSERT_TRUE(Bridge::Ready());
  SetOption("OMC_REPLAY", "offline.omr");
  EXPECT_FALSE(YG::ArmedByBuild());
  SetOption("OMC_REPLAY", "");
  EXPECT_EQ(YG::ArmedByBuild(), shared);
  EXPECT_EQ(YG::HostedPool(), shared);
  EXPECT_EQ(Online::Enabled(), !shared);
  Status::SetAppCaps("host queue2 pick-casual join leave hostui delay omc-pool");
  EXPECT_EQ(Status::Cap("host"), !shared);
  EXPECT_EQ(Status::Cap("omc-pool"), shared);
  EXPECT_TRUE(Status::Cap("join"));
  EXPECT_TRUE(Status::Cap("leave"));
  EXPECT_TRUE(Status::Cap("hostui"));
  EXPECT_TRUE(Status::Cap("delay"));
  if (shared)
  {
    EXPECT_FALSE(Status::Cap("queue2"));
    EXPECT_FALSE(Status::Cap("pick-casual"));
  }
}

// Swap under Status's output lock before reading the previous stream.
std::FILE* s_output;
std::string s_lines;
bool Saw(const std::string& line)
{
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  do
  {
    auto* next = std::tmpfile();
    if (!next)
      return false;
    Status::SetOutput(next);
    if (s_output)
    {
      std::rewind(s_output);
      char buffer[256];
      while (std::fgets(buffer, sizeof(buffer), s_output))
        s_lines += buffer;
      std::fclose(s_output);
    }
    s_output = next;
    if (s_lines.contains(line + "\n"))
      return true;
    std::this_thread::sleep_for(10ms);
  } while (std::chrono::steady_clock::now() < deadline);
  return false;
}

constexpr char POOL[] = "omc-0:Mix.4_A:B-c";

void OpenMatch(bool hold_queue, std::string* session = nullptr)
{
  Launch(POOL, true);
  s_output = std::tmpfile();
  ASSERT_NE(s_output, nullptr);
  Status::SetOutput(s_output);
  YG::Start();
  ASSERT_TRUE(YG::StartedByApp());
  YG::PrepareSeat();  // Live requests a seat at boot, then one for the ticket.
  const auto hello = Next("hello");
  ASSERT_TRUE(s_online);
  EXPECT_EQ(hello.get("engine").to_str(), "dolphin");
  EXPECT_FALSE(hello.contains("channel"));
  EXPECT_FALSE(Bridge::Request({{"type", picojson::value("hello")}}, 10ms));
  YG::FindMatch();
  ASSERT_TRUE(Saw("orca state searching"));
  Answer(hello, R"({"app":true,"signedIn":true,"netBroker":{"version":1,"direct":{}}})");
  const auto search = Next("mpTicket");
  ASSERT_EQ(search.get("mode").to_str(), "unranked");
  EXPECT_EQ(search.get("ask_sign_in"), picojson::value(false));
  EXPECT_EQ(search.get("lobby").get("compatibility").to_str(), POOL);
  EXPECT_FALSE(search.contains("room"));
  if (session)
    *session = search.get("omc_session").to_str();
  Answer(search, R"({"ticket":"e30.fake"})");
  const auto open = Next("netOpen");
  ASSERT_EQ(open.get("accept"), picojson::value(true));
  Answer(open, R"({"conn":1})");
  Send(R"(yg {"push":{"type":"net","conn":1,"event":"open"}})");
  Send(R"(yg {"push":{"type":"net","conn":1,"event":"message","data":"{\"type\":\"proposal\",\"id\":\"0123456789abcdef0123456789abcdef\"}"}})");
  if (hold_queue)
    Send(R"(yg {"push":{"type":"net","conn":1,"event":"message","data":"{\"type\":\"go\",\"room\":\"match1\",\"slot\":1,\"proposal\":\"0123456789abcdef0123456789abcdef\"}"}})");
  else
    Send(R"(yg {"push":{"type":"net","conn":1,"event":"message","data":"{\"t\":\"matched\",\"room\":\"match1\",\"slot\":0}"}})");
  const auto room = Next("netOpen");
  EXPECT_EQ(room.get("room").to_str(), "match1");
  EXPECT_FALSE(room.contains("accept"));
  EXPECT_GE(s_sent.load(), 1);
  EXPECT_EQ(s_closed.load(), hold_queue ? 0 : 1);
  Answer(room, R"({"conn":2})");
  ASSERT_TRUE(Saw("orca state matched"));
}

void ConnectRelay(YouGameLinkCalls& link, const std::string& session, bool queued)
{
  Send(R"(yg {"push":{"type":"net","conn":2,"event":"open"}})");
  const auto frame = [](const std::string& data) {
    Send(R"(yg {"push":{"type":"net","conn":2,"event":"message","data":)" +
         picojson::value(data).serialize() + "}}");
  };
  frame(R"({"t":"welcome","me":"me","host":"peer","players":[{"id":"me"},{"id":"peer"}],)"
        R"("room":{"omc":{"v":1}}})");
  frame(R"({"t":"msg","from":"peer","d":{"k":"relay","v":"1"}})");
  frame(R"({"t":"msg","from":"peer","d":{"k":"link","v":"no"}})");
  frame(R"({"t":"msg","from":"peer","d":{"k":"code","v":"fake-code"}})");

  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!link.ctx && std::chrono::steady_clock::now() < deadline)
  {
    for (const auto& news : YG::Take())
    {
      ASSERT_NE(news.kind, YG::News::Kind::Failed);
      if (news.kind == YG::News::Kind::Matched)
      {
        EXPECT_EQ(news.queued, queued);
        EXPECT_EQ(news.room, "match1");
        ASSERT_NE(news.me, nullptr);
        ASSERT_EQ(news.me->n_seats, 1);
        EXPECT_EQ(Common::BytesToHexString(news.me->session.id), session);
        EXPECT_EQ(omc_seat_check(&news.me->seats[0], OMC_BPP0_PROFILE, news.me->session.id, 0,
                                 std::time(nullptr)), 0);
        link = news.link;
      }
    }
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_NE(link.ctx, nullptr);
  YG::Connected();
}

void CheckFullMatch()
{
  std::string session;
  ASSERT_NO_FATAL_FAILURE(OpenMatch(true, &session));
  ASSERT_NE(YG::MatchSeat(), nullptr);
  YouGameLinkCalls link;
  ASSERT_NO_FATAL_FAILURE(ConnectRelay(link, session, true));
  YG::SayMatch(true);
  const u8 packet[] = {1, 2, 3};
  link.send(link.ctx, packet, sizeof(packet));
  u8 reply[1200];
  EXPECT_EQ(link.read(link.ctx, reply, 5000000), sizeof(packet));
  link.done(link.ctx);
  YG::SendResult(packet);
  YG::SayMatch(false);
  YG::Leave(YG::MATCH_OVER);
  ASSERT_TRUE(Saw(R"(yg {"match":0})"));
  const auto closed = std::chrono::steady_clock::now() + 5s;
  while (s_closed < 2 && std::chrono::steady_clock::now() < closed)
    std::this_thread::sleep_for(10ms);
  ASSERT_EQ(s_closed.load(), 2);
  EXPECT_EQ(s_receipts.load(), 1);
  EXPECT_EQ(s_refused.load(), 0);
  EXPECT_EQ(s_prompts.load(), 0);
  EXPECT_EQ(s_players.load(), 2);
  std::lock_guard lock(s_mutex);
  const std::set<std::string> expected = {"hello",   "playerSeat", "mpTicket",    "netOpen",
                                          "netSend", "netClose",   "matchReceipt"};
  EXPECT_EQ(std::set<std::string>(s_types.begin(), s_types.end()), expected);
  std::printf("Hosted match requests:");
  for (const auto& type : s_types)
    std::printf(" %s", type.c_str());
  std::printf("\n");
  std::fflush(stdout);
}

void CheckRelay()
{
  ASSERT_NO_FATAL_FAILURE(OpenMatch(false));
  YG::SayMatch(true);
  YG::SayMatch(true);
  YG::SayMatch(false);
  ASSERT_TRUE(Saw(R"(yg {"match":0})"));
  EXPECT_TRUE(s_lines.contains("yg {\"match\":1}\nyg {\"match\":0}\n"));
  EXPECT_EQ(s_lines.find("{\"match\":1}"), s_lines.rfind("{\"match\":1}"));

  // A match that never reached its first checkpoint goes back to the native queue.
  s_lines.clear();
  const u8 receipt[] = {1, 2, 3};
  YG::SendResult(receipt);
  YG::Requeue();
  const auto second = Next("mpTicket");
  ASSERT_TRUE(Saw("orca state searching"));
  ASSERT_FALSE(second.contains("room"));
  EXPECT_EQ(s_opened.load(), 2);
  EXPECT_EQ(s_receipts.load(), 1);
  EXPECT_GE(s_players.load(), 1);
  YG::Leave("cancel");
  ASSERT_TRUE(Saw("orca menu cancel"));
  Answer(second, R"({"ticket":"e30.fake"})");
  Bridge::Route({R"(yg {"push":{"slug":"other","type":"join","room":"wrongroom"}})",
                 R"(yg {"push":{"type":"join","room":"friends"}})"});
  const auto invite = Next("mpTicket");
  EXPECT_EQ(invite.get("room").to_str(), "friends");
  EXPECT_EQ(invite.get("lobby").get("compatibility").to_str(), POOL);
  Online::RequestJoin("embedroom");
  EXPECT_EQ(Next("mpTicket").get("room").to_str(), "embedroom");
  Bridge::Route({R"(yg {"push":{"slug":"other","cmd":"leave"}})"});
  EXPECT_FALSE(YG::TakeOverlayLeave());
  Bridge::Route({R"(yg {"push":{"slug":"test-listing","cmd":"leave"}})"});
  EXPECT_TRUE(YG::TakeOverlayLeave());
  EXPECT_FALSE(YG::TakeOverlayLeave());
  EXPECT_EQ(s_refused.load(), 0);
  EXPECT_EQ(s_prompts.load(), 0);
}

void CheckSignedOut()
{
  Launch("omc-0:pplus", true);
  s_signed_in = false;
  // Instrument the real library. Entering the standalone host here would enable browser login.
  static const yg_host* const relay = yg_online_host();
  ASSERT_NE(relay, nullptr);
  static yg_host spy = *relay;
  spy.open = [](void*, int, void (*)(void*, const char*, size_t), void*) {
    ADD_FAILURE() << "Standalone host opened";
    return 0;
  };
  spy.heard = [](void* ctx, const char* line, size_t len) {
    relay->heard(ctx, line, len);
    ++s_heard;
  };
  YG::Start(&spy);
  YG::PrepareSeat();  // Live also asks for the player at boot, before starting a search.
  const auto hello = Next("hello");
  YG::FindMatch();
  // Even an inconsistent standalone flag must not trigger the browser path.
  Answer(hello, R"({"app":false,"signedIn":false,"netBroker":{"version":1}})");
  const auto ticket = Next("mpTicket");
  EXPECT_EQ(ticket.get("ask_sign_in"), picojson::value(false));
  EXPECT_EQ(s_players.load(), 1);
  EXPECT_EQ(s_heard.load(), 2);
  Refuse(ticket, "signedOut");
  bool failed = false;
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!failed && std::chrono::steady_clock::now() < deadline)
  {
    for (const auto& news : YG::Take())
    {
      EXPECT_FALSE(news.text.contains("browser"));
      failed |= news.kind == YG::News::Kind::Failed;
    }
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_TRUE(failed);
  // A second ticket orders the checks after any writes caused by the refusal.
  YG::FindMatch();
  EXPECT_TRUE(Next("mpTicket").contains("id"));
  EXPECT_EQ(s_heard.load(), 3);
  EXPECT_FALSE(YG::CanSignOut());
  EXPECT_EQ(s_prompts.load(), 0);
  EXPECT_EQ(s_opened.load(), 0);
  EXPECT_EQ(s_refused.load(), 0);
}

void CheckLeaveBeforeHello()
{
  Launch("omc-0:pplus", true);
  SetOption("ORCA_JOIN", "1");
  SetOption("ORCA_ROOM", "launch1");
  YG::Start();
  const auto hello = Next("hello");
  ASSERT_TRUE(hello.contains("id"));
  Online::RequestJoin("abc123");
  Online::RequestLeave();
  ASSERT_TRUE(YG::TakeOverlayLeave());
  YG::Leave("left from the overlay");
  // A fresh search is a barrier. The first ticket must be roomless, even after the game
  // has consumed the leave and hello is finally allowed to complete.
  YG::FindMatch();
  Answer(hello, R"({"app":true,"signedIn":true,"netBroker":{"version":1,"direct":{}}})");
  const auto request = Next("mpTicket");
  EXPECT_FALSE(request.contains("room"));
  EXPECT_EQ(request.get("lobby").get("compatibility").to_str(), "omc-0:pplus");
  EXPECT_EQ(s_refused.load(), 0);
  EXPECT_EQ(s_prompts.load(), 0);
}

void CheckLeaveAfterMatchOver()
{
  Launch(POOL, true);
  YG::Start();
  Online::RequestJoin("match1");
  Answer(Next("hello"), R"({"app":true,"signedIn":true,"netBroker":{"version":1}})");
  const auto ticket = Next("mpTicket");
  ASSERT_EQ(ticket.get("room").to_str(), "match1");
  Answer(ticket, R"({"ticket":"e30.fake","room":"match1"})");
  const auto open = Next("netOpen");
  EXPECT_FALSE(open.contains("accept"));
  Answer(open, R"({"conn":2})");
  YouGameLinkCalls link;
  ASSERT_NO_FATAL_FAILURE(ConnectRelay(link, ticket.get("omc_session").to_str(), false));
  Send(R"(yg {"push":{"type":"net","conn":2,"event":"message","data":"{\"t\":\"leave\",\"players\":[{\"id\":\"me\"}]}"}})");
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!YG::TakePeerLeft())
  {
    ASSERT_LT(std::chrono::steady_clock::now(), deadline);
    std::this_thread::sleep_for(10ms);
  }
  link.done(link.ctx);

  // Let Update consume the same-room invite, then queue both leaves in one finder tick.
  YG::PostForTests([] {
    Online::RequestJoin("match1");
    YG::PostForTests([] {
      YG::Leave(YG::MATCH_OVER);
      Online::RequestLeave();
      EXPECT_TRUE(YG::TakeOverlayLeave());
      YG::Leave("left from the overlay");
      // Post the fresh search behind any deferred JoinRoom from MATCH_OVER.
      YG::PostForTests(YG::FindMatch);
    });
  });
  const auto search = Next("mpTicket");
  EXPECT_FALSE(search.contains("room"));
  EXPECT_EQ(s_opened.load(), 1);
}

void CheckOldHost()
{
  Launch("omc-0:pplus", true);
  static const yg_host old_host{};
  YG::Start(&old_host);
  YG::FindMatch();
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (std::chrono::steady_clock::now() < deadline)
  {
    for (const auto& news : YG::Take())
    {
      if (news.kind == YG::News::Kind::Failed)
      {
        EXPECT_FALSE(s_online);
        EXPECT_EQ(s_refused.load(), 0);
        return;
      }
    }
    std::this_thread::sleep_for(10ms);
  }
  FAIL() << "An incompatible host must fail without opening a second channel";
}

void CheckPoolsAndDelay()
{
  for (const char* pool : {"", "omc-0:", "omc-1:foo", "OMC-0:a", "omc-0:a b", "omc-0:a/b",
                           "omc-0:a\n", "omc-0:é"})
  {
    Launch(pool, false);
    YG::Start();
    EXPECT_FALSE(YG::Started());
    EXPECT_FALSE(s_online);
    const auto denied = Bridge::Request({{"type", picojson::value("netOpen")}}, 100ms);
    ASSERT_TRUE(denied);
    EXPECT_EQ(denied->at("ok"), picojson::value(false));
  }
  // A claimed cap cannot bypass the missing launch pool.
  Launch("", false);
  App(R"(yg {"caps":["join","match","online"]})");
  const auto no_pool = Bridge::Request({{"type", picojson::value("netOpen")}}, 100ms);
  ASSERT_TRUE(no_pool);
  EXPECT_EQ(no_pool->at("ok"), picojson::value(false));
  s_online = false;
  Launch("omc-0:" + std::string(59, 'a'), false);
  Online::RequestJoin("abc123");
  Online::RequestLeave();
  EXPECT_EQ(Online::TakeJoinRequest(), "abc123");  // Legacy drop-in keeps both requests.
  EXPECT_TRUE(Online::TakeLeaveRequest());
  Launch("omc-0:" + std::string(58, 'a'), true);
  Launch("omc-0:x", true);
  // Even a valid pool does not open the native gate before the cap arrives.
  const auto denied = Bridge::Request({{"type", picojson::value("netOpen")}}, 100ms);
  ASSERT_TRUE(denied);
  EXPECT_EQ(denied->at("ok"), picojson::value(false));
  EXPECT_EQ(Online::PoolDelay(4, 2), 4u);
  for (int frames = 1; frames <= 6; ++frames)
  {
    Online::SetChosenDelay(frames);
    EXPECT_EQ(Online::PoolDelay(4, 2), static_cast<u32>(frames));
  }
  Online::SetChosenDelay(std::nullopt);
  EXPECT_EQ(Online::PoolDelay(4, 2), 2u);
  Status::SetAppCaps("join leave");
  Online::SetChosenDelay(5);
  EXPECT_EQ(Online::PoolDelay(4, 2), 4u);
  Status::SetAppCaps("delay");
  EXPECT_EQ(Online::PoolDelay(4, 2), 5u);
}

// The finder lives to process exit. Keep its globals and launch options out of other tests.
void RunIsolated(void (*check)())
{
  check();
  std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
}
}  // namespace

TEST(OmcHostedPoolDeathTest, FullMatchOverRoomRelay)
{
  ASSERT_EXIT(RunIsolated(CheckFullMatch), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RelayedQueueAndOverlay)
{
  ASSERT_EXIT(RunIsolated(CheckRelay), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, SignedOutRefusesQuietly)
{
  ASSERT_EXIT(RunIsolated(CheckSignedOut), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, LeaveCancelsJoinBeforeHello)
{
  ASSERT_EXIT(RunIsolated(CheckLeaveBeforeHello), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, LeaveCancelsDeferredLobbyJoinAfterMatchOver)
{
  ASSERT_EXIT(RunIsolated(CheckLeaveAfterMatchOver), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, OldHostCannotFallBack)
{
  ASSERT_EXIT(RunIsolated(CheckOldHost), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, PoolGrammarOwnershipAndDelayProfiles)
{
  ASSERT_EXIT(RunIsolated(CheckPoolsAndDelay), ::testing::ExitedWithCode(0), "");
}
