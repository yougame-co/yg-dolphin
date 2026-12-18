// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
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

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include <gtest/gtest.h>
#include <yougame.h>
#include <online/yougame_online.h>

#include "TeamFixture.h"
#include "Common/Version.h"
#include "Core/Omc/Match.h"
#include "Core/Omc/MatchState.h"
#include "Core/Orca/Mod.h"
#include "Core/Orca/Session/YouGameRoom.h"
#include "Common/FileUtil.h"
#include "Common/StringUtil.h"
#include "Core/Omc/KitCaps.h"
#include "Core/Omc/MeshMatch.h"
#include "MeshFixture.h"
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
bool s_pool = false, s_signed_in = true, s_mesh = false;
std::atomic<bool> s_online{false};
std::atomic<int> s_prompts{0}, s_refused{0}, s_opened{0}, s_receipts{0}, s_players{0};
std::atomic<int> s_sent{0}, s_closed{0}, s_heard{0};
std::atomic<bool> s_hold_reply{false};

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
    EXPECT_EQ(line, YG::KitCaps::Bridge);
    s_online = line == YG::KitCaps::Bridge;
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
  if (type == "hello" || type == "mpTicket" || type == "netOpen" ||
      (s_mesh && type == "matchReceipt"))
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
    {
      if (s_hold_reply)
      {
        std::lock_guard lock(s_mutex);
        s_requests.push_back(request);
        s_ready.notify_one();
        return;
      }
      Send(R"(yg {"push":{"type":"net","conn":2,"event":"message","data":"{\"t\":\"omc\",\"from\":\"peer\",\"d\":\"AQID\"}"}})");
    }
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

picojson::value Next(const std::string& type, std::chrono::seconds timeout = 5s)
{
  std::unique_lock lock(s_mutex);
  if (!s_ready.wait_for(lock, timeout, [] { return !s_requests.empty(); }))
  {
    ADD_FAILURE() << "No app request for " << type;
    return picojson::value(picojson::object{});
  }
  auto request = std::move(s_requests.front());
  s_requests.pop_front();
  EXPECT_EQ(request.get("type").to_str(), type);
  return request;
}

// Exercise the SDK's local worker and connection state with only an in-process host.
void (*s_reply)(void*, const char*, size_t);
void* s_recipient;

void LocalSend(const std::string& line)
{
  s_reply(s_recipient, line.data(), line.size());
}

void LocalAnswer(const picojson::value& request, const std::string& result)
{
  LocalSend("yg {\"re\":" + request.get("id").serialize() + ",\"ok\":true,\"result\":" + result + "}");
}

void StartLocal()
{
  static yg_host host{};
  host.open = [](void*, int, void (*say)(void*, const char*, size_t), void* to) {
    s_reply = say;
    s_recipient = to;
    return 1;
  };
  host.write = [](void*, const char* line, size_t len) {
    const std::string text(line, len);
    auto request = Request(text);
    if (request.contains("match") && request.get("match") == picojson::value(1.))
      return 0;  // Simulate the desktop closing during a match.
    if (request.contains("matchVoid"))
      request.get<picojson::object>()["type"] = picojson::value("matchVoid");
    if (request.contains("match"))
      request.get<picojson::object>()["type"] = picojson::value("match");
    if (request.contains("caps"))
    {
      EXPECT_EQ(text, std::string(YG::KitCaps::Finder) + "\n");
      request.get<picojson::object>()["type"] = picojson::value("caps");
    }
    std::lock_guard lock(s_mutex);
    s_requests.push_back(std::move(request));
    s_ready.notify_one();
    return 1;
  };
  host.close = [](void*) {};
  SetOption("YOUGAME_STDIO", "");
  SetOption("OMC_POOL", "omc-1:pplus");
  File::SetUserPath(F_WIISDCARDIMAGE_IDX, "missing-local-pool-test-card.raw");
  YG::Start(&host, std::string(64, '0'));
}

void CheckLocalCaps()
{
  StartLocal();
  const auto hello = Next("hello");
  ASSERT_EQ(hello.get("channel"), picojson::value(1.));
  ASSERT_EQ(yg_transport_kind(), YG_TRANSPORT_LOCAL);
  LocalAnswer(hello, R"({"netBroker":{"version":1}})");
  EXPECT_TRUE(Next("caps").contains("caps"));
}

void CheckBrokerRefresh()
{
  StartLocal();
  LocalAnswer(Next("hello"), "{}");
  Next("caps");
  const auto retry = Next("hello", 10s);
  for (const std::string release : {"retry", "refresh"})
  {
    if (release == "refresh")
      LocalSend(R"(yg {"push":{"type":"netReady"}})");
    const auto hello = release == "retry" ? retry : Next("hello");
    LocalAnswer(hello, R"({"netBroker":{"version":1},"player":{"name":")" + release +
                           R"("},"omc1":{"pool":"omc-1:pplus","caps":["omc1:0"],"k":4,"min":3,)"
                           R"("mode":"teams","teams":[0,1,0,1],"maxLocal":2,"localPlayers":1,)"
                           R"("issuerName":"test","keyId":"0102030405060708",)"
                           R"("issuer":")" + std::string(64, '1') + R"(","release":")" + release + R"("}})");
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (YG::PlayerName() != release && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(10ms);
    ASSERT_EQ(YG::PlayerName(), release);
    YG::FindMatch();
    EXPECT_EQ(Next("mpTicket").get("omc1").get("release").to_str(), release);
    YG::Leave("test search ended");
  }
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
constexpr char DOUBLES_POOL[] = "omc-1:pplus-2v2";

void LaunchDoubles()
{
  Launch(DOUBLES_POOL, true);
  SetOption("ORCA_JOIN", "0");
  SetOption("ORCA_ROOM", "abcdef");
  SetOption("OMC_MODE", "2v2");
  SetOption("OMC_ENGINE_RELEASE", std::string(Orca::Mod::EngineVersion()).c_str());
  SetOption("OMC_K", "4");
  SetOption("OMC_MIN", "4");
  SetOption("OMC_MAX_LOCAL", "1");
  SetOption("OMC_SEATS", "1");
}

void CheckLaunchPaths()
{
  using Omc::LivePath;
  using Omc::SelectLivePath;
  LaunchDoubles();
  EXPECT_TRUE(Omc::MeshRequested());
  EXPECT_EQ(SelectLivePath(false), LivePath::HostedMesh);
  SetOption("OMC_WIRE", "OMC1");
  EXPECT_EQ(SelectLivePath(false), LivePath::HostedMesh);
  EXPECT_EQ(SelectLivePath(true), LivePath::Script);
  for (const char* field : {"OMC_TICKET", "OMC_IDENTITY", "OMC_MESH"})
  {
    SetOption(field, "fixture");
    EXPECT_EQ(SelectLivePath(false), LivePath::DirectMesh);
    SetOption(field, "");
  }
  SetOption("OMC_MESH", "fixture");
  SetOption("OMC_TICKET", "fixture");
  SetOption("OMC_IDENTITY", "fixture");
  EXPECT_EQ(SelectLivePath(false), LivePath::DirectMesh);
  for (const char* field : {"OMC_MESH", "OMC_TICKET", "OMC_IDENTITY", "OMC_WIRE"})
    SetOption(field, "");
  Bridge::SetWriter(nullptr);
  EXPECT_EQ(SelectLivePath(false), LivePath::HostedMesh);
  SetOption("OMC_IDENTITY", "fixture");
  EXPECT_EQ(SelectLivePath(false), LivePath::DirectMesh);
}

void StartHostedDoubles()
{
  s_output = std::tmpfile();
  ASSERT_NE(s_output, nullptr);
  Status::SetOutput(s_output);
  // Drive the embedded SDK relay with an in-process desktop. The bridge sends caps before hello.
  static yg_host host{};
  host.relay = [](void*, int, int (*)(void*, const char*, size_t), void*) { return 1; };
  host.heard = [](void*, const char*, size_t) {};
  s_reply = [](void*, const char* line, size_t len) { Send(std::string(line, len)); };
  Bridge::SetWriter([](const std::string& line) {
    if (line == YG::KitCaps::Bridge)
    {
      s_online = true;
      return;
    }
    EXPECT_TRUE(s_online);
    std::lock_guard lock(s_mutex);
    s_requests.push_back(Request(line));
    s_ready.notify_one();
  });
  YG::Start(&host, std::string(64, '0'));
  ASSERT_TRUE(YG::StartedByApp());
  const auto* live = Omc::Match::Active();
  ASSERT_NE(live, nullptr);
  ASSERT_TRUE(live->HasMenu());
  ASSERT_FALSE(live->Finished());
  Omc::Test::PrepareHostedLive();
}

void ExpectHostedFailure(const std::string& room)
{
  const auto until = std::chrono::steady_clock::now() + 5s;
  std::string retry;
  while (retry.empty() && std::chrono::steady_clock::now() < until)
  {
    retry = Omc::Test::PumpHostedLive();
    std::this_thread::sleep_for(5ms);
  }
  EXPECT_EQ(retry, room);
  EXPECT_TRUE(Omc::Match::Active()->Offline());
}

void StopHosted()
{
  const auto start = std::chrono::steady_clock::now();
  Omc::Match::OnEmulationStop();
  EXPECT_LT(std::chrono::steady_clock::now() - start, 250ms);
  EXPECT_TRUE(Omc::Match::Active()->Offline());
  EXPECT_TRUE(YG::Take().empty());
}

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

void CheckMeshBridge()
{
  Launch(POOL, true);
  s_mesh = true;
  SetOption("OMC_WIRE", "OMC1");
  SetOption("OMC_POOL", "");
  ASSERT_TRUE(YG::HostedPool());
  EXPECT_FALSE(Online::Enabled());
  s_output = std::tmpfile();
  ASSERT_NE(s_output, nullptr);
  Status::SetOutput(s_output);
  YG::Start();
  ASSERT_TRUE(YG::StartedByApp());
  Answer(Next("hello"), R"({"app":true,"signedIn":true,"netBroker":{"version":1,"direct":{}}})");
  std::vector<u8> expected;
  for (const char* lineup : {"2+2", "2+1+1"})
  {
    Omc::Test::PlayBridgedMesh(lineup, false, &expected);
    ASSERT_FALSE(expected.empty());
    const auto request = Next("matchReceipt");
    EXPECT_TRUE(request.get("receipt").to_str() == Common::BytesToHexString(expected));
    EXPECT_EQ(request.get("ended"), picojson::value(true));
    Answer(request, "{}");
  }
  Omc::Test::PlayBridgedMesh("2+1+1", true, &expected);
  ASSERT_TRUE(Saw(R"(yg {"match":0})"));
  const std::string pair = R"(yg {"matchVoid":{"reason":"desync","frame":130,"room":"room23","rev":7}}
yg {"match":0}
)";
  EXPECT_TRUE(s_lines.contains(pair));
  EXPECT_EQ(s_lines.find("matchVoid"), s_lines.rfind("matchVoid"));
  std::lock_guard lock(s_mutex);
  EXPECT_EQ(std::ranges::count(s_types, "matchReceipt"), 2);
}

void CheckUnreadPipe(bool mesh)
{
  std::string session;
  ASSERT_NO_FATAL_FAILURE(OpenMatch(true, &session));
  YouGameLinkCalls link;
  ASSERT_NO_FATAL_FAILURE(ConnectRelay(link, session, true));
  YG::SayMatch(true);
  int ends[2];
#ifdef _WIN32
  ASSERT_EQ(_pipe(ends, 4096, _O_BINARY), 0);
  auto* out = _fdopen(ends[1], "wb");
#else
  ASSERT_EQ(pipe(ends), 0);
  auto* out = fdopen(ends[1], "wb");
#endif
  ASSERT_NE(out, nullptr);
  Status::SetOutput(out);
  // The reader remains open and never consumes a byte, just like a hung app.
  Status::Line(std::string(512 * 1024, 'x'));
  ASSERT_FALSE(Status::DrainOutput(std::chrono::steady_clock::now() + 30ms));
  ASSERT_TRUE(Bridge::BeginQuit());
  s_hold_reply = !mesh;
  const auto start = std::chrono::steady_clock::now();
  const auto deadline = start + 150ms;
  const u8 packet[] = {1, 2, 3};
  link.send(link.ctx, packet, sizeof(packet));
  if (mesh)
    YG::SayVoid("yg {\"matchVoid\":{\"reason\":\"drop\"}}\nyg {\"match\":0}\n");
  YG::FlushLeave(deadline);
  YG::SayMatch(false);
  EXPECT_FALSE(Status::DrainOutput(deadline));
  Status::Stopping();
  Status::Finish();
  EXPECT_FALSE(Status::FinishOutput());
  const auto waited = std::chrono::steady_clock::now() - start;
  EXPECT_GE(waited, 100ms);
  EXPECT_LT(waited, 250ms);  // Two successive 150 ms waits would fail.
  link.done(link.ctx);
  // RunIsolated exits without closing the pipe under the blocked writer.
}

void CheckQuitFlush()
{
  std::string session;
  ASSERT_NO_FATAL_FAILURE(OpenMatch(true, &session));
  YouGameLinkCalls link;
  ASSERT_NO_FATAL_FAILURE(ConnectRelay(link, session, true));
  const u8 packet[] = {1, 2, 3};
  s_hold_reply = true;
  ASSERT_TRUE(Bridge::BeginQuit());
  link.send(link.ctx, packet, sizeof(packet));
  const auto start = std::chrono::steady_clock::now();
  YG::FlushLeave(start + 150ms);
  const auto waited = std::chrono::steady_clock::now() - start;
  EXPECT_GE(waited, 100ms);
  EXPECT_LT(waited, 500ms);
  Answer(Next("netSend"), "{}");

  // The timed-out request must not interfere with the next drain. No extra frame or read.
  s_hold_reply = false;
  link.send(link.ctx, packet, sizeof(packet));
  YG::FlushLeave(std::chrono::steady_clock::now() + 150ms);
  u8 reply[1200];
  EXPECT_EQ(link.read(link.ctx, reply, 0), sizeof(packet));
  link.done(link.ctx);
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
  for (const char* pool : {"", "omc-0:", "omc-2:foo", "OMC-0:a", "omc-0:a b", "omc-0:a/b",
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
  App(YG::KitCaps::Bridge);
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
  Launch("omc-1:", false);
  Launch("omc-1:foo", true);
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
template <typename Check>
void RunIsolated(Check check)
{
  check();
  const auto& result = *::testing::UnitTest::GetInstance()->current_test_info()->result();
  for (int i = 0; i < result.total_part_count(); ++i)
    if (result.GetTestPartResult(i).failed())
      std::fprintf(stderr, "failed assertion at line %d\n", result.GetTestPartResult(i).line_number());
  std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
}
}  // namespace

class OmcLocalMeshDeathTest : public OmcMeshTests::OmcSignedMesh
{
protected:
  using Json = picojson::value;

  enum class Run
  {
    Play, Reconnect, LostPair, ChangedRefresh, ChangedRevision,
    Hosted, HostedReconnect, HostedMismatch, HostedCancel, HostedStop, HostedQueuedStop,
    HostedReplace, HostedBadCommit, HostedTimeout,
  };

  void PrivateRoom(const std::string& owners, Run run, const char* option = "",
                   const char* override_value = "")
  {
    using namespace OmcMeshTests;
    const auto version = std::string(Orca::Mod::EngineVersion());
    const int seats = std::ranges::count(owners, '0');
    Private(version, Common::GetScmRevGitStr(), seats, seats);
    const bool hosted = run >= Run::Hosted;
    if (hosted)
    {
      decl.get<picojson::object>()["mode"] = Json("2v2");
      decl.get<picojson::object>()["lobby"].get<picojson::object>()["compatibility"] =
          Json(DOUBLES_POOL);
      pool = MeshPool::Read(decl, DOUBLES_POOL);
      ASSERT_TRUE(pool);
    }
    const auto local = Check(owners, "");
    ASSERT_TRUE(local);
    auto grant = wire_grant;
    const auto encoded = Orca::Net::EncodeInlineKeyframe(Bytes(offer.begin(), offer.end()));
    const auto n = local->Lineup().PeerCount();
    if (hosted)
    {
      LaunchDoubles();
      ASSERT_EQ(Omc::SelectLivePath(false), Omc::LivePath::HostedMesh);
      if (run == Run::HostedMismatch)
      {
        SetOption(option, override_value);
        if (std::string_view(option) == "OMC_ROOM")
          SetOption("ORCA_ROOM", "");
      }
      if (run == Run::HostedReplace)
      {
        SetOption("ORCA_ROOM", "");
        SetOption("OMC_ROOM", "");
        Bridge::SetWriter(nullptr);
        ASSERT_TRUE(Omc::Match::Active()->HasMenu());
        ASSERT_FALSE(YG::Started());
      }
      if (run == Run::HostedCancel || run == Run::HostedBadCommit)
      {
        SetOption("ORCA_ROOM", "");
        SetOption("OMC_ROOM", "abcdef");
      }
      ASSERT_NO_FATAL_FAILURE(StartHostedDoubles());
      LocalAnswer(Next("hello"), R"({"app":true,"signedIn":true,"netBroker":{"version":1},"omc1":)" +
                                     decl.serialize() + "}");
      if (run == Run::HostedMismatch)
      {
        ExpectHostedFailure(std::string_view(option) == "OMC_ROOM" ? override_value : "abcdef");
        std::lock_guard lock(s_mutex);
        EXPECT_TRUE(s_requests.empty());  // No delegation or ticket was requested.
        return;
      }
    }
    else
    {
      StartLocal();
      LocalAnswer(Next("hello"), R"({"room":"abcdef","netBroker":{"version":1},"omc1":)" +
                                     decl.serialize() + "}");
      Next("caps");
    }
    const auto ask = Next("playerSeat");
    const auto key = ask.get("session").to_str();
    u8 session_key[32];
    ASSERT_EQ(key.size(), 64u);
    for (int i = 0; i < 32; ++i)
    {
      const auto at = key.data() + 2 * i;
      ASSERT_EQ(std::from_chars(at, at + 2, session_key[i], 16).ptr, at + 2);
    }
    picojson::array signed_seats;
    for (const auto& row : local->Lineup().LocalSeats())
    {
      omc_seat seat{};
      ASSERT_EQ(omc_seat_sign(&seat, &players[row.port], OMC_BPP0_PROFILE, session_key,
                              row.local_seat, std::time(nullptr) + 3600), 0);
      signed_seats.emplace_back(picojson::object{{"player", Json(Hex(seat.player))},
          {"delegation", Json(Hex(seat.delegation))}, {"notAfter", Json(double(seat.not_after))}});
    }
    LocalAnswer(ask, Json(picojson::object{{"seats", Json(signed_seats)}}).serialize());
    const auto mint = Next("mpTicket");
    for (const auto& [field, value] : pool->launch)
      ASSERT_EQ(mint.get(field), value) << field;
    ASSERT_EQ(mint.get("omc_session").to_str(), key);
    ASSERT_EQ(mint.get("omc_player").to_str(), Hex(players[0].id));
    ASSERT_EQ(mint.get("omc_fingerprint").to_str(), std::string(64, '0'));
    int conn = 1;
    Json welcome = Parse(R"({"t":"welcome","room":{"omc":{"fps":150}},"me":"0","host":"0"})");
    picojson::array roster, ids;
    for (const auto& id : local->Ids())
    {
      roster.emplace_back(picojson::object{{"id", Json(id)}});
      ids.emplace_back(id);
    }
    welcome.get<picojson::object>()["players"] = Json(roster);
    auto connect = [&](const Json& ticket) {
      LocalAnswer(ticket, R"({"ticket":"e30.fake","room":"abcdef"})");
      LocalAnswer(Next("netOpen"), R"({"conn":)" + std::to_string(conn) + "}");
      LocalSend(R"(yg {"push":{"type":"net","conn":)" + std::to_string(conn) + R"(,"event":"open"}})");
      Frame(conn, welcome.serialize());
    };
    if (hosted)
      welcome.get<picojson::object>()["players"] = Json(picojson::array{roster.front()});
    ASSERT_NO_FATAL_FAILURE(connect(mint));
    if (hosted)
    {
      // The owner can sit alone beyond the queue timeout. Wait for Update to
      // process the elapsed time before sending anything else.
      YG::AdvanceRoomTimeForTests(75s);
      YG::FlushLeave(std::chrono::steady_clock::now() + 1s);
      ASSERT_TRUE(Omc::Test::PumpHostedLive().empty());
      ASSERT_TRUE(Omc::Match::Active()->Offline());
      if (run == Run::HostedCancel || run == Run::HostedStop)
      {
        if (run == Run::HostedCancel)
        {
          Online::RequestLeave();
          ASSERT_TRUE(Omc::Test::PumpHostedLive().empty());
        }
        else
          StopHosted();
        const auto leave = Next("netSend");
        EXPECT_EQ(Parse(leave.get("data").to_str()).get("t"), Json("leave"));
        LocalAnswer(leave, "{}");
        Next("netClose");
        EXPECT_TRUE(YG::Take().empty());
        return;
      }
      welcome.get<picojson::object>()["players"] = Json(roster);
      Frame(conn, welcome.serialize());
    }
    Frame(conn, R"({"t":"omc1-offer","revision":7,"claim":"fixture-7","offer":)" +
                    Json(encoded).serialize() + "}");
    auto sent = Next("netSend");
    auto ready = Parse(sent.get("data").to_str());
    ASSERT_EQ(ready.get("t"), Json("ready"));
    EXPECT_EQ(ready.get("revision"), Json(7.));
    EXPECT_EQ(ready.get("claim"), Json("fixture-7"));
    EXPECT_EQ(ready.get("offer"), Json(encoded));
    for (auto field : {"omc_session", "omc_player", "omc_fingerprint"})
      EXPECT_EQ(ready.get("identity").get(field), mint.get(field));
    LocalAnswer(sent, "{}");
    Frame(conn, R"({"t":"ready","revision":6,"readyIds":)" + Json(ids).serialize() + "}");
    Frame(conn, R"({"t":"ready","revision":7,"readyIds":["0"]})");
    Frame(conn, R"({"t":"ready","revision":7,"readyIds":)" + Json(ids).serialize() + "}");
    sent = Next("netSend");
    ASSERT_EQ(Parse(sent.get("data").to_str()), Parse(R"({"t":"begin","revision":7})"));
    LocalAnswer(sent, "{}");
    const bool reconnect =
        run == Run::Reconnect || run == Run::HostedReconnect || run == Run::ChangedRefresh;
    if (reconnect)
    {
      LocalSend(R"(yg {"push":{"type":"net","conn":1,"event":"close","code":1006}})");
      auto refresh = Next("mpTicket");
      for (const auto& [field, value] : mint_payload)
        EXPECT_EQ(refresh.get(field), mint.get(field)) << field;
      if (run == Run::ChangedRefresh)
      {
        LocalAnswer(refresh, R"({"ticket":"e30.fake","room":"abcdef","local_players":2})");
        ASSERT_EQ(TerminalOrMatch().kind, YG::News::Kind::Failed);
        return;
      }
      ++conn;
      ASSERT_NO_FATAL_FAILURE(connect(refresh));
    }
    if (run == Run::ChangedRevision)
    {
      Frame(conn, R"({"t":"start","revision":8,"omc1":)" + grant.serialize() + "}");
      ASSERT_EQ(TerminalOrMatch().kind, YG::News::Kind::Failed);
      return;
    }
    if (run == Run::HostedTimeout)
    {
      YG::AdvanceRoomTimeForTests(45s);
      Frame(conn, R"({"t":"omc1-offer","revision":7,"claim":"fixture-7","offer":)" +
                      Json(encoded).serialize() + "}");
      LocalAnswer(Next("netSend"), "{}");
      YG::AdvanceRoomTimeForTests(20s);
      ExpectHostedFailure("abcdef");
      return;
    }
    if (run == Run::HostedReplace || run == Run::HostedBadCommit)
    {
      YG::AdvanceRoomTimeForTests(45s);
      private_revision = 8;
      ASSERT_TRUE(Check(owners, ""));
      const auto replacement = Orca::Net::EncodeInlineKeyframe(Bytes(offer.begin(), offer.end()));
      Frame(conn, R"({"t":"omc1-offer","revision":8,"claim":"fixture-8","offer":)" +
                      Json(replacement).serialize() + "}");
      sent = Next("netSend");
      ASSERT_EQ(Parse(sent.get("data").to_str()).get("revision"), Json(8.));
      LocalAnswer(sent, "{}");
      YG::AdvanceRoomTimeForTests(20s);
      Frame(conn, R"({"t":"omc1-commit","revision":7,"host":"1","omc1":)" + grant.serialize() + "}");
      auto nested = grant;
      nested.get<picojson::object>()["revision"] = Json(7.);
      Frame(conn, R"({"t":"start","host":"1","omc1":)" + nested.serialize() + "}");
      Frame(conn, R"({"t":"ready","revision":8,"readyIds":)" + Json(ids).serialize() + "}");
      sent = Next("netSend");
      ASSERT_EQ(Parse(sent.get("data").to_str()), Parse(R"({"t":"begin","revision":8})"));
      LocalAnswer(sent, "{}");
      if (run == Run::HostedBadCommit)
      {
        // The superseded grant labelled as current must still fail admission.
        Frame(conn, R"({"t":"omc1-commit","revision":8,"omc1":)" + grant.serialize() + "}");
        ExpectHostedFailure("abcdef");
        ASSERT_TRUE(Saw(R"(yg {"match":0})"));
        EXPECT_TRUE(s_lines.contains(R"("room":"abcdef","rev":8)"));
        return;
      }
      grant = wire_grant;
    }
    const std::string start = reconnect || private_revision == 8 ? "omc1-commit" : "start";
    Frame(conn, R"({"t":")" + start + R"(","revision":)" + std::to_string(private_revision) +
                    R"(,"omc1":)" + grant.serialize() + "}");

    // Peer zero runs the actual SDK finder. Route its room frames to the other
    // machines' real relay adapters and back, including the initial link votes.
    struct Peer
    {
      std::unique_ptr<MeshRoom> room;
      std::shared_ptr<MeshMatch> match;
      std::unique_ptr<Omc::MeshSession> session;
      std::vector<Bytes> receipts;
      std::vector<std::string> signals;
      u32 frame = 120;
      bool started = false;
    };
    std::array<Peer, 4> all;
    std::deque<std::pair<u8, Json>> messages;
    auto now = std::chrono::steady_clock::now();
    for (u8 i = 1; i < n; ++i)
    {
      auto other = Check(owners, "", i);
      ASSERT_TRUE(other);
      all[i].match = std::make_shared<MeshMatch>(other);
      all[i].room = std::make_unique<MeshRoom>(local->Ids(), i, now, [&, i](std::string_view data) {
        messages.emplace_back(i, Parse(std::string(data)));
        return 0;
      });
      welcome.get<picojson::object>()["me"] = Json(std::to_string(i));
      all[i].room->Frame(welcome, now);
      for (u8 j = 0; j < n; ++j)
        if (i != j)
          all[i].room->Answer(j, {});
    }
    auto pump = [&] {
      now = std::chrono::steady_clock::now();
      for (u8 i = 1; i < n; ++i)
        all[i].room->Tick(now);
      std::deque<Json> pending;
      {
        std::lock_guard lock(s_mutex);
        pending.swap(s_requests);
      }
      for (const auto& line : pending)
      {
        ASSERT_EQ(line.get("type").to_str(), "netSend");
        messages.emplace_back(0, Parse(line.get("data").to_str()));
        LocalAnswer(line, "{}");
      }
      while (!messages.empty())
      {
        auto [from, msg] = std::move(messages.front());
        messages.pop_front();
        const auto type = msg.get("t").to_str();
        if (type == "ping")
          continue;
        msg.get<picojson::object>()["from"] = Json(std::to_string(from));
        for (u8 i = 0; i < n; ++i)
        {
          // Room messages are broadcast, including unaddressed relay announcements.
          // Only a datagram's outer "to" selects a single destination.
          if (i == from || (msg.contains("to") && msg.get("to") != Json(std::to_string(i))))
            continue;
          if (i)
            all[i].room->Frame(msg, now);
          else
            Frame(conn, msg.serialize());
        }
      }
    };
    if (run == Run::HostedReplace || run == Run::HostedQueuedStop)
    {
      for (int i = 0; i < 500 && !YG::HasPendingMeshForTests(); ++i)
      {
        ASSERT_NO_FATAL_FAILURE(pump());
        std::this_thread::sleep_for(5ms);
      }
      ASSERT_TRUE(YG::HasPendingMeshForTests());
      ASSERT_TRUE(Omc::Match::Active()->Offline());
      if (run == Run::HostedReplace)
      {
        ASSERT_TRUE(Omc::Test::PumpHostedLive().empty());
        ASSERT_FALSE(Omc::Match::Active()->Offline());
      }
      StopHosted();
      ASSERT_TRUE(Saw(R"(yg {"match":0})"));
      EXPECT_TRUE(s_lines.contains(R"("room":"abcdef","rev":)" + std::to_string(private_revision)));
      EXPECT_EQ(s_lines.find("matchVoid"), s_lines.rfind("matchVoid"));
      return;
    }
    for (int i = 0; i < 500 && !all[0].match; ++i)
    {
      ASSERT_NO_FATAL_FAILURE(pump());
      for (const auto& news : YG::Take())
      {
        ASSERT_NE(news.kind, YG::News::Kind::Failed);
        if (news.mesh)
          all[0].match = news.mesh;
      }
      std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(all[0].match);
    ASSERT_NO_FATAL_FAILURE(pump());
    for (u8 i = 0; i < n; ++i)
    {
      auto& peer = all[i];
      if (i)
        ASSERT_TRUE(peer.room->Start(&peer.match->callbacks));
      const auto& evidence = *peer.match->admission;
      auto live = Omc::LiveResults(evidence.Lineup(), evidence.Room(), evidence.Revision(),
          [&peer](auto bytes) { peer.receipts.emplace_back(bytes.begin(), bytes.end()); },
          [&peer, i](auto lines) {
            peer.signals.emplace_back(lines);
            if (!i)
              YG::SayVoid(lines);
          });
      peer.session = peer.match->Open(std::move(live), version.c_str(), {}, std::time(nullptr),
                                      16683, 7, 1);
      ASSERT_TRUE(peer.session);
      EXPECT_FALSE(peer.match->callbacks.done);
    }
    Omc::MatchState state;
    state.count = 4;
    for (u8 i = 0; i < 4; ++i)
    {
      auto& fighter = state.Fighter(i);
      fighter.found = 1;
      fighter.instance = i;
      fighter.stocks = 4 - i;
    }
    for (u64 tick = 1; tick < 10'000'000; tick += 16683)
    {
      ASSERT_NO_FATAL_FAILURE(pump());
      bool complete = true;
      for (u8 i = 0; i < n; ++i)
      {
        auto& peer = all[i];
        auto& session = *peer.session;
        auto* handle = session.Handle();
        if (peer.started && peer.frame <= 150)
        {
          for (const auto& row : session.Lineup().LocalSeats())
          {
            std::array<u8, OMC_BPP0_PAD_BYTES> pad{};
            pad[0] = static_cast<u8>(peer.frame + row.port);
            ASSERT_EQ(omc_add_input_v4(handle, row.port, pad.data(), pad.size()), 0);
          }
        }
        for (const auto& e : session.Update(tick))
        {
          switch (e.type)
          {
          case OMC_CONNECTED:
            ASSERT_TRUE(session.Propose(Omc::Test::Proposal(session.Lineup(), i)));
            break;
          case OMC_SETUP:
            if (i)
            {
              ASSERT_EQ(omc_accept_v4(handle), 0);
              break;
            }
            else
            {
              const auto barrier = Omc::Test::Loaded(session.Setup());
              ASSERT_EQ(omc_barrier_v4(handle, barrier.data(), barrier.size()), 0);
            }
            [[fallthrough]];
          case OMC_BARRIER:
            ASSERT_EQ(omc_ready_v4(handle, 1234), 0);
            break;
          case OMC_START:
            peer.started = true;
            break;
          case OMC_LOAD:
            peer.frame = e.frame;
            break;
          case OMC_ADVANCE:
            ASSERT_EQ(e.frame, peer.frame++);
            state.base.game_frame = e.frame;
            for (u8 port = 0; port < 4; ++port)
              state.Fighter(port).damage = e.data[port * OMC_BPP0_PAD_BYTES];
            if (e.frame % OMC_BPP0_EVERY == 0)
              ASSERT_EQ(omc_add_hash_v4(handle, e.frame, state.Hash()), 0);
            omc_frame_done_v4(handle, e.frame);
            if (e.frame == 150)
              ASSERT_TRUE(session.Finish(state, 150, false));
            break;
          case OMC_REJECTED:
          case OMC_DESYNC:
          case OMC_VOID_ALL_V4:
            FAIL() << "unexpected terminal " << int(e.type) << " peer " << int(i)
                   << " at " << tick << " admission " << int(e.admission_error);
          }
        }
        complete &= session.Results().Verified() != nullptr;
      }
      if (run == Run::LostPair && all[0].started)
      {
        // Lose only the final remote. The other two links are still live.
        roster.pop_back();
        Frame(conn, R"({"t":"leave","players":)" + Json(roster).serialize() + "}");
        ASSERT_EQ(TerminalOrMatch().kind, YG::News::Kind::Failed);
        ASSERT_TRUE(all[0].match->void_all);
        all[0].session->Leave(tick);
        all[0].session->Leave(tick + 1);
        ASSERT_EQ(all[0].signals.size(), 1u);
        EXPECT_NE(all[0].signals.front().find(R"("room":"abcdef","rev":7)"), std::string::npos);
        EXPECT_TRUE(all[0].receipts.empty());
        // A fresh seat request is a FIFO barrier after both Leave calls and
        // all finder cleanup. Count the actual desktop lines, too.
        YG::PrepareSeat();
        int voids = 0, offs = 0;
        for (;;)
        {
          std::unique_lock lock(s_mutex);
          ASSERT_TRUE(s_ready.wait_for(lock, 5s, [] { return !s_requests.empty(); }));
          const auto line = std::move(s_requests.front());
          s_requests.pop_front();
          if (line.get("type").to_str() == "playerSeat")
            break;
          if (line.contains("matchVoid"))
          {
            ++voids;
            EXPECT_EQ(line.get("matchVoid").get("rev"), Json(7.));
            EXPECT_EQ(line.get("matchVoid").get("room"), Json("abcdef"));
          }
          if (line.contains("match") && line.get("match") == Json(0.))
            ++offs;
        }
        EXPECT_EQ(voids, 1);
        EXPECT_EQ(offs, 1);
        return;
      }
      if (complete)
        break;
      std::this_thread::sleep_for(15ms);
    }
    for (u8 i = 0; i < n; ++i)
    {
      const auto& peer = all[i];
      ASSERT_TRUE(peer.session->Results().Verified());
      ASSERT_EQ(peer.receipts.size(), 1u);
      EXPECT_TRUE(peer.receipts.front() == all[0].receipts.front());
      EXPECT_TRUE(peer.signals.empty());
      omc_receipt_v4 receipt{};
      receipt.struct_size = sizeof receipt;
      ASSERT_EQ(omc_receipt_read_v4(&receipt, peer.receipts.front().data(),
                                    peer.receipts.front().size(), issuer.id), 0);
      EXPECT_EQ(receipt.roster.n_peers, n);
      EXPECT_EQ(receipt.result.final_frame, 150u);
    }
    YG::Leave(YG::MATCH_OVER);
  }

  void QueueGo(int connections)
  {
    ASSERT_TRUE(Check("0123", "udp", 0, true));
    StartLocal();
    LocalAnswer(Next("hello"), R"({"netBroker":{"version":1,"limits":{"maxConnections":)" +
                                   std::to_string(connections) + R"(}},"omc1":)" + decl.serialize() + "}");
    Next("caps");
    YG::FindMatch();
    LocalAnswer(Next("mpTicket"), R"({"ticket":"e30.fake"})");
    const auto request = Next("playerSeat");
    const std::string hex = request.get("session").to_str();
    u8 session[32];
    ASSERT_EQ(hex.size(), sizeof(session) * 2);
    for (size_t i = 0; i < sizeof(session); ++i)
    {
      const char* at = hex.data() + 2 * i;
      ASSERT_EQ(std::from_chars(at, at + 2, session[i], 16).ptr, at + 2);
    }
    omc_seat seat{};
    ASSERT_EQ(omc_seat_sign(&seat, &players[0], OMC_BPP0_PROFILE, session, 0,
                            std::time(nullptr) + 3600), 0);
    LocalAnswer(request, R"({"player":")" + OmcMeshTests::Hex(players[0].id) +
                             R"(","delegation":")" + OmcMeshTests::Hex(seat.delegation) +
                             R"(","notAfter":)" + std::to_string(seat.not_after) + "}");
    LocalAnswer(Next("netOpen"), R"({"conn":1})");
    LocalSend(R"(yg {"push":{"type":"net","conn":1,"event":"open"}})");
    Frame(1, R"({"type":"proposal","id":"0123456789abcdef0123456789abcdef","omc1":{"offer":)" +
                 picojson::value(offer).serialize() + "}}");
    LocalAnswer(Next("netSend"), "{}");
    Frame(1, R"({"type":"go","room":"abcdef","proposal":"0123456789abcdef0123456789abcdef","omc1":)" +
                 wire_grant.serialize() + "}");
  }

  static void Frame(int conn, const std::string& data)
  {
    LocalSend(R"(yg {"push":{"type":"net","conn":)" + std::to_string(conn) +
              R"(,"event":"message","data":)" + picojson::value(data).serialize() + "}}");
  }

  static YG::News TerminalOrMatch()
  {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline)
    {
      for (const auto& news : YG::Take())
        if (news.kind == YG::News::Kind::Failed || news.kind == YG::News::Kind::Matched)
          return news;
      std::this_thread::sleep_for(10ms);
    }
    ADD_FAILURE() << "No match or terminal news";
    return {YG::News::Kind::Status};
  }

  void RoomOpenRefused()
  {
    // The held queue uses the broker's only slot, so ygnet_open fails synchronously.
    ASSERT_NO_FATAL_FAILURE(QueueGo(1));
    ASSERT_EQ(TerminalOrMatch().kind, YG::News::Kind::Failed);
    EXPECT_EQ(Next("matchFailed").get("reason").to_str(), "void_all");
    Next("netClose");
    const auto terminal = Next("matchVoid").get("matchVoid");
    EXPECT_EQ(terminal.get("room").to_str(), "abcdef");
    EXPECT_EQ(terminal.get("rev"), picojson::value(7.));
    EXPECT_EQ(Next("match").get("match"), picojson::value(0.));
    // FIFO barrier: any duplicate void would precede the next ticket.
    YG::FindMatch();
    Next("mpTicket");
  }

  void AppLoss()
  {
    ASSERT_NO_FATAL_FAILURE(QueueGo(2));
    LocalAnswer(Next("netOpen"), R"({"conn":2})");
    LocalSend(R"(yg {"push":{"type":"net","conn":2,"event":"open"}})");
    Frame(2, R"({"t":"welcome","me":"0","players":[{"id":"0"},{"id":"1"},{"id":"2"},{"id":"3"}]})");
    const auto mesh = TerminalOrMatch().mesh;
    ASSERT_TRUE(mesh);
    ASSERT_TRUE(mesh->admission->Udp());
    int signals = 0;
    auto session = mesh->Open(Omc::LiveResults(mesh->admission->Lineup(), "abcdef", 7, {},
                                               [&](auto) { ++signals; }),
                              "r1", {}, std::time(nullptr), 16683, 7, 1);
    ASSERT_TRUE(session);
    YG::SayMatch(true);
    ASSERT_EQ(TerminalOrMatch().kind, YG::News::Kind::Failed);
    EXPECT_TRUE(mesh->void_all);
    session->Leave(1);
    session->Leave(2);
    EXPECT_EQ(signals, 1);
    EXPECT_EQ(mesh->callbacks.done, nullptr);
    EXPECT_EQ(mesh->callbacks.ctx, nullptr);
  }
};

TEST(OmcHostedPoolDeathTest, LaunchPaths)
{
  ASSERT_EXIT(RunIsolated(CheckLaunchPaths), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesSignedStart)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::Hosted); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesReconnectCommit)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedReconnect); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesRejectsDifferentSeatCount)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedMismatch, "OMC_SEATS", "2"); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesRejectsInvalidLaunch)
{
  for (const auto& [field, value] : std::vector<std::pair<const char*, const char*>>{
           {"OMC_MODE", ""}, {"OMC_MODE", "bad"}, {"OMC_MODE", "ffa"},
           {"OMC_ENGINE_RELEASE", "other"}, {"OMC_K", "3"}, {"OMC_MIN", "3"},
           {"OMC_MAX_LOCAL", "2"}, {"OMC_SEATS", "01"}, {"OMC_ROOM", "wrong1"}})
  {
    SCOPED_TRACE(field);
    ASSERT_EXIT(RunIsolated([&] { PrivateRoom("0123", Run::HostedMismatch, field, value); }),
                ::testing::ExitedWithCode(0), "");
  }
}

TEST_F(OmcLocalMeshDeathTest, HostedWaitAloneThenCancelOrStop)
{
  for (auto run : {Run::HostedCancel, Run::HostedStop})
    ASSERT_EXIT(RunIsolated([&] { PrivateRoom("0123", run); }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedStopDropsQueuedCommitOnce)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedQueuedStop); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedLateBridgeAndReplacementReachLive)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedReplace); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedInvalidCurrentCommitVoidsReplacement)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedBadCommit); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDuplicateOfferDoesNotExtendDeadline)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedTimeout); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, FinderTwoPlusTwo)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0101", Run::Play); }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, FinderTwoPlusOnePlusOneRefresh)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0102", Run::Reconnect); }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, ChangedRefreshCannotRejoin)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::ChangedRefresh); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, ChangedRevisionCannotStart)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::ChangedRevision); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, FinderPairLossVoidsOnce)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::LostPair); }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, RoomOpenRefusedAfterGoVoidsOnce)
{
  ASSERT_EXIT(RunIsolated([this] { RoomOpenRefused(); }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, AppLossEndsMatchedUdp)
{
  ASSERT_EXIT(RunIsolated([this] { AppLoss(); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, BrokerRetryAndNetReadyRefreshDeclaration)
{
  ASSERT_EXIT(RunIsolated(CheckBrokerRefresh), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, LocalCapsAfterConnect)
{
  ASSERT_EXIT(RunIsolated(CheckLocalCaps), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, MeshReceiptsAndVoid)
{
  ASSERT_EXIT(RunIsolated(CheckMeshBridge), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, UnreadPipeBoundsMatchOffAndVoid)
{
  for (bool mesh : {false, true})
    ASSERT_EXIT(RunIsolated([mesh] { CheckUnreadPipe(mesh); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, QuitFlushWaitsForRelayButIsBounded)
{
  ASSERT_EXIT(RunIsolated(CheckQuitFlush), ::testing::ExitedWithCode(0), "");
}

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
