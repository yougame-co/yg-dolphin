// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <fmt/format.h>
#include <gtest/gtest.h>
#include <imgui.h>
#include <yougame.h>
#include <online/yougame_online.h>

#include "TeamFixture.h"
#include "Common/Config/Config.h"
#include "Common/Logging/LogManager.h"
#include "Common/Version.h"
#include "Core/Core.h"
#include "Core/HW/GCPad.h"
#include "Core/System.h"
#include "Core/Omc/Archive.h"
#include "Core/Omc/Match.h"
#include "Core/Omc/ModeMenu.h"
#include "Core/Omc/MatchSet.h"
#include "Core/Omc/QueueRules.h"
#include "Core/Omc/MatchState.h"
#include "Core/Omc/RoomCodes.h"
#include "Core/Omc/RoomSwitch.h"
#include "Core/Orca/Mod.h"
#include "Core/Orca/Session/YouGameRoom.h"
#include "Common/FileUtil.h"
#include "Common/StringUtil.h"
#include "Core/Omc/JoinPanel.h"
#include "Core/Omc/KitCaps.h"
#include "Core/Omc/MeshMatch.h"
#include "MeshFixture.h"
#include "Core/Omc/YouGameMatch.h"
#include "Core/Orca/BootAudit.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/SafeJson.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/Kit.h"
#include "Core/Orca/UX/TextEntry.h"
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
// playerSeat goes unanswered (a slow app): the 1v1 queue opens without the seat's proof.
bool s_hold_seat = false;
bool s_expired_seat = false;
// playerSeat is answered this late (an app that takes its time, within the queue's wait).
std::chrono::milliseconds s_seat_delay{0};
std::vector<std::string> s_sent_data;  // under s_mutex: every netSend's data, in order
std::atomic<bool> s_online{false};
std::atomic<int> s_requested_seats{0};
std::atomic<int> s_prompts{0}, s_refused{0}, s_opened{0}, s_receipts{0}, s_players{0};
std::atomic<int> s_sent{0}, s_closed{0}, s_heard{0};
std::atomic<int> s_last_leave_conn{0};
std::atomic<bool> s_hold_reply{false};
std::atomic<bool> s_delay_terminal{false}, s_terminal_written{false};
// The app's hello advertises netBroker.direct, and its gate takes directAttach/Open (for the test
// to answer: Next) and directClose (the link each closed, in s_direct_closes).
std::atomic<bool> s_direct{false};
std::vector<double> s_direct_closes;  // under s_mutex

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
  if (request.get("localPlayers").is<double>())
    s_requested_seats = static_cast<int>(request.get("localPlayers").get<double>());
  ++s_players;
  if (!s_signed_in)
    return Refuse(request, "signedOut");
  if (s_hold_seat)
    return;

  omc_key player{};
  ASSERT_EQ(omc_key_new(&player), 0);
  omc_seat seat{};
  const u64 expires = std::time(nullptr) + (s_expired_seat ? -60 : 2 * 3600);
  ASSERT_EQ(omc_seat_sign(&seat, &player, OMC_BPP0_PROFILE, session, 0, expires), 0);
  std::string answer = R"({"player":")" + Common::BytesToHexString(player.id) +
                       R"(","delegation":")" + Common::BytesToHexString(seat.delegation) +
                       R"(","notAfter":)" + std::to_string(seat.not_after) + "}";
  if (s_seat_delay.count() == 0)
    return Answer(request, answer);
  std::thread([request, answer = std::move(answer)] {
    std::this_thread::sleep_for(s_seat_delay);
    Answer(request, answer);
  }).detach();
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
  // Only the hosted broker requests, main.ts's two native handlers and, where the hello
  // advertised them, the direct calls may succeed.
  if (type == "hello" || type == "mpTicket" || type == "mpCode" || type == "netOpen" ||
      (s_mesh && type == "matchReceipt") ||
      (s_direct && (type == "directAttach" || type == "directOpen")))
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
    if (request.get("data").to_str() == R"({"t":"leave"})")
      s_last_leave_conn = static_cast<int>(request.get("conn").get<double>());
    {
      std::lock_guard lock(s_mutex);
      s_sent_data.push_back(request.get("data").to_str());
    }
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
  else if (s_direct && type == "directClose")
  {
    std::lock_guard lock(s_mutex);
    s_direct_closes.push_back(request.get("link").get<double>());
  }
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

// The app's answer to the hello: signed in, with its broker (and a direct link if s_direct).
std::string HelloAnswer()
{
  return std::string(R"({"app":true,"signedIn":true,"netBroker":{"version":1)") +
         (s_direct ? R"(,"direct":{}}})" : "}}");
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
  // A hosted pool's tickets ask for its casual queue only (Orca/UX/PagePick.h).
  EXPECT_EQ(YG::PoolSearches(false), shared);
  EXPECT_FALSE(YG::PoolSearches(true));
  EXPECT_EQ(Online::Enabled(), !shared);
  Status::SetAppCaps("host queue2 pick-casual join leave hostui delay omc-pool");
  EXPECT_EQ(Status::Cap("host"), !shared);
  EXPECT_EQ(Status::Cap("omc-pool"), shared);
  EXPECT_EQ(Status::OfferedCaps().ends_with(" room-switch"), shared);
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
// What Status wrote since the last swap: all it was asked to write before this call.
std::string TakeStatus()
{
  auto* next = std::tmpfile();
  if (!next)
    return {};
  Status::SetOutput(next);
  std::string taken;
  if (s_output)
  {
    std::rewind(s_output);
    char buffer[256];
    while (std::fgets(buffer, sizeof(buffer), s_output))
      taken += buffer;
    std::fclose(s_output);
  }
  s_output = next;
  return taken;
}

bool Saw(const std::string& line)
{
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  do
  {
    s_lines += TakeStatus();
    if (s_lines.contains(line + "\n"))
      return true;
    std::this_thread::sleep_for(10ms);
  } while (std::chrono::steady_clock::now() < deadline);
  return false;
}

// An app quit (Run::HostedQuitOwed): the bridge writer keeps every request from then on, in order,
// and a prompt app answers each from its own thread, as an app reading its pipe would. A deaf one
// never answers.
enum class Farewell
{
  Off,
  Prompt,
  Deaf,
};
std::atomic<Farewell> s_farewell{Farewell::Off};
struct FarewellLine
{
  picojson::value request;
  std::chrono::steady_clock::time_point written;
  std::optional<std::chrono::steady_clock::time_point> answered;
  // For the room's leave: what Status had written before it (the app's pipe carries both in one
  // order: Status::WriteProtocol).
  std::string status;
};
std::vector<FarewellLine> s_farewell_lines;  // under s_mutex
std::vector<std::thread> s_answerers;        // under s_mutex

constexpr char LEAVE[] = R"({"t":"leave"})";

void KeepFarewell(Farewell farewell, picojson::value request)
{
  FarewellLine line{request, std::chrono::steady_clock::now()};
  if (request.get("type") == picojson::value("netSend") &&
      request.get("data") == picojson::value(LEAVE))
  {
    line.status = TakeStatus();
  }
  std::lock_guard lock(s_mutex);
  s_farewell_lines.push_back(std::move(line));
  if (farewell != Farewell::Prompt)
    return;
  // Its connections' sends and closes come late; anything else (the room's last mpRoom) at once,
  // so only a wait for those answers can hold the quit until they come.
  const auto type = request.get("type");
  const bool net = type == picojson::value("netSend") || type == picojson::value("netClose");
  s_answerers.emplace_back([request = std::move(request), i = s_farewell_lines.size() - 1, net] {
    std::this_thread::sleep_for(net ? 40ms : 0ms);
    LocalAnswer(request, "{}");
    std::lock_guard answered(s_mutex);
    s_farewell_lines[i].answered = std::chrono::steady_clock::now();
  });
}

// Stops keeping them; all answered by now.
std::vector<FarewellLine> TakeFarewell()
{
  s_farewell = Farewell::Off;
  std::vector<std::thread> answerers;
  {
    std::lock_guard lock(s_mutex);
    answerers.swap(s_answerers);
  }
  for (auto& answerer : answerers)
    answerer.join();
  std::lock_guard lock(s_mutex);
  return std::exchange(s_farewell_lines, {});
}

constexpr char POOL[] = "omc-0:Mix.4_A:B-c";
// A Find ticket as the site signs one (the signature faked): base64url of the claims
// {"p":"u-alice","g":"project-plus","m":"unranked","q":"casual","k":2,"exp":2000000000,
//  "l":{"version":1,"minPlayers":2,"maxLocalPlayers":1,"compatibility":"omc-0:Mix.4_A:B-c"}}.
constexpr char FIND_TICKET[] =
    "eyJwIjoidS1hbGljZSIsImciOiJwcm9qZWN0LXBsdXMiLCJtIjoidW5yYW5rZWQiLCJxIjoiY2FzdWFsIiwiayI6Miwi"
    "ZXhwIjoyMDAwMDAwMDAwLCJsIjp7InZlcnNpb24iOjEsIm1pblBsYXllcnMiOjIsIm1heExvY2FsUGxheWVycyI6MSwi"
    "Y29tcGF0aWJpbGl0eSI6Im9tYy0wOk1peC40X0E6Qi1jIn19.fake";
constexpr char DOUBLES_POOL[] = "omc-1:pplus-2v2";

void LaunchDoubles()
{
  Launch(DOUBLES_POOL, true);
  SetOption("YOUGAME_GAME", "pplus");
  SetOption("ORCA_JOIN", "0");
  SetOption("ORCA_ROOM", "abcdef");
  SetOption("OMC_ROOM", "");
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
    auto request = Request(line);
    if (const auto farewell = s_farewell.load(); farewell != Farewell::Off)
      return KeepFarewell(farewell, std::move(request));
    if (s_delay_terminal && request.get("type") == picojson::value("mpRoom") &&
        request.get("host").is<picojson::null>())
    {
      std::this_thread::sleep_for(45ms);
      s_terminal_written = true;
      LocalAnswer(request, "{}");
    }
    std::lock_guard lock(s_mutex);
    s_requests.push_back(std::move(request));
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
  // The app quits within AppQuit's 500 ms however long the test's app takes to answer.
  EXPECT_LT(std::chrono::steady_clock::now() - start, 750ms);
  EXPECT_TRUE(Omc::Match::Active()->Offline());
  EXPECT_TRUE(YG::Take().empty());
}

constexpr char PROPOSAL_ID[] = "0123456789abcdef0123456789abcdef";

// What OpenMatch's queue says after its proposal (hold_queue: in its go).
struct Queue
{
  std::string go_proposal = PROPOSAL_ID;  // the proposal the go names
  std::string signed_ticket;              // the go's signedTicket, or none
  bool cancel = false;                    // the proposal falls through first
};

// A queue frame on `conn`.
void QueueFrame(int conn, const picojson::object& frame)
{
  Send(R"(yg {"push":{"type":"net","conn":)" + std::to_string(conn) +
       R"(,"event":"message","data":)" + picojson::value(picojson::value(frame).serialize()).serialize() +
       "}}");
}

// Its go: the room, slot 1, the proposal and any signedTicket.
picojson::object Go(const Queue& queue)
{
  picojson::object go{{"type", picojson::value("go")},
                      {"room", picojson::value("match1")},
                      {"slot", picojson::value(1.0)},
                      {"proposal", picojson::value(queue.go_proposal)}};
  if (!queue.signed_ticket.empty())
    go["signedTicket"] = picojson::value(queue.signed_ticket);
  return go;
}

// The first frame this copy sent of `type` ("type" or "t"), within 5 s. Null: none.
std::optional<picojson::value> Sent(std::string_view type)
{
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  for (size_t seen = 0; std::chrono::steady_clock::now() < deadline;)
  {
    {
      std::lock_guard lock(s_mutex);
      for (; seen < s_sent_data.size(); ++seen)
      {
        picojson::value v;
        if (picojson::parse(v, s_sent_data[seen]).empty() && v.is<picojson::object>() &&
            (v.get("type").to_str() == type || v.get("t").to_str() == type))
          return v;
      }
    }
    std::this_thread::sleep_for(10ms);
  }
  return std::nullopt;
}

// A search pressed while the start's files are still checked: the panel says so, and the search goes
// out by itself once they are.
void SearchDuringTheFileCheck()
{
  Launch(POOL, true);
  s_output = std::tmpfile();
  ASSERT_NE(s_output, nullptr);
  Status::SetOutput(s_output);
  const std::string dir = File::CreateTempDir();
  ASSERT_TRUE(File::WriteStringToFile(dir + "/loader.dol", "loader"));
  std::atomic<bool> release = false;
  Orca::Profile profile;
  profile.game_id = "PPLUS321";
  profile.boot_audit = Orca::BootAudit::Audit::Start(
      {{dir + "/loader.dol", "checked", "refused"}}, dir + "/cache",
      [&release](const std::string&, const std::atomic<bool>& stop) {
        while (!release && !stop)
          std::this_thread::sleep_for(5ms);
        return "checked";
      });
  Orca::SetActiveProfile(profile);
  YG::Start();
  // As a player does it: the pick in the game's menu, taken by Live between matches.
  auto* const live = Omc::Match::Active();
  ASSERT_TRUE(live && live->HasMenu());
  constexpr auto CHECKING = "Checking your game files...";
  live->FindFromMenu();
  Omc::Test::PumpHostedLive();
  EXPECT_EQ(Omc::JoinPanel::MessageForTests(), CHECKING);
  // Nothing takes the line away while the check runs, and nothing goes out.
  std::this_thread::sleep_for(50ms);
  Omc::Test::PumpHostedLive();
  EXPECT_EQ(Omc::JoinPanel::MessageForTests(), CHECKING);
  release = true;
  Answer(Next("hello"), HelloAnswer());
  // The search goes out by itself, and the panel moves on.
  EXPECT_EQ(Next("mpTicket").get("mode").to_str(), "unranked");
  const auto until = std::chrono::steady_clock::now() + 5s;
  while (Omc::JoinPanel::MessageForTests() == CHECKING && std::chrono::steady_clock::now() < until)
  {
    Omc::Test::PumpHostedLive();
    std::this_thread::sleep_for(5ms);
  }
  EXPECT_EQ(Omc::JoinPanel::MessageForTests(), "Looking for an opponent...");
  EXPECT_FALSE(YG::CheckingFiles());
  File::DeleteDirRecursively(dir);
}

// The whole UNRANKED ticket as the app gets it, against the text Orca 0.9.93 sends. Only the request
// number and the session key differ from search to search. Brawl Online, older Orcas and older apps
// all depend on it. Uses nothing newer than 0.9.93, so it also runs there.
void UnrankedTicketBytes()
{
  Launch(POOL, true);
  s_output = std::tmpfile();
  ASSERT_NE(s_output, nullptr);
  Status::SetOutput(s_output);
  YG::Start();
  Answer(Next("hello"), HelloAnswer());
  YG::FindMatch();
  auto ticket = Next("mpTicket").get<picojson::object>();
  const auto session = ticket["omc_session"].to_str();
  EXPECT_EQ(session.size(), 64u);
  EXPECT_EQ(session.find_first_not_of("0123456789abcdef"), session.npos);
  ticket["omc_session"] = picojson::value("KEY");
  ticket["id"] = picojson::value(0.);
  EXPECT_EQ(picojson::value(ticket).serialize(),
            R"({"ask_sign_in":false,"id":0,"lobby":{"compatibility":"omc-0:Mix.4_A:B-c","maxLocalPlayers":1,)"
            R"("minPlayers":2,"version":1},"mode":"unranked","omc_session":"KEY","players":2,)"
            R"("ranked":false,"type":"mpTicket"})");
}

// A card that lists no modes, or only UNRANKED: nothing else opens, though this build plays more.
// The player is told, and no ticket is asked for. A friend's 1v1 room plays in UNRANKED's own pool,
// so a card that lists that pool opens it too.
void ModeNotReady(const std::string& pools)
{
  const auto opens = [](const Omc::OnlineModeInfo& row) {
    return row.mode == Omc::OnlineMode::Unranked;
  };
  Launch(POOL, true);
  s_output = std::tmpfile();
  ASSERT_NE(s_output, nullptr);
  Status::SetOutput(s_output);
  YG::Start();
  std::string hello = HelloAnswer();
  hello.insert(hello.size() - 1, pools);
  Answer(Next("hello"), hello);
  for (const auto& row : Omc::ONLINE_MODES)
  {
    if (opens(row))
      continue;
    EXPECT_FALSE(YG::ModeReady(row.mode)) << row.name;
    YG::Take();
    YG::FindMatch({row.mode, "ABCD#123"});
    std::string said;
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (said.empty() && std::chrono::steady_clock::now() < until)
    {
      for (const auto& news : YG::Take())
        if (news.kind == YG::News::Kind::Failed)
          said = news.text;
      std::this_thread::sleep_for(5ms);
    }
    EXPECT_EQ(said, "Not ready yet") << row.name;
  }
  EXPECT_FALSE(YG::PoolSearches(true));
  // The next UNRANKED search is the next request the app sees, and none of the others were.
  EXPECT_TRUE(YG::ModeReady(Omc::OnlineMode::Unranked));
  YG::FindMatch();
  const auto ticket = Next("mpTicket");
  EXPECT_EQ(ticket.get("mode").to_str(), "unranked");
  EXPECT_EQ(ticket.get("lobby").get("compatibility").to_str(), POOL);
  // The hello has long been read by now.
  for (const auto& row : Omc::ONLINE_MODES)
    EXPECT_EQ(YG::ModeReady(row.mode), opens(row)) << row.name;
}

void WarmSearchFailure()
{
  Launch(POOL, true);
  s_output = std::tmpfile();
  ASSERT_NE(s_output, nullptr);
  Status::SetOutput(s_output);
  const std::string dir = File::CreateTempDir();
  const std::string loader = dir + "/loader.dol";
  ASSERT_TRUE(File::WriteStringToFile(loader, "loader"));
  const std::vector<Orca::BootAudit::FileToVerify> files{
      {loader, Orca::HashFile(loader), "refused"}};
  using Orca::BootAudit::Audit;
  ASSERT_TRUE(Audit::Start(files, dir + "/cache")->Wait());
  std::atomic<bool> release = false;
  Orca::Profile profile;
  profile.game_id = "PPLUS321";
  const auto audit = Audit::Start(files, dir + "/cache", [&](const std::string&,
                                                            const std::atomic<bool>& stop) {
    while (!release && !stop)
      std::this_thread::sleep_for(5ms);
    return "different";
  });
  ASSERT_TRUE(audit->CacheHit());
  profile.boot_audit = audit;
  Orca::SetActiveProfile(profile);
  Orca::BootAudit::WatchSession(audit);
  YG::Start();
  auto* const live = Omc::Match::Active();
  ASSERT_TRUE(live && live->HasMenu());
  live->FindFromMenu();
  Omc::Test::PumpHostedLive();
  EXPECT_FALSE(YG::CheckingFiles());
  EXPECT_NE(Omc::JoinPanel::MessageForTests(), "Checking your game files...");
  Answer(Next("hello"), HelloAnswer());
  const auto ticket = Next("mpTicket");
  EXPECT_FALSE(audit->Finished());
  release = true;
  ASSERT_FALSE(audit->Wait());
  const int leaves = YG::LeaveCallsForTests();
  for (int i = 0; i < 200 && YG::LeaveCallsForTests() == leaves; ++i)
  {
    Core::HostDispatchJobs(Core::System::GetInstance());
    std::this_thread::sleep_for(5ms);
  }
  EXPECT_GT(YG::LeaveCallsForTests(), leaves);
  EXPECT_EQ(Status::ExitCode(), 1);
  Answer(ticket, R"({"ticket":"late"})");
  YG::FindMatch();
  YG::Requeue();
  YG::RetryRoom("abc123");
  YG::WaitInRoom("abc123");
  Online::RequestJoin("def456");
  for (int i = 0; i < 200 && YG::Searching(); ++i)
    std::this_thread::sleep_for(5ms);
  EXPECT_FALSE(YG::Searching());
  {
    std::unique_lock lock(s_mutex);
    EXPECT_FALSE(s_ready.wait_for(lock, 100ms, [] { return !s_requests.empty(); }));
  }
  File::DeleteDirRecursively(dir);
}

void OpenMatch(bool hold_queue, std::string* session = nullptr, const Queue& queue = {})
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
  Answer(hello, HelloAnswer());
  const auto search = Next("mpTicket");
  ASSERT_EQ(search.get("mode").to_str(), "unranked");
  EXPECT_EQ(search.get("ask_sign_in"), picojson::value(false));
  EXPECT_EQ(search.get("lobby").get("compatibility").to_str(), POOL);
  EXPECT_FALSE(search.contains("room"));
  if (session)
    *session = search.get("omc_session").to_str();
  Answer(search, std::string(R"({"ticket":")") + FIND_TICKET + "\"}");
  const auto open = Next("netOpen");
  ASSERT_EQ(open.get("accept"), picojson::value(true));
  Answer(open, R"({"conn":1})");
  Send(R"(yg {"push":{"type":"net","conn":1,"event":"open"}})");
  Send(R"(yg {"push":{"type":"net","conn":1,"event":"message","data":"{\"type\":\"proposal\",\"id\":\"0123456789abcdef0123456789abcdef\"}"}})");
  if (queue.cancel)
    QueueFrame(1, {{"type", picojson::value("cancelled")}, {"reason", picojson::value("test")}});
  if (hold_queue)
    QueueFrame(1, Go(queue));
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

// A frame from the match room on the app's connection `conn`.
void RoomFrame(const std::string& data, int conn = 2)
{
  Send(R"(yg {"push":{"type":"net","conn":)" + std::to_string(conn) +
       R"(,"event":"message","data":)" + picojson::value(data).serialize() + "}}");
}

// The room opens and welcomes this copy with its one peer, whose copy can take the room relay.
void WelcomePeer(int conn = 2)
{
  Send(R"(yg {"push":{"type":"net","conn":)" + std::to_string(conn) + R"(,"event":"open"}})");
  RoomFrame(R"({"t":"welcome","me":"me","host":"peer","players":[{"id":"me"},{"id":"peer"}],)"
            R"("room":{"omc":{"v":1}}})",
            conn);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"relay","v":"1"}})", conn);
}

constexpr char CARD[] = "a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0";

// ---- the other modes, from the pick to the match ----

// An app that knows every mode, and who signs a four-player match.
std::string ModesHello(bool ffa = true)
{
  const std::array<u8, 32> key{1, 2, 3};
  std::array<u8, 32> hash;
  omc_sha256(key.data(), key.size(), hash.data());
  const std::string extra = ffa ? R"({"id":"ffa","pool":"omc-1:pplus-ffa","players":4},)" : "";
  return R"({"app":true,"signedIn":true,"netBroker":{"version":1},"omcCup":1,)"
         R"("omcMenuModes":["unranked","bo3","cup","direct","room-1v1","room-2v2","room-2v2-local","ffa","random-2v2"],)"
         R"("omcCupCode":"kfqb-txwz","omcPools":[)" + extra +
         R"({"id":"cup","pool":"omc-0:pplus-cup","players":2},)"
         R"({"id":"unranked","pool":"omc-0:pplus","players":2},)"
         R"({"id":"bo3","pool":"omc-0:pplus-bo3","players":2},)"
         R"({"id":"2v2","pool":"omc-1:pplus-2v2","players":4}],)"
         R"("omcIssuer":{"issuerName":"rooms.test","keyId":")" +
         Common::BytesToHexString(std::span(hash).first(8)) + R"(","issuer":")" +
         Common::BytesToHexString(key) + "\"}}";
}

void StartModes(std::shared_future<std::string> card = {}, bool ffa = false, bool link = false)
{
  YG::AllModesForTests(true);
  if (card.valid())
    YG::SetCardReadForTests(std::move(card));
  else
    YG::SetCardFingerprintForTests(CARD);
  Launch(POOL, true);
  s_output = std::tmpfile();
  ASSERT_NE(s_output, nullptr);
  Status::SetOutput(s_output);
  YG::Start();
  // Not before the app has said which pools it has.
  EXPECT_FALSE(YG::ModeReady(Omc::OnlineMode::Direct));
  auto hello = ModesHello(ffa);
  if (link)
    hello.insert(1, R"("omc_link":1,)");
  Answer(Next("hello"), hello);
  const auto until = std::chrono::steady_clock::now() + 5s;
  while (!YG::ModeReady(Omc::OnlineMode::Teams) && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(5ms);
  ASSERT_TRUE(YG::ModeReady(Omc::OnlineMode::Teams));
  ASSERT_TRUE(YG::ModeReady(Omc::OnlineMode::Ranked));
  ASSERT_TRUE(YG::ModeReady(Omc::OnlineMode::Direct));
  // A mode the app has no pool for stays off.
  ASSERT_EQ(YG::ModeReady(Omc::OnlineMode::RoomFreeForAll), ffa);
}

// A card that lists every mode: this build opens those it plays, and no other.
void TheListOpensItsModes()
{
  Launch(POOL, true);
  YG::Start();
  EXPECT_FALSE(YG::ModeReady(Omc::OnlineMode::Ranked));
  Answer(Next("hello"), ModesHello());
  const auto until = std::chrono::steady_clock::now() + 5s;
  while (!YG::ModeReady(Omc::OnlineMode::Teams) && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(5ms);
  for (const auto& row : Omc::ONLINE_MODES)
  {
    EXPECT_EQ(YG::ModeReady(row.mode), row.mode == Omc::OnlineMode::Unranked ||
                                           row.mode == Omc::OnlineMode::Ranked ||
                                           row.mode == Omc::OnlineMode::Teams || Omc::ModeOn(row.mode))
        << row.name;
  }
}

// A mode that waits for its proof: closed, whatever the card lists, until its own switch opens it,
// and that one opens no other.
void ItsSwitchOpensOnly(Omc::OnlineMode mode)
{
  ASSERT_NO_FATAL_FAILURE(TheListOpensItsModes());
  EXPECT_EQ(YG::ModeReady(mode), Omc::ModeOn(mode));
  YG::SwitchOnForTests(mode);
  for (const auto& row : Omc::ONLINE_MODES)
    EXPECT_EQ(YG::ModeReady(row.mode), row.mode == mode || Omc::ModeOn(row.mode)) << row.name;
}

std::optional<YG::News> NewsOf(YG::News::Kind kind)
{
  const auto until = std::chrono::steady_clock::now() + 5s;
  while (std::chrono::steady_clock::now() < until)
  {
    for (auto& news : YG::Take())
      if (news.kind == kind)
        return std::move(news);
    std::this_thread::sleep_for(5ms);
  }
  return std::nullopt;
}

std::string Failure()
{
  const auto news = NewsOf(YG::News::Kind::Failed);
  return news ? news->text : "";
}

int CountSent(std::string_view text)
{
  std::lock_guard lock(s_mutex);
  return static_cast<int>(std::ranges::count(s_sent_data, text));
}

bool WaitSent(std::string_view text, int times)
{
  const auto until = std::chrono::steady_clock::now() + 5s;
  while (CountSent(text) < times && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(5ms);
  return CountSent(text) == times;
}

// The new modes' tickets name the player, the session and the card, and no engine release.
void ExpectModeTicket(const picojson::value& ticket, const char* mode, const char* pool)
{
  EXPECT_EQ(ticket.get("mode").to_str(), mode);
  EXPECT_EQ(ticket.get("lobby").get("compatibility").to_str(), pool);
  for (const char* key : {"omc_player", "omc_session", "omc_fingerprint"})
    EXPECT_EQ(ticket.get(key).to_str().size(), 64u) << key;
  EXPECT_FALSE(ticket.contains("omc_engine_release"));
  EXPECT_EQ(ticket.get("ranked"), picojson::value(false));
}

void DirectRetry(bool cancel, bool wrong_close = false)
{
  ASSERT_NO_FATAL_FAILURE(StartModes());
  YG::FindMatch({Omc::OnlineMode::Direct, "PLAY#314"});
  const auto first = Next("mpTicket");
  Answer(first, R"({"ticket":"e30.fake","room":"longroom1234","mode":"unranked","direct_code":true})");
  Answer(Next("netOpen"), R"({"conn":2})");
  Send(R"(yg {"push":{"type":"net","conn":2,"event":"open"}})");
  RoomFrame(R"({"t":"welcome","me":"me","host":"me","players":[{"id":"me"}]})");
  YG::Take();
  RoomFrame(R"({"t":"search-error","code":"direct_retry","error":"Please search again."})");
  if (wrong_close)
  {
    Send(R"(yg {"push":{"type":"net","conn":2,"event":"close","code":4004,"reason":"expired"}})");
    EXPECT_FALSE(Failure().empty());
    return;
  }
  const auto closed = std::chrono::steady_clock::now();
  Send(R"(yg {"push":{"type":"net","conn":2,"event":"close","code":4409,"reason":"direct_retry"}})");
  if (cancel)
  {
    YG::Leave("cancel while waiting");
    std::unique_lock lock(s_mutex);
    EXPECT_FALSE(s_ready.wait_for(lock, 2s, [] { return !s_requests.empty(); }));
    return;
  }
  const auto next = Next("mpTicket", 5s);
  EXPECT_GE(std::chrono::steady_clock::now() - closed, 1500ms);
  EXPECT_EQ(next.get("direct"), first.get("direct"));
  EXPECT_FALSE(next.contains("room"));
  EXPECT_NE(next.get("omc_session").to_str(), first.get("omc_session").to_str());
  EXPECT_TRUE(YG::Take().empty());
  Refuse(next, "code_required");
  EXPECT_EQ(Failure(), "Open your connect code first.");
}

void DirectMeetsItsFriend()
{
  ASSERT_NO_FATAL_FAILURE(StartModes());
  YG::FindMatch({Omc::OnlineMode::Direct, "PLAY#314"});
  const auto first = Next("mpTicket");
  ExpectModeTicket(first, "unranked", POOL);
  EXPECT_EQ(first.get("direct").to_str(), "PLAY#314");
  EXPECT_FALSE(first.contains("room"));
  // The friend isn't there yet: no error, the same question again.
  Answer(first, R"({"code":"waiting","mode":"unranked","direct_code":true})");
  auto again = Next("mpTicket", 10s).get<picojson::object>();
  again["id"] = first.get("id");
  EXPECT_EQ(picojson::value(again).serialize(), first.serialize());
  EXPECT_EQ(s_opened.load(), 0);
  for (const auto& news : YG::Take())
    EXPECT_NE(news.kind, YG::News::Kind::Failed) << news.text;
}

// A room of this player's own: the short code to show, the long one to come back with.
void OwnRoomIsAFriendsRoom()
{
  ASSERT_NO_FATAL_FAILURE(StartModes());
  YG::FindMatch({Omc::OnlineMode::Room, {}});
  const auto ticket = Next("mpTicket");
  ExpectModeTicket(ticket, "unranked", POOL);
  EXPECT_EQ(ticket.get("create_room"), picojson::value(true));
  EXPECT_FALSE(ticket.contains("room"));
  // Every answer may say "direct": false, the old field for a link between the two computers.
  Answer(ticket, R"({"ticket":"e30.fake","create_room":true,"room":"longroom1234",)"
                 R"("room_code":"KF7B","direct":false})");
  const auto open = Next("netOpen");
  EXPECT_FALSE(open.contains("accept"));  // a room, never the queue
  EXPECT_EQ(YG::RoomCode(), "KF7B");
  Answer(open, R"({"conn":2})");
  WelcomePeer(2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"link","v":"no"}})", 2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"code","v":"fake-code"}})", 2);
  const auto matched = NewsOf(YG::News::Kind::Matched);
  ASSERT_TRUE(matched);
  EXPECT_EQ(matched->mode, Omc::OnlineMode::Room);
  EXPECT_EQ(matched->room, "longroom1234");
  EXPECT_FALSE(matched->queued);
  EXPECT_EQ(matched->set, "");
  YG::Connected();
  // The room's connection drops: back in by the long code, and no second room.
  Send(R"(yg {"push":{"type":"net","conn":2,"event":"close","code":1006}})");
  const auto back = Next("mpTicket");
  EXPECT_EQ(back.get("room").to_str(), "longroom1234");
  EXPECT_FALSE(back.contains("create_room"));
  Answer(back, R"({"ticket":"e30.fake","room":"otherroom123","room_code":"longroom1234"})");
  EXPECT_EQ(Failure(), "The room couldn't be opened. Update the YouGame app and try again.");
  EXPECT_EQ(s_opened.load(), 1);
  matched->link.done(matched->link.ctx);
  YG::Leave("test over");
  const auto until = std::chrono::steady_clock::now() + 5s;
  while (!YG::RoomCode().empty() && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(5ms);
  EXPECT_EQ(YG::RoomCode(), "");
}

// The player's own code: asked for once, only when a menu wants it, and again for the next player.
void OwnCodeIsAskedOnce()
{
  ASSERT_NO_FATAL_FAILURE(StartModes());
  const auto code = [](std::string_view want) {
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (YG::OwnCode() != want && std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(5ms);
    return YG::OwnCode();
  };
  EXPECT_EQ(YG::OwnCode(), "");
  Answer(Next("mpCode"), R"({"code":"PLAY#314"})");
  EXPECT_EQ(code("PLAY#314"), "PLAY#314");
  EXPECT_EQ(Omc::RoomCodes::OwnStatus(), Omc::RoomCodes::Result::Ready);
  EXPECT_EQ(Omc::RoomCodes::Direct("play#314"), Omc::RoomCodes::Result::Own);
  std::this_thread::sleep_for(100ms);
  std::lock_guard lock(s_mutex);
  EXPECT_TRUE(s_requests.empty());
}

// An older site ignores what it doesn't know and answers for the open queue. No socket opens then.
void ATicketForStrangersIsDropped()
{
  ASSERT_NO_FATAL_FAILURE(StartModes());
  const std::string stranger = std::string(R"({"ticket":")") + FIND_TICKET + "\"}";
  constexpr const char* update = "The room couldn't be opened. Update the YouGame app and try again.";
  for (const auto& [search, said] :
       {std::pair{Omc::OnlineSearch{Omc::OnlineMode::Direct, "PLAY#314"},
                  "Direct matches aren't available here yet."},
        std::pair{Omc::OnlineSearch{Omc::OnlineMode::Room, ""}, update},
        std::pair{Omc::OnlineSearch{Omc::OnlineMode::Room, "KF7B"}, update},
        std::pair{Omc::OnlineSearch{Omc::OnlineMode::PrivateTeams, ""}, update},
        std::pair{Omc::OnlineSearch{Omc::OnlineMode::PrivateTeams, "KFQB"}, update},
        std::pair{Omc::OnlineSearch{Omc::OnlineMode::Cup, "KFQBTX"},
                  "Tournament matches aren't available right now."},
        std::pair{Omc::OnlineSearch{Omc::OnlineMode::Ranked, ""},
                  "Ranked isn't available right now"},
        std::pair{Omc::OnlineSearch{Omc::OnlineMode::Teams, ""}, "Not ready yet"}})
  {
    YG::Take();
    YG::FindMatch(search);
    Answer(Next("mpTicket"), stranger);
    EXPECT_EQ(Failure(), said) << Omc::Info(search.mode).name << " " << search.code;
  }
  for (const auto* reply : {R"({"ticket":"e30.fake","mode":"unranked"})",
                            R"({"ticket":"e30.fake","room":"otherroom123","room_code":"friends"})"})
  {
    YG::RetryRoom("friends");
    const auto invite = Next("mpTicket");
    EXPECT_EQ(invite.get("room").to_str(), "friends");
    Answer(invite, reply);
    EXPECT_EQ(Failure(), update);
  }
  EXPECT_EQ(s_opened.load(), 0);
  // A refused code says why.
  YG::FindMatch({Omc::OnlineMode::Room, "KF7B"});
  Refuse(Next("mpTicket"), "no_room");
  const auto refused = NewsOf(YG::News::Kind::Failed);
  ASSERT_TRUE(refused);
  EXPECT_EQ(refused->text, "Room not found.");
  EXPECT_EQ(refused->refused, "no_room");  // the menu asks for the code again
  YG::FindMatch({Omc::OnlineMode::Direct, "PLAY#314"});
  Refuse(Next("mpTicket"), "own_code");
  EXPECT_EQ(Failure(), "That's your own code. Enter your opponent's.");
  // A mode YouGame hasn't switched on: the player reads why, never the app's own error.
  YG::FindMatch({Omc::OnlineMode::Ranked, {}});
  Refuse(Next("mpTicket"), "search_unavailable");
  EXPECT_EQ(Failure(), "Ranked isn't available right now");
  YG::FindMatch({Omc::OnlineMode::Direct, "PLAY#314"});
  Refuse(Next("mpTicket"), "search_unavailable");
  EXPECT_EQ(Failure(), "Direct matches aren't available here yet.");
}

// Up to the go of a queue mode: its ticket, its socket and its proved accept.
void SearchQueue(Omc::OnlineMode mode, const std::string& ticket_answer, picojson::object proposal,
                 picojson::value* ticket)
{
  ASSERT_NO_FATAL_FAILURE(StartModes());
  YG::FindMatch({mode, mode == Omc::OnlineMode::Cup ? YG::TakeCupCode() : ""});
  *ticket = Next("mpTicket");
  Answer(*ticket, ticket_answer);
  const auto open = Next("netOpen");
  ASSERT_EQ(open.get("accept"), picojson::value(true));
  Answer(open, R"({"conn":1})");
  Send(R"(yg {"push":{"type":"net","conn":1,"event":"open"}})");
  proposal["type"] = picojson::value("proposal");
  proposal["id"] = picojson::value(PROPOSAL_ID);
  QueueFrame(1, proposal);
  const auto accept = Sent("accept");
  ASSERT_TRUE(accept);
  EXPECT_EQ(accept->get("proposal").to_str(), PROPOSAL_ID);
  EXPECT_TRUE(accept->get("identity").is<picojson::object>());
}

constexpr char SET_ID[] = "00112233445566778899aabbccddeeff";

// Let the finder see the simulated time before the next app frame reaches yg_update.
void AdvanceFinder(std::chrono::seconds by)
{
  static std::atomic<bool> advanced;
  advanced = false;
  YG::AdvanceRoomTimeForTests(by);
  YG::PostForTests([] { advanced = true; });
  const auto until = std::chrono::steady_clock::now() + 2s;
  while (!advanced && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(1ms);
  ASSERT_TRUE(advanced);
}

// `pc_ahead`: how far this PC's clock is ahead of the server's, `left`: what the set has left there.
picojson::value RankedGrant(std::chrono::seconds pc_ahead = 0s, std::chrono::seconds left = 90min)
{
  const double expires =
      static_cast<double>(std::time(nullptr) - pc_ahead.count() + left.count()) * 1000;
  return picojson::value(picojson::object{{"id", picojson::value(SET_ID)},
                                          {"bestOf", picojson::value(3.)},
                                          {"winsRequired", picojson::value(2.)},
                                          {"expires", picojson::value(expires)}});
}

void LinkRanked(picojson::object& go, std::optional<YG::News>& matched)
{
  picojson::value ticket;
  ASSERT_NO_FATAL_FAILURE(SearchQueue(Omc::OnlineMode::Ranked,
                                      R"({"ticket":"e30.fake","mode":"bo3","bo3":true})",
                                      {{"mode", picojson::value("bo3")}}, &ticket));
  ExpectModeTicket(ticket, "bo3", "omc-0:pplus-bo3");
  go = Go({});
  go["ticket"] = picojson::value("e30.first");
  go["set"] = RankedGrant();
  QueueFrame(1, go);
  const auto room = Next("netOpen");
  EXPECT_EQ(room.get("room").to_str(), "match1");
  EXPECT_EQ(room.get("ticket"), go["ticket"]);
  Answer(room, R"({"conn":2})");
  WelcomePeer(2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"link","v":"no"}})", 2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"code","v":"fake-code"}})", 2);
  matched = NewsOf(YG::News::Kind::Matched);
  ASSERT_TRUE(matched);
  EXPECT_EQ(matched->mode, Omc::OnlineMode::Ranked);
  EXPECT_EQ(matched->set, go["set"].serialize());
  YG::Connected();
}

enum class StartExit { Late, Never, Quit, Reopening };

void RankedStartExit(StartExit how)
{
  picojson::object go;
  std::optional<YG::News> matched;
  ASSERT_NO_FATAL_FAILURE(LinkRanked(go, matched));
  Omc::MatchSet set;
  ASSERT_TRUE(set.Begin(matched->mode, matched->player, matched->set));
  const std::string abort = std::string(R"({"t":"set-abort","id":")") + SET_ID + R"("})";
  if (how == StartExit::Quit)
  {
    set.SendAbort();
    set.SendAbort();
    ASSERT_TRUE(WaitSent(abort, 1));
    EXPECT_EQ(CountSent(LEAVE), 0);
    matched->link.done(matched->link.ctx);
    return;
  }
  YG::LeaveFailedStart("ffffffffffffffffffffffffffffffff");  // An old set cannot leave this one.
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(0s));
  EXPECT_EQ(CountSent(LEAVE), 0);
  const bool reopening = how == StartExit::Reopening;
  picojson::value room;
  if (reopening)
  {
    Send(R"(yg {"push":{"type":"net","conn":2,"event":"close","code":1006}})");
    room = Next("netOpen");
  }
  set.StartFailed();
  set.SendAbort();  // Closing the app after the failure is not a second decision.
  YG::LeaveFailedStart(SET_ID);
  const int conn = reopening ? 3 : 2;
  if (reopening)
  {
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(0s));
    EXPECT_EQ(CountSent(LEAVE), 0);
    Answer(room, R"({"conn":3})");
    WelcomePeer(conn);
  }
  ASSERT_TRUE(WaitSent(LEAVE, 1));
  EXPECT_EQ(s_last_leave_conn.load(), conn);
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(1s));  // Past the normal game linger.
  EXPECT_TRUE(YG::WaitingForSetNote(0));
  EXPECT_EQ(s_closed.load(), 1);  // Only the queue has closed.
  if (how == StartExit::Late || reopening)
  {
    RoomFrame(std::string(R"({"t":"set-result","id":")") + SET_ID + R"(","status":"void"})", conn);
    RoomFrame(std::string(R"({"t":"set-note","id":")") + SET_ID +
              R"(","rated":false,"reason":"unfinished"})", conn);
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (YG::WaitingForSetNote(0) && std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(1ms);
    EXPECT_FALSE(YG::TakeSetResult().empty());
    EXPECT_EQ(set.ResultNote(YG::TakeSetNote(), false), "This set wasn't rated. It didn't finish.");
  }
  else
  {
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(2s));
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (s_closed.load() < 2 && std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(1ms);
    EXPECT_EQ(s_closed.load(), 2);
    EXPECT_TRUE(YG::TakeSetResult().empty());
    EXPECT_EQ(set.Score(), "Set didn't count");
  }
  EXPECT_FALSE(YG::WaitingForSetNote(0));
  YG::Leave(YG::MATCH_OVER);
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(0s));
  EXPECT_EQ(CountSent(LEAVE), 1);
  EXPECT_EQ(CountSent(abort), 0);
  matched->link.done(matched->link.ctx);
}

void RankedCarriesItsSet()
{
  picojson::object go;
  std::optional<YG::News> matched;
  ASSERT_NO_FATAL_FAILURE(LinkRanked(go, matched));

  // The original search ticket and the broker's search cache are both long expired.
  YG::AdvanceRoomTimeForTests(45min);
  // The report goes out once, and again only when the room came back without a final answer.
  const std::string report =
      std::string(R"({"t":"set-report","id":")") + SET_ID + R"(","games":[0,1,0],"sig":"x"})";
  YG::SendSet(report);
  EXPECT_TRUE(WaitSent(report, 1));
  const auto result = [](const char* id, const char* status) {
    return std::string(R"({"t":"set-result","id":")") + id + R"(","status":")" + status + "\"}";
  };
  const auto taken = [] {
    const auto until = std::chrono::steady_clock::now() + 5s;
    std::string text;
    while ((text = YG::TakeSetResult()).empty() && std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(5ms);
    picojson::value v;
    picojson::parse(v, text);
    return v.is<picojson::object>() ? v.get("status").to_str() : "none";
  };
  RoomFrame(result("ffffffffffffffffffffffffffffffff", "void"), 2);  // another set's
  const std::string note = std::string(R"({"t":"set-note","id":")") + SET_ID +
                           R"(","rated":false,"reason":"account"})";
  RoomFrame(result(SET_ID, "pending"), 2);
  RoomFrame(note, 2);  // No explanation can precede a final result.
  EXPECT_EQ(taken(), "pending");
  // Back closes the local game link. Only the finder still holds the report.
  matched->link.done(matched->link.ctx);
  YG::FindMatch();  // A late Unranked request must not replace this room.
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(0s));
  Send(R"(yg {"push":{"type":"net","conn":2,"event":"close","code":1006}})");
  // The first attempt fails after the usual 20-second grace. The server still holds this set.
  const auto unavailable = Next("netOpen");
  EXPECT_EQ(unavailable.get("ticket"), go["ticket"]);
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(30min));
  Refuse(unavailable, "notAvailable");
  const auto reopened = Next("netOpen");  // no mpTicket renewal
  EXPECT_EQ(reopened.get("ticket"), go["ticket"]);
  EXPECT_EQ(reopened.get("room").to_str(), "match1");
  Answer(reopened, R"({"conn":3})");
  EXPECT_EQ(CountSent(Omc::FRIEND_WATCH_READY), 1);
  WelcomePeer(3);
  EXPECT_TRUE(WaitSent(Omc::FRIEND_WATCH_READY, 2));  // once on every connection
  EXPECT_TRUE(WaitSent(report, 2));
  EXPECT_TRUE(YG::TakeSetNote().id.empty());
  RoomFrame(result(SET_ID, "confirmed"), 3);
  RoomFrame(note, 3);
  RoomFrame(result(SET_ID, "confirmed"), 3);
  RoomFrame(note, 3);
  EXPECT_EQ(taken(), "confirmed");
  YG::SendSet(report);  // a late CPU post cannot use the finished set's room ticket
  RoomFrame(R"({"t":"welcome","me":"me","host":"peer","players":[{"id":"me"},{"id":"peer"}],)"
            R"("room":{"omc":{"v":1}}})", 3);
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(CountSent(report), 2);
  EXPECT_EQ(YG::TakeSetResult(), "");
  const auto explanation = YG::TakeSetNote();
  EXPECT_EQ(explanation.id, SET_ID);
  EXPECT_TRUE(explanation.confirmed);
  EXPECT_NE(explanation.result_us, 0u);
  EXPECT_EQ(explanation.reason, Omc::RankedSetNote::Reason::Account);
  EXPECT_TRUE(YG::TakeSetNote().id.empty());
  RoomFrame(note, 3);  // Already off the page.

  // Start another set immediately, without relying on the old room's close event.
  YG::FindMatch({Omc::OnlineMode::Ranked, {}});
  const auto next = Next("mpTicket");
  Answer(next, R"({"ticket":"e30.search","mode":"bo3","bo3":true})");
  const auto queue = Next("netOpen");
  EXPECT_EQ(queue.get("ticket").to_str(), "e30.search");
  Answer(queue, R"({"conn":4})");
  Send(R"(yg {"push":{"type":"net","conn":4,"event":"open"}})");
  constexpr char second[] = "ffeeddccbbaa99887766554433221100";
  QueueFrame(4, {{"type", picojson::value("proposal")}, {"mode", picojson::value("bo3")},
                 {"id", picojson::value(second)}});
  go["proposal"] = picojson::value(second);
  go["room"] = picojson::value("match2");
  go["ticket"] = picojson::value("e30.second");
  go["set"].get<picojson::object>()["id"] = picojson::value(second);
  QueueFrame(4, go);
  const auto next_room = Next("netOpen");
  EXPECT_EQ(next_room.get("ticket"), go["ticket"]);
  EXPECT_EQ(next_room.get("room"), go["room"]);
  EXPECT_EQ(s_last_leave_conn.load(), 3);
  Answer(next_room, R"({"conn":5})");
  WelcomePeer(5);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"link","v":"no"}})", 5);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"code","v":"fake-code"}})", 5);
  const auto again = NewsOf(YG::News::Kind::Matched);
  ASSERT_TRUE(again);
  EXPECT_EQ(again->set, go["set"].serialize());
  YG::Connected();
  EXPECT_EQ(again->player, 1);  // Go() assigns slot 1.
  RoomFrame(result(second, "void"), 5);
  RoomFrame(note, 5);  // Previous set's id on the new socket.
  RoomFrame(std::string(R"({"t":"set-note","id":")") + second +
                R"(","rated":true,"reason":"left","left":0})", 5);
  EXPECT_EQ(taken(), "void");
  Send(R"(yg {"push":{"type":"net","conn":5,"event":"close","code":1006}})");
  {
    // A final answer retires the room ticket. No reopen or fresh search after REJOIN_WAIT.
    std::unique_lock lock(s_mutex);
    EXPECT_FALSE(s_ready.wait_for(lock, 2s, [] { return !s_requests.empty(); }));
  }
  EXPECT_EQ(CountSent(report), 2);
  Omc::MatchSet set;
  ASSERT_TRUE(set.Begin(again->mode, again->player, again->set));
  set.Disconnect(true);
  const auto after_close = YG::TakeSetNote();
  EXPECT_EQ(after_close.result_us, 0u);
  EXPECT_EQ(set.ResultNote(after_close, false), "You won. Your opponent left.");
  EXPECT_TRUE(YG::TakeSetResult().empty());
  again->link.done(again->link.ctx);
}

std::vector<u8> RoomsTicket();  // Below, with the rooms.

// A PC clock that is wrong neither refuses a set nor swallows its report. A returning cup player
// gets the score so far, and may have only minutes left on the server.
void SetWithAWrongClock(Omc::OnlineMode mode, std::chrono::seconds pc_ahead, bool returning)
{
  const bool cup = mode == Omc::OnlineMode::Cup;
  picojson::value ticket;
  ASSERT_NO_FATAL_FAILURE(SearchQueue(
      mode,
      cup ? R"({"ticket":"e30.fake","mode":"cup","cup":{"match":"m","bestOf":3,"opponent":"B","until":1000}})" :
            R"({"ticket":"e30.fake","mode":"bo3","bo3":true})",
      {{"mode", picojson::value(cup ? "cup" : "bo3")}}, &ticket));
  auto go = Go({.signed_ticket = YG::Base64(RoomsTicket())});
  go["ticket"] = picojson::value("e30.first");
  go["set"] = RankedGrant(pc_ahead, returning ? 15min : 90min);
  if (cup)
  {
    const auto error = picojson::parse(
        go["cup"], returning ? R"({"match":"m","games":[1,0],"names":["A","B"]})" :
                               R"({"match":"m","games":[],"names":["A","B"]})");
    ASSERT_TRUE(error.empty());
  }
  QueueFrame(1, go);
  Answer(Next("netOpen"), R"({"conn":2})");
  WelcomePeer(2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"link","v":"no"}})", 2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"code","v":"fake-code"}})", 2);
  const auto matched = NewsOf(YG::News::Kind::Matched);
  ASSERT_TRUE(matched);
  ASSERT_TRUE(matched->me);
  YG::Connected();

  // What Live does with the match, on its own clock.
  constexpr u64 begun = 123;
  Omc::MatchSet set;
  ASSERT_TRUE(set.Begin(mode, matched->player, matched->set, begun, matched->cup));
  omc_receipt receipt{};
  receipt.kind = OMC_COMPLETE;
  receipt.signed_by = 3;
  receipt.n_ports = receipt.result.n_ports = 2;
  receipt.ports[1].port = receipt.ports[1].machine = receipt.result.ports[1].port = 1;
  receipt.result.ports[0].placement = 1;
  receipt.result.ports[1].placement = 2;
  while (!set.Ended())
  {
    ++receipt.count;
    ASSERT_TRUE(set.Game(receipt, 1));
  }
  EXPECT_EQ(receipt.count, returning ? 1u : 2u);
  // The last game ends late in the set. The report still goes out.
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(80min));
  const auto report = set.Report(matched->me.get(), begun + 80ull * 60 * 1'000'000);
  ASSERT_FALSE(report.empty());
  EXPECT_NE(report.find(returning ? "[1,0,0]" : "[0,0]"), std::string::npos);
  EXPECT_FALSE(YG::SetRoomLost(SET_ID));
  YG::SendSet(report);
  EXPECT_TRUE(WaitSent(report, 1));
  matched->link.done(matched->link.ctx);
}

void RankedRoomRefusal(const char* final_answer)
{
  picojson::value ticket;
  ASSERT_NO_FATAL_FAILURE(SearchQueue(Omc::OnlineMode::Ranked,
                                      R"({"ticket":"e30.fake","mode":"bo3","bo3":true})",
                                      {{"mode", picojson::value("bo3")}}, &ticket));
  auto go = Go({});
  go["ticket"] = picojson::value("e30.room");
  go["set"] = RankedGrant();
  QueueFrame(1, go);
  Answer(Next("netOpen"), R"({"conn":2})");
  WelcomePeer(2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"link","v":"no"}})", 2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"code","v":"fake-code"}})", 2);
  const auto matched = NewsOf(YG::News::Kind::Matched);
  ASSERT_TRUE(matched);
  YG::Connected();
  Omc::MatchSet set;
  ASSERT_TRUE(set.Begin(Omc::OnlineMode::Ranked, 1, matched->set));
  const auto drop = [](int conn, const char* answer) {
    const std::string start = R"(yg {"push":{"type":"net","conn":)" + std::to_string(conn);
    if (answer)
      Send(start + R"(,"event":"error","code":"refused","message":"the rooms server answered )" +
           answer + R"("}})");
    Send(start + R"(,"event":"close","code":1006}})");
    // Let the queued socket events reach the finder before moving its clock.
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(0s));
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(0s));
  };
  drop(2, nullptr);
  int conn = 2;
  for (auto wait : {1s, 2s, 5s, 9s, 9s})
  {
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(wait));
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(0s));
    EXPECT_EQ(s_opened.load(), conn);
    EXPECT_FALSE(YG::SetRoomLost(SET_ID));
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(2s));
    const auto reopen = Next("netOpen");
    EXPECT_EQ(reopen.get("ticket"), go["ticket"]);
    Answer(reopen, "{\"conn\":" + std::to_string(++conn) + "}");
    if (conn == 7)
      break;
    drop(conn, conn == 3 ? "503 [busy]: try later" : conn == 4 ? "404 ???" : nullptr);
  }
  drop(conn, final_answer);
  if (!final_answer)
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(181min));
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(20s));
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(0s));
  EXPECT_EQ(s_opened.load(), conn);
  EXPECT_TRUE(YG::SetRoomLost(SET_ID));
  EXPECT_FALSE(YG::SetRoomLost("ffeeddccbbaa99887766554433221100"));
  EXPECT_FALSE(set.Ended());  // The game can finish. Only Menu polls the room.
  EXPECT_TRUE(YG::TakeSetResult().empty());
  set.PollRoom(1000);
  EXPECT_EQ(set.State(), Omc::MatchSet::Status::NoAnswer);
  EXPECT_EQ(set.Score(), "This set couldn't be confirmed, so it won't count.");
  EXPECT_TRUE(set.Abort().empty());
  matched->link.done(matched->link.ctx);
}

void RankedNeedsProof()
{
  // A structurally valid seat can expire while the player waits in the queue.
  s_expired_seat = true;
  ASSERT_NO_FATAL_FAILURE(StartModes());
  YG::FindMatch({Omc::OnlineMode::Ranked, {}});
  const auto ticket = Next("mpTicket");
  Answer(ticket, R"({"ticket":"e30.fake","mode":"bo3","bo3":true})");
  Answer(Next("netOpen"), R"({"conn":1})");
  Send(R"(yg {"push":{"type":"net","conn":1,"event":"open"}})");
  QueueFrame(1, {{"type", picojson::value("proposal")}, {"mode", picojson::value("bo3")},
                 {"id", picojson::value(PROPOSAL_ID)}});
  EXPECT_EQ(Failure(), "Couldn't verify your player identity. Try again.");
  std::lock_guard lock(s_mutex);
  for (const auto& text : s_sent_data)
    EXPECT_EQ(text.find("\"accept\""), text.npos);
}

void RankedWaitsForCard(bool cancel, bool readable)
{
  std::promise<std::string> card;
  ASSERT_NO_FATAL_FAILURE(StartModes(card.get_future().share()));
  YG::FindMatch({Omc::OnlineMode::Ranked, {}});
  ASSERT_TRUE(NewsOf(YG::News::Kind::Status));
  // The finder still processes commands while the read is pending.
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(10s));
  EXPECT_EQ(s_players.load(), 0);
  if (cancel)
  {
    YG::Leave("cancelled while reading card");
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(1s));
  }
  card.set_value(readable ? CARD : "");
  if (!cancel && readable)
  {
    const auto ticket = Next("mpTicket");
    ExpectModeTicket(ticket, "bo3", "omc-0:pplus-bo3");
    EXPECT_EQ(ticket.get("omc_fingerprint").to_str(), CARD);
    EXPECT_EQ(s_players.load(), 1);
    return;
  }
  if (!cancel)
    EXPECT_EQ(Failure(), "Couldn't check your game files. Try again.");
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(1s));
  EXPECT_EQ(s_players.load(), 0);
  std::lock_guard lock(s_mutex);
  EXPECT_TRUE(s_requests.empty());
}

void RankedNeedsItsSet()
{
  picojson::value ticket;
  ASSERT_NO_FATAL_FAILURE(SearchQueue(Omc::OnlineMode::Ranked,
                                      R"({"ticket":"e30.fake","mode":"bo3","bo3":true})",
                                      {{"mode", picojson::value("bo3")}}, &ticket));
  auto go = Go({});
  go["ticket"] = picojson::value("e30.room");
  QueueFrame(1, go);
  EXPECT_EQ(Failure(), "Ranked isn't available right now");
  EXPECT_EQ(s_opened.load(), 1);  // the queue's, never the room's
}

void RankedNeedsRoomTicket()
{
  picojson::value ticket;
  ASSERT_NO_FATAL_FAILURE(SearchQueue(Omc::OnlineMode::Ranked,
                                      R"({"ticket":"e30.fake","mode":"bo3","bo3":true})",
                                      {{"mode", picojson::value("bo3")}}, &ticket));
  auto go = Go({});
  go["set"] = RankedGrant();
  QueueFrame(1, go);
  EXPECT_EQ(Failure(), "Ranked isn't available right now");
  EXPECT_EQ(s_opened.load(), 1);
}

void UnrankedKeepsSearchTicket()
{
  picojson::value ticket;
  ASSERT_NO_FATAL_FAILURE(SearchQueue(Omc::OnlineMode::Unranked,
                                      R"({"ticket":"e30.search","mode":"unranked"})",
                                      {{"mode", picojson::value("unranked")}}, &ticket));
  auto go = Go({});
  go["ticket"] = picojson::value("e30.room");
  QueueFrame(1, go);
  const auto open = Next("netOpen");
  EXPECT_EQ(open.get("ticket").to_str(), "e30.search");
  Answer(open, R"({"conn":2})");
  WelcomePeer(2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"link","v":"no"}})", 2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"code","v":"fake-code"}})", 2);
  const auto matched = NewsOf(YG::News::Kind::Matched);
  ASSERT_TRUE(matched);
  YG::Connected();
  YG::AdvanceRoomTimeForTests(45min);
  Send(R"(yg {"push":{"type":"net","conn":2,"event":"close","code":1006}})");
  const auto refresh = Next("mpTicket");
  EXPECT_EQ(refresh.get("mode").to_str(), "unranked");
  Answer(refresh, R"({"ticket":"e30.renewed"})");
  const auto back = Next("netOpen");
  EXPECT_EQ(back.get("ticket").to_str(), "e30.renewed");
  EXPECT_EQ(back.get("room").to_str(), "match1");
  matched->link.done(matched->link.ctx);
}

constexpr char OUT_OF_DATE[] =
    "This version is out of date. Get the new one at staging.yougame.co/g/test-listing.";
constexpr char NOT_AVAILABLE[] =
    "Online play isn't available right now. Restart the YouGame app and try again.";

// Nothing is asked and nothing is said for a while: longer than any wait before a new try.
void ExpectSilence(std::chrono::milliseconds wait = 5s)
{
  {
    std::unique_lock lock(s_mutex);
    EXPECT_FALSE(s_ready.wait_for(lock, wait, [] { return !s_requests.empty(); }));
  }
  for (const auto& news : YG::Take())
    ADD_FAILURE() << "Said: " << news.text;
}

// Every search ends at once with the same words, and nothing goes on behind it.
void OutOfDateEndsEverySearch(const char* code)
{
  SetOption("ORCA_SITE", "https://staging.yougame.co");
  ASSERT_NO_FATAL_FAILURE(StartModes({}, true));
  using Mode = Omc::OnlineMode;
  for (const Omc::OnlineSearch& search :
       {Omc::OnlineSearch{Mode::Unranked}, Omc::OnlineSearch{Mode::Ranked},
        Omc::OnlineSearch{Mode::Direct, "PLAY#314"}, Omc::OnlineSearch{Mode::Room},
        Omc::OnlineSearch{Mode::Room, "YKFB"}, Omc::OnlineSearch{Mode::PrivateTeams},
        Omc::OnlineSearch{Mode::RoomFreeForAll}, Omc::OnlineSearch{Mode::Teams},
        Omc::OnlineSearch{Mode::Cup, "KFQB-TXWZ"}})
  {
    SCOPED_TRACE(fmt::format("{} {}", Omc::Info(search.mode).name, search.code));
    YG::Take();
    YG::FindMatch(search);
    Refuse(Next("mpTicket"), code);
    const auto failed = NewsOf(YG::News::Kind::Failed);
    ASSERT_TRUE(failed);
    EXPECT_EQ(failed->text, OUT_OF_DATE);
    EXPECT_EQ(failed->refused, code);
    // The news comes in the middle of the finder's step, and the search is over at its end.
    for (int wait = 0; wait < 200 && YG::Searching(); ++wait)
      std::this_thread::sleep_for(10ms);
    EXPECT_FALSE(YG::Searching());
  }
  ExpectSilence();
  EXPECT_FALSE(YG::Searching());
  EXPECT_EQ(s_opened.load(), 0);
}

void AnAppThatIsNotReadyIsAskedThreeTimes()
{
  ASSERT_NO_FATAL_FAILURE(StartModes());
  for (int search = 0; search < 2; ++search)  // the second one counts from the start
  {
    YG::Take();
    YG::FindMatch();
    for (int ask = 0; ask < 3; ++ask)
    {
      const auto ticket = Next("mpTicket", 10s);
      for (const auto& news : YG::Take())
        EXPECT_NE(news.kind, YG::News::Kind::Failed) << news.text;
      Refuse(ticket, "app_not_ready");
    }
    const auto failed = NewsOf(YG::News::Kind::Failed);
    ASSERT_TRUE(failed);
    EXPECT_EQ(failed->text, NOT_AVAILABLE);
    EXPECT_EQ(failed->refused, YG::APP_NOT_READY);
    EXPECT_FALSE(YG::Searching());
  }
  ExpectSilence();
  EXPECT_EQ(s_opened.load(), 0);
}

// Cancel while the app isn't ready: it is not asked again.
void CancelStopsAskingAnAppThatIsNotReady()
{
  ASSERT_NO_FATAL_FAILURE(StartModes());
  YG::FindMatch();
  Refuse(Next("mpTicket"), "app_not_ready");
  YG::Leave("cancelled");
  YG::Take();
  ExpectSilence();
}

// The site lets an older copy play: it says so once per start and the search goes on.
void ANewerVersionIsSaidOnce()
{
  SetOption("ORCA_SITE", "https://staging.yougame.co");
  ASSERT_NO_FATAL_FAILURE(StartModes());
  for (int search = 0; search < 2; ++search)
  {
    YG::Take();
    YG::FindMatch();
    Answer(Next("mpTicket"),
           R"({"ticket":"e30.fake","mode":"unranked","updateAvailable":"99.0.0"})");
    Next("netOpen");
    EXPECT_TRUE(YG::Searching());
    int said = 0;
    for (const auto& news : YG::Take())
    {
      EXPECT_NE(news.kind, YG::News::Kind::Failed) << news.text;
      if (news.kind != YG::News::Kind::NewVersion)
        continue;
      ++said;
      EXPECT_EQ(news.text, OUT_OF_DATE);
    }
    EXPECT_EQ(said, search == 0 ? 1 : 0);
    YG::Leave("next search");
  }
}

// The app gives this copy no way online. Its ticket is only asked for the reason.
void NoWayOnline(bool newer)
{
  SetOption("ORCA_SITE", "https://staging.yougame.co");
  Launch(POOL, true);
  s_output = std::tmpfile();
  ASSERT_NE(s_output, nullptr);
  Status::SetOutput(s_output);
  YG::Start();
  YG::FindMatch();
  auto request = picojson::value(picojson::object{});
  for (int i = 0; i < 20; ++i)
  {
    std::unique_lock lock(s_mutex);
    ASSERT_TRUE(s_ready.wait_for(lock, 20s, [] { return !s_requests.empty(); }));
    request = std::move(s_requests.front());
    s_requests.pop_front();
    lock.unlock();
    if (request.get("type").to_str() != "hello")
      break;
    Answer(request, R"({"app":true,"signedIn":true})");
  }
  ASSERT_EQ(request.get("type").to_str(), "mpTicket");
  Answer(request, newer ?
                      R"({"ticket":"e30.fake","mode":"unranked","updateAvailable":"99.0.0"})" :
                      R"({"ticket":"e30.fake","mode":"unranked"})");
  const auto failed = NewsOf(YG::News::Kind::Failed);
  ASSERT_TRUE(failed);
  EXPECT_EQ(failed->text, newer ? OUT_OF_DATE : NOT_AVAILABLE);
  EXPECT_FALSE(YG::Searching());
  EXPECT_EQ(s_opened.load(), 0);
}

// The page updates such a copy itself: this code keeps the site's own words and is no such end.
void AnOutdatedOrcaKeepsTheSitesWords()
{
  ASSERT_NO_FATAL_FAILURE(StartModes());
  YG::FindMatch();
  Refuse(Next("mpTicket"), "orca_outdated");
  const auto failed = NewsOf(YG::News::Kind::Failed);
  ASSERT_TRUE(failed);
  EXPECT_EQ(failed->text, "Unavailable");
  EXPECT_EQ(failed->refused, "orca_outdated");
  EXPECT_FALSE(YG::OutOfDate(failed->refused));
}

// A match goes on when only the next ticket for its room is refused.
void ARefusedRenewalKeepsTheMatch(const char* code)
{
  picojson::value ticket;
  ASSERT_NO_FATAL_FAILURE(SearchQueue(Omc::OnlineMode::Unranked,
                                      R"({"ticket":"e30.search","mode":"unranked"})",
                                      {{"mode", picojson::value("unranked")}}, &ticket));
  auto go = Go({});
  go["ticket"] = picojson::value("e30.room");
  QueueFrame(1, go);
  Answer(Next("netOpen"), R"({"conn":2})");
  WelcomePeer(2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"link","v":"no"}})", 2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"code","v":"fake-code"}})", 2);
  const auto matched = NewsOf(YG::News::Kind::Matched);
  ASSERT_TRUE(matched);
  YG::Connected();
  YG::AdvanceRoomTimeForTests(45min);
  Send(R"(yg {"push":{"type":"net","conn":2,"event":"close","code":1006}})");
  Refuse(Next("mpTicket"), code);
  const auto back = Next("netOpen", 10s);
  EXPECT_EQ(back.get("room").to_str(), "match1");
  for (const auto& news : YG::Take())
    EXPECT_NE(news.kind, YG::News::Kind::Failed) << news.text;
  matched->link.done(matched->link.ctx);
}

// No app and no sign-in: the site is asked without either, once, and the search never waits.
void ACopyWithoutTheAppAsksTheSite(int status, const char* body, bool newer)
{
  static std::mutex mutex;
  static std::vector<std::string> urls;
  YG::SetNewerVersionForTests([status, body](const std::string& url, std::string* answer) {
    std::lock_guard lock(mutex);
    urls.push_back(url);
    *answer = body;
    return status;
  });
  SetOption("YOUGAME_GAME", "");
  SetOption("ORCA_SITE", "https://staging.yougame.co");
  StartLocal();
  const auto hello = Next("hello");
  LocalAnswer(hello, R"({"app":false,"signedIn":false,"netBroker":{"version":1},)"
                     R"("omc1":{"pool":"omc-1:pplus","caps":["omc1:0"],"k":4,"min":3,)"
                     R"("mode":"teams","teams":[0,1,0,1],"maxLocal":2,"localPlayers":1,)"
                     R"("issuerName":"test","keyId":"0102030405060708",)"
                     R"("issuer":")" + std::string(64, '1') + R"(","release":"one"}})");
  EXPECT_TRUE(Next("caps").contains("caps"));
  for (int search = 0; search < 2; ++search)
  {
    YG::Take();
    YG::FindMatch();
    EXPECT_TRUE(Next("mpTicket").contains("id"));  // stays unanswered
    int said = 0;
    const auto until = std::chrono::steady_clock::now() + (newer && search == 0 ? 10s : 1s);
    while (std::chrono::steady_clock::now() < until && !(said && search == 0))
    {
      for (const auto& news : YG::Take())
      {
        EXPECT_NE(news.kind, YG::News::Kind::Failed) << news.text;
        if (news.kind == YG::News::Kind::NewVersion)
        {
          ++said;
          EXPECT_TRUE(news.text.starts_with(
              "This version is out of date. Get the new one at staging.yougame.co/g/"))
              << news.text;
        }
      }
      std::this_thread::sleep_for(5ms);
    }
    EXPECT_EQ(said, newer && search == 0 ? 1 : 0);
    EXPECT_TRUE(YG::Searching());
    YG::Leave("next search");
  }
  std::lock_guard lock(mutex);
  ASSERT_EQ(urls.size(), 1u);
  const std::string& url = urls.front();
  EXPECT_TRUE(url.starts_with("https://staging.yougame.co/api/native/builds/by-file?slug=")) << url;
  const auto hash = url.find("&sha256=");
  ASSERT_NE(hash, url.npos);
  EXPECT_EQ(url.size() - hash, 8u + 64u) << url;
}

void SearchExpiry(bool cancel, bool other_error)
{
  picojson::value ticket;
  constexpr char answer[] = R"({"ticket":"e30.search","mode":"bo3","bo3":true})";
  ASSERT_NO_FATAL_FAILURE(SearchQueue(Omc::OnlineMode::Ranked, answer,
                                      {{"mode", picojson::value("bo3")}}, &ticket));
  YG::Take();  // initial search line
  const auto expire = [](int conn, const char* code) {
    QueueFrame(conn, {{"type", picojson::value("search-error")}, {"code", picojson::value(code)}});
    Send(R"(yg {"push":{"type":"net","conn":)" + std::to_string(conn) +
         R"(,"event":"close","code":4004}})");
  };
  if (other_error)
  {
    expire(1, "search_unavailable");
    EXPECT_FALSE(Failure().empty());
  }
  else if (cancel)
  {
    expire(1, "search_expired");
    const auto until = std::chrono::steady_clock::now() + 1s;
    while (!s_closed.load() && std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(5ms);
    EXPECT_TRUE(YG::Searching());
    YG::Leave("cancel during retry");
  }
  else
  {
    for (int conn : {1, 2})
    {
      if (conn == 2)
        ASSERT_NO_FATAL_FAILURE(AdvanceFinder(61s));
      expire(conn, "search_expired");
      const auto next = Next("mpTicket");
      EXPECT_EQ(next.get("mode").to_str(), "bo3");
      EXPECT_TRUE(YG::Take().empty());  // silent renewal
      Answer(next, answer);
      const auto open = Next("netOpen");
      ASSERT_EQ(open.get("accept"), picojson::value(true));
      const std::string id = std::to_string(conn + 1);
      Answer(open, R"({"conn":)" + id + "}");
      Send(R"(yg {"push":{"type":"net","conn":)" + id + R"(,"event":"open"}})");
    }
    expire(3, "search_expired");  // replacement expired too quickly
    EXPECT_FALSE(Failure().empty());
  }
  std::unique_lock lock(s_mutex);
  EXPECT_FALSE(s_ready.wait_for(lock, 2s, [] { return !s_requests.empty(); }));
}

void TeamsLinkOnEverySearch(bool advertised)
{
  ASSERT_NO_FATAL_FAILURE(StartModes({}, false, advertised));
  const char* update = "Update your game to play this mode.";
  for (int conn : {1, 2, 3})
  {
    if (conn != 2)  // The second ticket is a renewal. The third is a new search.
      YG::FindMatch({Omc::OnlineMode::Teams, {}});
    const auto ticket = Next("mpTicket");
    EXPECT_EQ(ticket.contains("omc_link"), advertised);
    if (advertised)
      EXPECT_EQ(ticket.get("omc_link"), picojson::value(1.));
    Answer(ticket, R"({"ticket":"e30.fake","mode":"2v2"})");  // no capability echo
    const std::string id = std::to_string(conn);
    Answer(Next("netOpen"), R"({"conn":)" + id + "}");
    Send(R"(yg {"push":{"type":"net","conn":)" + id + R"(,"event":"open"}})");
    if (conn == 1)
    {
      QueueFrame(conn, {{"type", picojson::value("notice")},
                        {"code", picojson::value("unsupported_version")},
                        {"error", picojson::value(update)}});
      const auto notice = NewsOf(YG::News::Kind::VersionNotice);
      ASSERT_TRUE(notice);
      EXPECT_EQ(notice->text, update);
      EXPECT_TRUE(YG::Searching());
      QueueFrame(conn, {{"type", picojson::value("search-error")},
                        {"code", picojson::value("search_expired")}});
      Send(R"(yg {"push":{"type":"net","conn":1,"event":"close","code":4004}})");
      continue;
    }
    QueueFrame(conn, {{"type", picojson::value(conn == 2 ? "search-error" : "error")},
                      {"code", picojson::value("unsupported_version")},
                      {"error", picojson::value(update)}});
    const auto failed = NewsOf(YG::News::Kind::Failed);
    ASSERT_TRUE(failed);
    EXPECT_EQ(failed->text, update);
    EXPECT_EQ(failed->refused, "unsupported_version");
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(10s));
    EXPECT_FALSE(YG::Searching());
    std::lock_guard lock(s_mutex);
    EXPECT_TRUE(s_requests.empty());
  }
}

void TeamsSearchWithoutAPage()
{
  picojson::value ticket;
  ASSERT_NO_FATAL_FAILURE(SearchQueue(
      Omc::OnlineMode::Teams, R"({"ticket":"e30.fake","mode":"2v2"})",
      {{"mode", picojson::value("2v2")},
       {"omc1", picojson::value(picojson::object{
           {"offer", picojson::value(R"({"matchId":"20000000-0000-4000-8000-000000000000"})")}})}},
      &ticket));
  ExpectModeTicket(ticket, "2v2", "omc-1:pplus-2v2");
  EXPECT_EQ(ticket.get("queue").to_str(), "casual");
  EXPECT_EQ(ticket.get("local_players"), picojson::value(1.));
  EXPECT_EQ(ticket.get("players"), picojson::value(4.));
  EXPECT_FALSE(ticket.contains("room"));
  // A go for a proposal this seat never accepted starts nothing.
  auto go = Go({.go_proposal = "ffffffffffffffffffffffffffffffff"});
  go["omc1"] = picojson::value(picojson::object{});
  QueueFrame(1, go);
  const auto failed = NewsOf(YG::News::Kind::Failed);
  ASSERT_TRUE(failed);
  EXPECT_EQ(failed->text, "Couldn't start the match. Try again.");
  // The menu goes back to its fighters with that, not to the panel.
  EXPECT_TRUE(failed->queued);
  EXPECT_EQ(failed->mode, Omc::OnlineMode::Teams);
  EXPECT_FALSE(failed->mesh);
  EXPECT_EQ(s_opened.load(), 1);
}

// From the menu's pick to the match in a friend's room, and out again.
void MeetInARoom(const Omc::OnlineSearch& search, const char* answer)
{
  ASSERT_NO_FATAL_FAILURE(StartModes());
  YG::FindMatch(search);
  Answer(Next("mpTicket"), answer);
  Answer(Next("netOpen"), R"({"conn":2})");
  Send(R"(yg {"push":{"type":"net","conn":2,"event":"open"}})");
  RoomFrame(R"({"t":"welcome","me":"me","host":"peer","players":[{"id":"me","name":"Guest"},)"
            R"({"id":"peer","name":"Room owner"}],"room":{"omc":{"v":1}}})");
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"relay","v":"1"}})");
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"link","v":"no"}})", 2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"code","v":"fake-code"}})", 2);
  const auto matched = NewsOf(YG::News::Kind::Matched);
  ASSERT_TRUE(matched);
  EXPECT_EQ(matched->room, "longroom1234");
  if (search.mode == Omc::OnlineMode::Room)
    EXPECT_EQ(YG::RoomHostName(), "Room owner");
  YG::Connected();
  matched->link.done(matched->link.ctx);
  YG::Leave("test over");
}

// A friend watches the match in that room: the room says so, and only the room.
void AFriendWatchesTheRoom()
{
  constexpr char live[] =
      R"({"t":"live","v":1,"base":"https://staging.yougame.co/api/omc/live","for":60})";
  const auto watching = [](bool wanted) {
    const auto until = std::chrono::steady_clock::now() + 5s;
    while ((YG::Watching().permit != nullptr) != wanted && std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(5ms);
    return YG::Watching().permit != nullptr;
  };
  ASSERT_NO_FATAL_FAILURE(StartModes());
  YG::FindMatch({Omc::OnlineMode::Room, "KF7B"});
  Answer(Next("mpTicket"), R"({"ticket":"e30.fake","room":"longroom1234","mode":"unranked",)"
                           R"("room_code":"KF7B"})");
  Answer(Next("netOpen"), R"({"conn":2})");
  Send(R"(yg {"push":{"type":"net","conn":2,"event":"open"}})");
  EXPECT_EQ(CountSent(Omc::FRIEND_WATCH_READY), 0);
  RoomFrame(R"({"t":"welcome","me":"me","host":"peer","players":[{"id":"me"},{"id":"peer"}],)"
            R"("room":{"omc":{"v":1}}})");
  EXPECT_TRUE(WaitSent(Omc::FRIEND_WATCH_READY, 1));
  // What the other player says, or another connection, is not the room's word.
  RoomFrame(std::string(R"({"t":"msg","from":"peer","d":)") + live + "}");
  RoomFrame(live, 7);
  std::this_thread::sleep_for(100ms);
  EXPECT_FALSE(watching(false));
  RoomFrame(live);
  EXPECT_TRUE(watching(true));
  EXPECT_EQ(YG::Watching().base, "https://staging.yougame.co/api/omc/live");
  // Someone else takes the seat.
  RoomFrame(R"({"t":"leave","players":[{"id":"me"}]})");
  EXPECT_FALSE(watching(false));
  RoomFrame(R"({"t":"join","players":[{"id":"me"},{"id":"stranger"}]})");
  std::this_thread::sleep_for(100ms);
  EXPECT_FALSE(watching(false));
  RoomFrame(live);
  EXPECT_TRUE(watching(true));
  RoomFrame(R"({"t":"live","v":1,"stop":1})");
  EXPECT_FALSE(watching(false));
  RoomFrame(live);
  EXPECT_TRUE(watching(true));
  YG::Leave("test over");
  EXPECT_FALSE(watching(false));
}

std::mutex s_log_mutex;
std::string s_log;

// Runs `check` with the log at its fullest and reads all of it, and stderr: whoever gets a player's
// log must not be able to join them, so none of `codes` is in there.
template <typename Check>
void KeepsOutOfTheLog(Check check, std::initializer_list<std::string_view> codes)
{
  using namespace Common::Log;
  struct BaseLayer final : Config::ConfigLayerLoader
  {
    BaseLayer() : ConfigLayerLoader(Config::LayerType::Base) {}
    void Load(Config::Layer*) override {}
    void Save(Config::Layer*) override {}
  };
  struct Capture final : LogListener
  {
    void Log(LogLevel, const char* text) override
    {
      std::lock_guard lock(s_log_mutex);
      s_log += text;
    }
  };
  Config::AddLayer(std::make_unique<BaseLayer>());
  LogManager::Init();
  auto& logs = *LogManager::GetInstance();
  // The file's listener too: some lines go to the file alone.
  for (const auto id : {LogListener::FILE_LISTENER, LogListener::LOG_WINDOW_LISTENER})
  {
    logs.RegisterListener(id, std::make_unique<Capture>());
    logs.EnableListener(id, true);
  }
  logs.EnableListener(LogListener::CONSOLE_LISTENER, false);
  logs.SetConfigLogLevel(LogLevel::LDEBUG);
  for (int type = 0; type < static_cast<int>(LogType::NUMBER_OF_LOGS); ++type)
    logs.SetEnable(static_cast<LogType>(type), true);
  const auto read = [] {
    std::lock_guard lock(s_log_mutex);
    return s_log;
  };
  ::testing::internal::CaptureStderr();
  check();
  const auto until = std::chrono::steady_clock::now() + 5s;
  while (read().find("omc: YouGame: leaving") == std::string::npos &&
         std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(5ms);
  std::string all = read() + ::testing::internal::GetCapturedStderr();
  // This is the whole log: the line that says a room opened is in it, without the room's code.
  bool opened = false;
  for (const char* conn : {"1", "2"})  // a search has its queue on the first
    opened |= all.find(fmt::format("net open conn {} room", conn)) != std::string::npos;
  EXPECT_TRUE(opened) << all;
  Common::ToLower(&all);
  for (const auto code : codes)
  {
    std::string lower(code);
    Common::ToLower(&lower);
    EXPECT_EQ(all.find(lower), std::string::npos) << code << " is in the log:\n" << all;
  }
}

// `ticket`: the omc ticket the match's seat must carry (the accepted proposal's go's), or none.
void AwaitMatched(YouGameLinkCalls& link, const std::string& session, bool queued,
                  const std::vector<u8>& ticket = {})
{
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
        // The seat declaration for the replay archive: the Find ticket's claims (OpenMatch's), and
        // none from a friend room's ticket with no claims ("e30" is {}).
        if (queued)
          EXPECT_EQ(news.declaration,
                    Omc::Archive::SeatDeclaration("project-plus", "unranked", 2, POOL));
        else
          EXPECT_FALSE(news.declaration.has_value());
        EXPECT_EQ(std::vector<u8>(static_cast<const u8*>(news.me->ticket),
                                  static_cast<const u8*>(news.me->ticket) + news.me->ticket_len),
                  ticket);
        link = news.link;
      }
    }
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_NE(link.ctx, nullptr);
  YG::Connected();
}

// The peer's link didn't come up: the match takes the room relay.
void ConnectRelay(YouGameLinkCalls& link, const std::string& session, bool queued,
                  const std::vector<u8>& ticket = {}, int conn = 2)
{
  WelcomePeer(conn);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"link","v":"no"}})", conn);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"code","v":"fake-code"}})", conn);
  AwaitMatched(link, session, queued, ticket);
}

// The app's side of a direct link: the section its helper maps, with one ring of packets each way
// (YouGameLink.cpp's layout, version 1), and the two wakes. This process plays both sides, so the
// game is given duplicates, which its channel closes.
class AppChannel
{
public:
  static constexpr u32 SLOTS = 256, STRIDE = 1280, MAX_PACKET = 1200;
  static constexpr u32 OUT_RING = 128, RING_SIZE = 128 + SLOTS * STRIDE;
  static constexpr u32 IN_RING = OUT_RING + RING_SIZE, SECTION_SIZE = IN_RING + RING_SIZE;
  static constexpr u32 LINK_IDS = 32, LINK_STATES = 38, HEAD = 0, TAIL = 64;
  static constexpr u8 UP = 2;

  AppChannel()
  {
#ifdef _WIN32
    m_section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, SECTION_SIZE,
                                   nullptr);
    m_to_app = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_to_game = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (m_section && m_to_app && m_to_game)
    {
      m_memory =
          static_cast<u8*>(MapViewOfFile(m_section, FILE_MAP_ALL_ACCESS, 0, 0, SECTION_SIZE));
    }
#else
    m_file = std::tmpfile();
    if (m_file && ftruncate(fileno(m_file), SECTION_SIZE) == 0 && pipe(m_to_app) == 0 &&
        pipe(m_to_game) == 0)
    {
      void* const mapped =
          mmap(nullptr, SECTION_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fileno(m_file), 0);
      m_memory = mapped == MAP_FAILED ? nullptr : static_cast<u8*>(mapped);
    }
#endif
    if (!m_memory)
      return;
    std::memcpy(m_memory, "YGDL", 4);
    const u32 header[] = {1, SLOTS, STRIDE, MAX_PACKET, OUT_RING, IN_RING};
    std::memcpy(m_memory + 4, header, sizeof(header));
  }

  ~AppChannel()
  {
#ifdef _WIN32
    if (m_memory)
      UnmapViewOfFile(m_memory);
    for (const HANDLE handle : {m_section, m_to_app, m_to_game})
      if (handle)
        CloseHandle(handle);
#else
    if (m_memory)
      munmap(m_memory, SECTION_SIZE);
    for (const int fd : {m_to_app[0], m_to_app[1], m_to_game[0], m_to_game[1]})
      if (fd >= 0)
        close(fd);
    if (m_file)
      std::fclose(m_file);
#endif
  }

  AppChannel(const AppChannel&) = delete;
  AppChannel& operator=(const AppChannel&) = delete;

  bool Ready() const { return m_memory != nullptr; }

  // The helper's answer to directAttach: its handles, or on a Mac its file descriptors.
  std::string Attach() const
  {
#ifdef _WIN32
    const auto give = [](HANDLE handle) {
      HANDLE copy = nullptr;
      EXPECT_TRUE(DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &copy, 0,
                                  FALSE, DUPLICATE_SAME_ACCESS));
      return std::to_string(reinterpret_cast<uintptr_t>(copy));
    };
    return R"({"section":)" + give(m_section) + R"(,"toApp":)" + give(m_to_app) +
           R"(,"toGame":)" + give(m_to_game) + "}";
#else
    return R"({"posix":{"section":)" + std::to_string(dup(fileno(m_file))) + R"(,"wake":)" +
           std::to_string(dup(m_to_app[1])) + R"(,"wait":)" + std::to_string(dup(m_to_game[0])) +
           "}}";
#endif
  }

  // The helper lists `link` in the first of the section's three link slots.
  void SetLink(u16 link, u8 state)
  {
    std::memcpy(m_memory + LINK_IDS, &link, sizeof(link));
    std::atomic_ref(m_memory[LINK_STATES]).store(state, std::memory_order_release);
  }

  // The next packet the game sent on `link`, from the ring to the app, within `wait`.
  std::optional<std::vector<u8>> TakeSent(u16 link, std::chrono::milliseconds wait)
  {
    u8* const ring = m_memory + OUT_RING;
    const auto deadline = std::chrono::steady_clock::now() + wait;
    while (true)
    {
      const u32 tail = Word(ring + TAIL).load(std::memory_order_relaxed);
      if (Word(ring + HEAD).load(std::memory_order_acquire) != tail)
      {
        const u8* const slot = ring + 128 + (tail % SLOTS) * STRIDE;
        u16 header[2];
        std::memcpy(header, slot, sizeof(header));
        std::vector<u8> packet(slot + 8, slot + 8 + std::min<u32>(header[0], MAX_PACKET));
        Word(ring + TAIL).store(tail + 1, std::memory_order_release);
        if (header[1] == link)
          return packet;
        continue;
      }
      if (std::chrono::steady_clock::now() >= deadline)
        return std::nullopt;
      std::this_thread::sleep_for(1ms);
    }
  }

  // A packet from the peer on `link`, into the ring to the game, which it wakes.
  void Deliver(u16 link, const std::vector<u8>& packet)
  {
    u8* const ring = m_memory + IN_RING;
    const u32 head = Word(ring + HEAD).load(std::memory_order_relaxed);
    u8* const slot = ring + 128 + (head % SLOTS) * STRIDE;
    const u16 header[4] = {static_cast<u16>(packet.size()), link, 0, 0};
    std::memcpy(slot, header, sizeof(header));
    std::memcpy(slot + sizeof(header), packet.data(), packet.size());
    Word(ring + HEAD).store(head + 1, std::memory_order_release);
#ifdef _WIN32
    SetEvent(m_to_game);
#else
    const u8 wake = 1;
    [[maybe_unused]] const ssize_t written = write(m_to_game[1], &wake, sizeof(wake));
#endif
  }

private:
  static std::atomic_ref<u32> Word(u8* at) { return std::atomic_ref(*reinterpret_cast<u32*>(at)); }

  u8* m_memory = nullptr;
#ifdef _WIN32
  HANDLE m_section = nullptr, m_to_app = nullptr, m_to_game = nullptr;
#else
  std::FILE* m_file = nullptr;
  int m_to_app[2] = {-1, -1}, m_to_game[2] = {-1, -1};
#endif
};

// The first message of `kind` this copy sent its peer through the room, within 5 s. Null: none.
std::optional<picojson::value> SentMessage(std::string_view kind)
{
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  for (size_t seen = 0; std::chrono::steady_clock::now() < deadline;)
  {
    {
      std::lock_guard lock(s_mutex);
      for (; seen < s_sent_data.size(); ++seen)
      {
        picojson::value v;
        if (picojson::parse(v, s_sent_data[seen]).empty() && v.is<picojson::object>() &&
            v.get("t").to_str() == "msg" && v.get("d").get("k").to_str() == kind)
        {
          return v.get("d");
        }
      }
    }
    std::this_thread::sleep_for(10ms);
  }
  return std::nullopt;
}

// An omc ticket as rooms signs one for a 1v1 go (any key: the game doesn't check it).
std::vector<u8> RoomsTicket()
{
  omc_key rooms{};
  EXPECT_EQ(omc_key_new(&rooms), 0);
  omc_ticket t{};
  std::snprintf(t.matchmaker, sizeof t.matchmaker, "%s", "issuer.test");
  std::snprintf(t.profile, sizeof t.profile, "%s", OMC_BPP0_PROFILE);
  std::snprintf(t.mode, sizeof t.mode, "%s", "1v1");
  t.n_seats = 2;
  t.seats[1].machine = 1;
  t.not_after = static_cast<u64>(std::time(nullptr)) + 3600;
  std::vector<u8> out(1024);
  out.resize(omc_ticket_write(&t, &rooms, out.data(), out.size()));
  EXPECT_FALSE(out.empty());
  return out;
}

std::vector<u8> Unhex(std::string_view hex)
{
  std::vector<u8> out(hex.size() / 2);
  for (size_t i = 0; i < out.size(); ++i)
    EXPECT_EQ(std::from_chars(hex.data() + 2 * i, hex.data() + 2 * i + 2, out[i], 16).ptr,
              hex.data() + 2 * i + 2);
  return out;
}

void CupCarriesItsSet()
{
  picojson::value ticket;
  ASSERT_NO_FATAL_FAILURE(SearchQueue(Omc::OnlineMode::Cup,
      R"({"ticket":"e30.fake","mode":"cup","cup":{"match":"m","bestOf":3,"opponent":"B"}})",
      {{"mode", picojson::value("cup")}}, &ticket));
  ExpectModeTicket(ticket, "cup", "omc-0:pplus-cup");
  EXPECT_EQ(ticket.get("cup").to_str(), "KFQBTXWZ");
  EXPECT_TRUE(YG::TakeCupCode().empty());
  auto go = Go({.signed_ticket = YG::Base64(RoomsTicket())});
  go["ticket"] = picojson::value("e30.first");
  go["set"] = RankedGrant();
  ASSERT_TRUE(picojson::parse(go["cup"], R"({"match":"m","games":[0,1],"names":["A","B"]})").empty());
  QueueFrame(1, go);
  const auto room = Next("netOpen");
  EXPECT_EQ(room.get("room").to_str(), "match1");
  Answer(room, R"({"conn":2})");
  WelcomePeer(2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"link","v":"no"}})", 2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"code","v":"fake-code"}})", 2);
  const auto matched = NewsOf(YG::News::Kind::Matched);
  ASSERT_TRUE(matched);
  EXPECT_EQ(matched->mode, Omc::OnlineMode::Cup);
  EXPECT_EQ(matched->set, go["set"].serialize());
  EXPECT_EQ(matched->cup, go["cup"].serialize());
  YG::Connected();
  RoomFrame(std::string(R"({"t":"set-result","id":")") + SET_ID +
            R"(","status":"organizer","why":"left"})", 2);
  const auto until = std::chrono::steady_clock::now() + 5s;
  std::string reply;
  while ((reply = YG::TakeSetResult()).empty() && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(5ms);
  EXPECT_NE(reply.find("organizer"), std::string::npos);
}

// The code of the app's real hello, in the game's own menus.
void TheAppsCodeOpensItsBox()
{
  ASSERT_NO_FATAL_FAILURE(StartModes());
  ASSERT_TRUE(YG::ModeReady(Omc::OnlineMode::Cup));
  ASSERT_TRUE(YG::HasCupCode());
  Omc::Test::CheckTheAppsCode();
}

// A cup match in play on connection 2, through the real search, go and room.
void StartCupMatch(std::optional<YG::News>* matched)
{
  picojson::value ticket;
  ASSERT_NO_FATAL_FAILURE(SearchQueue(Omc::OnlineMode::Cup,
      R"({"ticket":"e30.fake","mode":"cup","cup":{"match":"m","bestOf":3,"opponent":"B"}})",
      {{"mode", picojson::value("cup")}}, &ticket));
  auto go = Go({.signed_ticket = YG::Base64(RoomsTicket())});
  go["ticket"] = picojson::value("e30.first");
  go["set"] = RankedGrant();
  ASSERT_TRUE(picojson::parse(go["cup"], R"({"match":"m","games":[],"names":["A","B"]})").empty());
  QueueFrame(1, go);
  Answer(Next("netOpen"), R"({"conn":2})");
  WelcomePeer(2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"link","v":"no"}})", 2);
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"code","v":"fake-code"}})", 2);
  *matched = NewsOf(YG::News::Kind::Matched);
  ASSERT_TRUE(*matched);
  YG::Connected();
}

std::string CupReport()
{
  return std::string(R"({"t":"set-report","id":")") + SET_ID + R"(","games":[0,0],"sig":"x"})";
}

std::string CupResult(const char* status)
{
  return std::string(R"({"t":"set-result","id":")") + SET_ID + R"(","status":")" + status + "\"}";
}

void DropConn(int conn, const char* answer = nullptr)
{
  const std::string start = R"(yg {"push":{"type":"net","conn":)" + std::to_string(conn);
  if (answer)
    Send(start + R"(,"event":"error","code":"refused","message":"the rooms server answered )" +
         answer + R"("}})");
  Send(start + R"(,"event":"close","code":1006}})");
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(0s));
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(0s));
}

// `sockets` opened so far, and no more even after every retry's time.
void NoMoreSockets(int sockets)
{
  for (int i = 0; i < 3; ++i)
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(20s));
  EXPECT_EQ(s_opened.load(), sockets);
}

// "organizer" first, then this side's finished report: it goes out once, on the open room or after
// one reconnect. An unfinished match sends nothing and never opens the room again.
void CupOrganizerBeforeReport(bool dropped, bool finished)
{
  std::optional<YG::News> matched;
  ASSERT_NO_FATAL_FAILURE(StartCupMatch(&matched));
  RoomFrame(CupResult("organizer"), 2);
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(0s));
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(0s));
  int sockets = 2;
  if (dropped)
  {
    ASSERT_NO_FATAL_FAILURE(DropConn(2));
    ASSERT_NO_FATAL_FAILURE(NoMoreSockets(sockets));
  }
  const std::string abort = std::string(R"({"t":"set-abort","id":")") + SET_ID + "\"}";
  YG::SendSet(finished ? CupReport() : abort);
  if (dropped && finished)
  {
    // The menu may leave the match at once. The report still finds its room.
    YG::Leave(YG::MATCH_OVER);
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(2s));
    const auto reopened = Next("netOpen");
    EXPECT_EQ(reopened.get("room").to_str(), "match1");
    EXPECT_EQ(reopened.get("ticket").to_str(), "e30.first");
    Answer(reopened, R"({"conn":3})");
    ++sockets;
    WelcomePeer(3);
  }
  if (finished)
    EXPECT_TRUE(WaitSent(CupReport(), 1));
  if (!dropped)
  {
    RoomFrame(CupResult("organizer"), 2);
    RoomFrame(CupResult("confirmed"), 2);
    ASSERT_NO_FATAL_FAILURE(DropConn(2));
  }
  ASSERT_NO_FATAL_FAILURE(NoMoreSockets(sockets));
  EXPECT_EQ(CountSent(CupReport()), finished ? 1 : 0);
  EXPECT_EQ(CountSent(abort), 0);
  EXPECT_FALSE(YG::SetRoomLost(SET_ID));
  matched->link.done(matched->link.ctx);
}

// The next bracket match is searched, cancelled and searched again while the last one's report still
// waits for its room.
void CupReportGoesOnBesideTheNextSearch()
{
  std::optional<YG::News> matched;
  ASSERT_NO_FATAL_FAILURE(StartCupMatch(&matched));
  YG::SendSet(CupReport());
  EXPECT_TRUE(WaitSent(CupReport(), 1));
  RoomFrame(CupResult("pending"), 2);
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(0s));
  matched->link.done(matched->link.ctx);
  s_last_leave_conn = 0;
  YG::Leave(YG::MATCH_OVER);
  const auto search = [] {
    YG::FindMatch({Omc::OnlineMode::Cup, "KFQBTXWZ"});
    return Next("mpTicket");
  };
  const std::string next =
      R"({"ticket":"e30.next","mode":"cup","cup":{"match":"n","bestOf":3,"opponent":"C"}})";
  Answer(search(), next);
  auto queue = Next("netOpen");
  EXPECT_EQ(queue.get("ticket").to_str(), "e30.next");
  Answer(queue, R"({"conn":3})");
  Send(R"(yg {"push":{"type":"net","conn":3,"event":"open"}})");
  EXPECT_NE(s_last_leave_conn.load(), 2);  // its room still waits for the answer

  // The old room drops: the report's own socket comes back, the search stays as it is.
  ASSERT_NO_FATAL_FAILURE(DropConn(2));
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(2s));
  const auto room = Next("netOpen");
  EXPECT_EQ(room.get("room").to_str(), "match1");
  EXPECT_EQ(room.get("ticket").to_str(), "e30.first");

  // Cancel, and find again, with that socket still opening.
  YG::Leave("cancelled the search");
  EXPECT_TRUE(WaitSent(R"({"t":"cancel"})", 1));
  Send(R"(yg {"push":{"type":"net","conn":3,"event":"close","code":1000}})");
  Answer(search(), next);
  queue = Next("netOpen");
  EXPECT_EQ(queue.get("ticket").to_str(), "e30.next");
  Answer(queue, R"({"conn":4})");
  Send(R"(yg {"push":{"type":"net","conn":4,"event":"open"}})");

  Answer(room, R"({"conn":5})");
  Send(R"(yg {"push":{"type":"net","conn":5,"event":"open"}})");
  RoomFrame(R"({"t":"welcome","me":"me","host":"peer","players":[{"id":"me"}]})", 5);
  EXPECT_TRUE(WaitSent(CupReport(), 2));
  RoomFrame(CupResult("confirmed"), 5);
  const auto until = std::chrono::steady_clock::now() + 5s;
  while (s_last_leave_conn.load() != 5 && std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(5ms);
  EXPECT_EQ(s_last_leave_conn.load(), 5);
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(0s));
  EXPECT_EQ(CountSent(CupReport()), 2);
  // The search never noticed.
  QueueFrame(4, {{"type", picojson::value("search-error")}, {"code", picojson::value("cup_over")},
                 {"error", picojson::value("You won\n this match.")}});
  const auto failed = NewsOf(YG::News::Kind::Failed);
  ASSERT_TRUE(failed);
  EXPECT_EQ(failed->mode, Omc::OnlineMode::Cup);
  EXPECT_EQ(failed->refused, "cup_over");
  EXPECT_EQ(failed->text, "You won this match.");
}

// The room is gone after a lost connection: the player reads that, and where to look.
void CupRoomGone(const char* answer)
{
  std::optional<YG::News> matched;
  ASSERT_NO_FATAL_FAILURE(StartCupMatch(&matched));
  Omc::MatchSet set;
  ASSERT_TRUE(set.Begin(Omc::OnlineMode::Cup, 1, matched->set, 0, matched->cup));
  ASSERT_NO_FATAL_FAILURE(DropConn(2));
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(2s));
  Answer(Next("netOpen"), R"({"conn":3})");
  ASSERT_NO_FATAL_FAILURE(DropConn(3, answer));
  ASSERT_NO_FATAL_FAILURE(NoMoreSockets(3));
  EXPECT_TRUE(YG::SetRoomLost(SET_ID));
  set.PollRoom(1000);
  EXPECT_EQ(set.State(), Omc::MatchSet::Status::NoAnswer);
  EXPECT_EQ(set.Score(), "This match has ended. Check your bracket.");
  EXPECT_TRUE(set.Abort().empty());
  matched->link.done(matched->link.ctx);
}

// A 1v1 accept proves the seat: the ticket session's key, its delegated seat, the card's fingerprint
// and the queue's mode, signed over "yougame accept1" and the proposal's 16 bytes. The go's
// signedTicket for that proposal then rides in the match's seat.
void CheckAcceptProof()
{
  YG::SetCardFingerprintForTests(CARD);
  // The seat comes after the ticket, as an app's can: the queue waits for it, so the accept has it.
  s_seat_delay = 300ms;
  const std::vector<u8> ticket = RoomsTicket();
  std::string session;
  ASSERT_NO_FATAL_FAILURE(OpenMatch(true, &session, {.signed_ticket = YG::Base64(ticket)}));
  const auto accept = Sent("accept");
  ASSERT_TRUE(accept);
  EXPECT_EQ(accept->get("proposal").to_str(), PROPOSAL_ID);
  const picojson::value& identity = accept->get("identity");
  ASSERT_TRUE(identity.is<picojson::object>()) << accept->serialize();
  const std::vector<u8> key = Unhex(session);
  ASSERT_EQ(key.size(), 32u);
  EXPECT_EQ(identity.get("session").to_str(), YG::Base64(key));
  EXPECT_EQ(identity.get("profile").to_str(), OMC_BPP0_PROFILE);
  EXPECT_EQ(identity.get("mode").to_str(), "unranked");
  EXPECT_EQ(identity.get("fingerprint").to_str(), YG::Base64(Unhex(CARD)));
  ASSERT_TRUE(identity.get("seats").is<picojson::array>());
  ASSERT_EQ(identity.get("seats").get<picojson::array>().size(), 1u);
  const picojson::value& delegated = identity.get("seats").get(0);
  const auto player = Orca::Net::DecodeInlineKeyframe(delegated.get("player").to_str(), 32);
  const auto delegation =
      Orca::Net::DecodeInlineKeyframe(delegated.get("delegation").to_str(), 64);
  ASSERT_TRUE(player && delegation && delegated.get("notAfter").is<double>());
  omc_seat seat{};
  std::memcpy(seat.player, player->data(), 32);
  std::memcpy(seat.delegation, delegation->data(), 64);
  seat.not_after = static_cast<u64>(delegated.get("notAfter").get<double>());
  EXPECT_EQ(omc_seat_check(&seat, OMC_BPP0_PROFILE, key.data(), 0, std::time(nullptr)), 0);
  const auto sig = Orca::Net::DecodeInlineKeyframe(identity.get("sig").to_str(), 64);
  ASSERT_TRUE(sig);
  std::string message = "yougame accept1";
  for (const u8 b : Unhex(PROPOSAL_ID))
    message += static_cast<char>(b);
  EXPECT_EQ(omc_verify(key.data(), "", message.data(), message.size(), sig->data()), 0);
  // The same signature over another proposal doesn't verify.
  message.back() ^= 1;
  EXPECT_NE(omc_verify(key.data(), "", message.data(), message.size(), sig->data()), 0);

  YouGameLinkCalls link;
  ASSERT_NO_FATAL_FAILURE(ConnectRelay(link, session, true, ticket));
  link.done(link.ctx);
}

// Only the accepted proposal's go brings its ticket: a go naming another proposal, or one that
// fell through (cancelled), plays without one.
void CheckGoTicketOnlyForTheAcceptedProposal(bool cancel)
{
  YG::SetCardFingerprintForTests(CARD);
  Queue queue{.signed_ticket = YG::Base64(RoomsTicket()), .cancel = cancel};
  if (!cancel)
    queue.go_proposal = "fedcba9876543210fedcba9876543210";
  std::string session;
  ASSERT_NO_FATAL_FAILURE(OpenMatch(true, &session, queue));
  ASSERT_TRUE(Sent("accept"));
  YouGameLinkCalls link;
  ASSERT_NO_FATAL_FAILURE(ConnectRelay(link, session, true, {}));
  link.done(link.ctx);
}

// A requeue forgets the accepted proposal and its ticket: the next go, even for the old proposal
// with its signedTicket, carries none.
void CheckTicketClearedOnRequeue()
{
  YG::SetCardFingerprintForTests(CARD);
  const std::vector<u8> ticket = RoomsTicket();
  const Queue queue{.signed_ticket = YG::Base64(ticket)};
  std::string session;
  ASSERT_NO_FATAL_FAILURE(OpenMatch(true, &session, queue));
  YouGameLinkCalls link;
  ASSERT_NO_FATAL_FAILURE(ConnectRelay(link, session, true, ticket));
  link.done(link.ctx);
  YG::Requeue();
  const auto again = Next("mpTicket");
  EXPECT_EQ(again.get("omc_session").to_str(), session);
  Answer(again, std::string(R"({"ticket":")") + FIND_TICKET + "\"}");
  const auto open = Next("netOpen");
  ASSERT_EQ(open.get("accept"), picojson::value(true));
  Answer(open, R"({"conn":3})");
  Send(R"(yg {"push":{"type":"net","conn":3,"event":"open"}})");
  QueueFrame(3, Go(queue));
  const auto room = Next("netOpen");
  EXPECT_EQ(room.get("room").to_str(), "match1");
  Answer(room, R"({"conn":4})");
  YouGameLinkCalls again_link;
  ASSERT_NO_FATAL_FAILURE(ConnectRelay(again_link, session, true, {}, 4));
  again_link.done(again_link.ctx);
}

class EmptyBaseConfig final : public Config::ConfigLayerLoader
{
public:
  EmptyBaseConfig() : ConfigLayerLoader(Config::LayerType::Base) {}
  void Load(Config::Layer*) override {}
  void Save(Config::Layer*) override {}
};

// Two real finder pairings. The other seat locks in each time. Only a manual Find can
// start a third search, even if a late go arrives from the old queue.
void CheckIdleSearch(bool race)
{
  // The app has both before any game starts (UICommon::Init, InitControllers). Drawing the panel
  // asks them whether a controller is plugged in.
  Config::AddLayer(std::make_unique<EmptyBaseConfig>());
  Pad::Initialize();
  std::string session;
  ASSERT_NO_FATAL_FAILURE(OpenMatch(true, &session));
  ASSERT_NE(Omc::Match::Active(), nullptr);
  YouGameLinkCalls first;
  ASSERT_NO_FATAL_FAILURE(ConnectRelay(first, session, true));
  first.done(first.ctx);
  ASSERT_NO_FATAL_FAILURE(Omc::Test::MissHostedPick());
  EXPECT_TRUE(Omc::JoinPanel::MessageForTests().ends_with("Searching again..."));

  const auto again = Next("mpTicket");
  // The app reports every socket it closed. Until then each still counts as one of the four open.
  for (const char* conn : {"1", "2"})
    Send(std::string(R"(yg {"push":{"type":"net","conn":)") + conn +
         R"(,"event":"close","code":1000}})");
  EXPECT_EQ(again.get("omc_session").to_str(), session);
  Answer(again, std::string(R"({"ticket":")") + FIND_TICKET + "\"}");
  Answer(Next("netOpen"), R"({"conn":3})");
  Send(R"(yg {"push":{"type":"net","conn":3,"event":"open"}})");
  QueueFrame(3, Go({}));
  Answer(Next("netOpen"), R"({"conn":4})");
  YouGameLinkCalls second;
  ASSERT_NO_FATAL_FAILURE(ConnectRelay(second, session, true, {}, 4));
  second.done(second.ctx);
  if (race)
  {
    // Force the finder ahead of the CPU as if it had already started another search.
    // Keep its socket open until the CPU stops, then deliver a go on that very socket.
    s_lines.clear();
    YG::Requeue();
    const auto pending = Next("mpTicket");
    Answer(pending, std::string(R"({"ticket":")") + FIND_TICKET + "\"}");
    Answer(Next("netOpen"), R"({"conn":5})");
    Send(R"(yg {"push":{"type":"net","conn":5,"event":"open"}})");
    ASSERT_TRUE(Saw("orca state searching"));
  }
  ASSERT_NO_FATAL_FAILURE(Omc::Test::MissHostedPick());
  ASSERT_EQ(Omc::JoinPanel::MessageForTests(), "Search stopped: two picks timed out");
  QueueFrame(race ? 5 : 3, Go({}));
  if (race)
    EXPECT_TRUE(Sent("cancel"));
  const int connections = race ? 5 : 4;
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while ((YG::Searching() || s_closed < connections) && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(5ms);
  EXPECT_FALSE(YG::Searching());
  EXPECT_EQ(s_closed.load(), connections);
  EXPECT_EQ(s_opened.load(), connections);
  EXPECT_TRUE(YG::Take().empty());

  // Press the default button once after the panel's guard. Test A and Enter.
  namespace TE = Orca::UX::TextEntry;
  ImGuiContext* context = ImGui::CreateContext();
  auto& io = ImGui::GetIO();
  io.DisplaySize = {1280, 720};
  io.IniFilename = nullptr;
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
  io.Fonts->AddFontDefault();
  std::this_thread::sleep_for(1s);
  if (race)
    TE::PressFromPad(TE::Key::Enter);
  else
    TE::Press(TE::Key::Enter, false);
  ImGui::NewFrame();
  Orca::UX::Kit::BeginFrame();
  Omc::JoinPanel::Draw();
  ImGui::Render();
  ImGui::DestroyContext(context);
  Omc::Test::PumpHostedLive();
  const auto fresh = Next("mpTicket");
  EXPECT_FALSE(fresh.contains("room"));
  EXPECT_NE(fresh.get("omc_session").to_str(), session);
  YG::Leave("test finished");
}

// No proof in time (the app never answers playerSeat): the queue opens after its short wait, the
// accept goes without an identity and the match is made all the same.
void CheckMissingProofStillMatches()
{
  YG::SetCardFingerprintForTests(CARD);
  s_hold_seat = true;
  const auto start = std::chrono::steady_clock::now();
  ASSERT_NO_FATAL_FAILURE(OpenMatch(true, nullptr, {.signed_ticket = YG::Base64(RoomsTicket())}));
  EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
  const auto accept = Sent("accept");
  ASSERT_TRUE(accept);
  EXPECT_EQ(accept->get("proposal").to_str(), PROPOSAL_ID);
  EXPECT_FALSE(accept->contains("identity"));
  bool matched = false;
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  Send(R"(yg {"push":{"type":"net","conn":2,"event":"open"}})");
  for (const char* data :
       {R"({"t":"welcome","me":"me","host":"peer","players":[{"id":"me"},{"id":"peer"}],"room":{"omc":{"v":1}}})",
        R"({"t":"msg","from":"peer","d":{"k":"relay","v":"1"}})",
        R"({"t":"msg","from":"peer","d":{"k":"link","v":"no"}})",
        R"({"t":"msg","from":"peer","d":{"k":"code","v":"fake-code"}})"})
  {
    Send(R"(yg {"push":{"type":"net","conn":2,"event":"message","data":)" +
         picojson::value(std::string(data)).serialize() + "}}");
  }
  while (!matched && std::chrono::steady_clock::now() < deadline)
  {
    for (const auto& news : YG::Take())
    {
      ASSERT_NE(news.kind, YG::News::Kind::Failed) << news.text;
      if (news.kind == YG::News::Kind::Matched)
      {
        matched = true;
        // Whatever seat this match signs with, it is never the go's ticket without a seat.
        EXPECT_TRUE(!news.me || news.me->ticket_len == 0);
        if (news.link.done)
          news.link.done(news.link.ctx);
      }
    }
    std::this_thread::sleep_for(10ms);
  }
  EXPECT_TRUE(matched);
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
  Answer(Next("hello"), HelloAnswer());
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

// A hosted copy whose app advertises netBroker.direct asks it, through the bridge, for a link to
// the room's peer, and the match takes that link once it is up and both copies said YES.
enum class HostedLink
{
  Up,
  TestNoDirect,  // ORCA_TEST_COMMANDS=no_direct: a staging build answers NO for the link it got
  Refused,       // the app advertised direct and refused the attach
};

void CheckHostedLink(HostedLink mode)
{
  if (mode == HostedLink::TestNoDirect)
    SetOption("ORCA_TEST_COMMANDS", "no_direct");
  // A production build ignores the test switch (YouGameMatch.cpp's ForceRelay).
  const bool relay =
      mode == HostedLink::Refused || (mode == HostedLink::TestNoDirect && YOUGAME_STAGING);
  constexpr u16 LINK = 7;
  s_direct = true;
  AppChannel channel;
  ASSERT_TRUE(channel.Ready());
  std::string session;
  ASSERT_NO_FATAL_FAILURE(OpenMatch(true, &session));
  WelcomePeer();
  const auto attach = Next("directAttach");
  if (mode == HostedLink::Refused)
  {
    Refuse(attach, "notAvailable");
  }
  else
  {
    Answer(attach, channel.Attach());
    const auto open = Next("directOpen");
    EXPECT_EQ(open.get("conn"), picojson::value(2.));  // the room's, as the app numbers it
    EXPECT_EQ(open.get("peer").to_str(), "peer");
    EXPECT_FALSE(open.contains("relayOnly"));
    Answer(open, "{\"link\":" + std::to_string(LINK) + "}");
    channel.SetLink(LINK, AppChannel::UP);
  }
  const auto mine = SentMessage("link");
  ASSERT_TRUE(mine.has_value());
  EXPECT_EQ(mine->get("v").to_str(), relay ? "no" : "yes");
  // The peer's link came up too: only this copy's answer can send the match through the room.
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"link","v":"yes"}})");
  RoomFrame(R"({"t":"msg","from":"peer","d":{"k":"code","v":"fake-code"}})");
  YouGameLinkCalls link;
  ASSERT_NO_FATAL_FAILURE(AwaitMatched(link, session, true));
  YG::SayMatch(true);
  const std::vector<u8> packet = {1, 2, 3};
  link.send(link.ctx, packet.data(), packet.size());
  u8 reply[1200];
  if (relay)
  {
    // The room relay: the fake app answers the relayed packet as the peer.
    EXPECT_EQ(link.read(link.ctx, reply, 5000000), packet.size());
    EXPECT_FALSE(channel.TakeSent(LINK, 0ms).has_value());
  }
  else
  {
    // Straight into the ring to the app, never onto the room, and the peer's back from the other.
    EXPECT_EQ(channel.TakeSent(LINK, 5000ms), packet);
    const std::vector<u8> back = {4, 5, 6, 7};
    channel.Deliver(LINK, back);
    ASSERT_EQ(link.read(link.ctx, reply, 5000000), back.size());
    EXPECT_EQ(std::vector<u8>(reply, reply + back.size()), back);
    std::lock_guard lock(s_mutex);
    EXPECT_FALSE(std::ranges::any_of(
        s_sent_data, [](const std::string& data) { return data.contains(R"("t":"omc")"); }));
  }
  link.done(link.ctx);
  YG::SendResult(packet);
  YG::SayMatch(false);
  YG::Leave(YG::MATCH_OVER);
  ASSERT_TRUE(Saw(R"(yg {"match":0})"));
  // The room's connections close, and the link (when there was one) once, as it ends.
  const auto closed = std::chrono::steady_clock::now() + 5s;
  const auto links_closed = [] {
    std::lock_guard lock(s_mutex);
    return s_direct_closes.size();
  };
  const size_t links = mode == HostedLink::Refused ? 0 : 1;
  while ((s_closed < 2 || links_closed() < links) && std::chrono::steady_clock::now() < closed)
    std::this_thread::sleep_for(10ms);
  EXPECT_EQ(s_closed.load(), 2);
  EXPECT_EQ(s_receipts.load(), 1);
  EXPECT_EQ(s_refused.load(), 0);
  EXPECT_EQ(s_prompts.load(), 0);
  std::lock_guard lock(s_mutex);
  EXPECT_EQ(s_direct_closes, std::vector<double>(links, LINK));
  EXPECT_EQ(std::ranges::count(s_types, "directAttach"), 1);
  EXPECT_EQ(std::ranges::count(s_types, "directOpen"), mode == HostedLink::Refused ? 0 : 1);
}

void CheckHostedDirectLink()
{
  CheckHostedLink(HostedLink::Up);
}

void CheckHostedTestNoDirect()
{
  CheckHostedLink(HostedLink::TestNoDirect);
}

void CheckHostedRefusedLink()
{
  CheckHostedLink(HostedLink::Refused);
}

void CheckRelay()
{
  YG::SetCardFingerprintForTests(CARD);  // Includes a room invite after leaving the queue.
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
  // Searching from the ask, before the finder runs it, through the wait for hello (the page's
  // queue pick is ignored meanwhile: Orca/UX/PagePick.h).
  EXPECT_TRUE(YG::Searching());
  Answer(hello, HelloAnswer());
  const auto request = Next("mpTicket");
  EXPECT_TRUE(YG::Searching());
  EXPECT_FALSE(request.contains("room"));
  EXPECT_EQ(request.get("lobby").get("compatibility").to_str(), "omc-0:pplus");
  EXPECT_EQ(s_refused.load(), 0);
  EXPECT_EQ(s_prompts.load(), 0);
  // Left: no longer, once the finder has taken the leave.
  YG::Leave("test search ended");
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (YG::Searching() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(10ms);
  EXPECT_FALSE(YG::Searching());
}

void CheckLeaveAfterMatchOver()
{
  YG::SetCardFingerprintForTests(CARD);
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

// The way back into the lobby's room after a match, and the player's own try: only a failure of the
// first is marked, so the game can keep saying why the match ended.
void CheckFailedReturnIsMarked()
{
  YG::SetCardFingerprintForTests(CARD);
  Launch(POOL, true);
  YG::Start();
  Online::RequestJoin("match1");
  Answer(Next("hello"), R"({"app":true,"signedIn":true,"netBroker":{"version":1}})");
  const auto ticket = Next("mpTicket");
  Answer(ticket, R"({"ticket":"e30.fake","room":"match1"})");
  Answer(Next("netOpen"), R"({"conn":2})");
  YouGameLinkCalls link;
  ASSERT_NO_FATAL_FAILURE(ConnectRelay(link, ticket.get("omc_session").to_str(), false));
  link.done(link.ctx);
  YG::Leave(YG::MATCH_OVER);
  for (const bool returns : {true, false, true})
  {
    SCOPED_TRACE(returns);
    if (returns)
      YG::WaitInRoom("match1");
    else
      YG::RetryRoom("match1");
    const auto again = Next("mpTicket");
    ASSERT_EQ(again.get("room").to_str(), "match1");
    Refuse(again, "room_closed");
    const auto failed = NewsOf(YG::News::Kind::Failed);
    ASSERT_TRUE(failed);
    EXPECT_EQ(failed->returning, returns);
  }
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

// For a check that captures the error output itself: a forked test's is captured already, and there
// can be only one. Windows always starts a fresh program.
void RunInAFreshProgram()
{
  GTEST_FLAG_SET(death_test_style, "threadsafe");
}

// The finder lives to process exit. Keep its globals and launch options out of other tests.
template <typename Check>
void RunIsolated(Check check)
{
  check();
  const auto& result = *::testing::UnitTest::GetInstance()->current_test_info()->result();
  for (int i = 0; i < result.total_part_count(); ++i)
    if (const auto& part = result.GetTestPartResult(i); part.failed())
      std::fprintf(stderr, "failed assertion at line %d: %s\n", part.line_number(), part.summary());
  std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
}
}  // namespace

TEST(OmcRoomSwitch, ValidatedDeclaration)
{
  std::string code;
  const auto parse = [&](std::string_view args) { return Omc::HostedRoom::Parse(args, &code); };
  const std::string valid =
      "4 ab01cd pool=omc-1:pplus-2v2 mode=2v2 release=0.9.82 k=4 min=4 maxlocal=1 seats=1";
  const auto four = parse(valid);
  ASSERT_TRUE(four);
  EXPECT_EQ(four->code, "ab01cd");
  EXPECT_EQ(four->path, Omc::LivePath::HostedMesh);
  EXPECT_EQ(four->declaration.k, 4u);
  EXPECT_TRUE(parse("2 abcdef123456 seats=1 mode=1v1 pool=omc-0:pplus release= k=2 maxlocal=1 min=2"));
  EXPECT_FALSE(parse(valid + " unknown=1"));
  EXPECT_FALSE(parse(valid + " k=4"));
  EXPECT_FALSE(parse(valid.substr(0, valid.find(" seats="))));
  for (const auto& [from, to] : std::initializer_list<std::pair<std::string, std::string>>{
           {"4 ", "3 "}, {"ab01cd", "Upper1"}, {"ab01cd", "abcde"}, {"ab01cd", "abcdefghijkl3"},
           {"pool=", "x="}, {"omc-1:", "omc-0:"}, {"pplus", "a/b"}, {"mode=2v2", "mode=ffa"},
           {"k=4", "k=04"}, {"min=4", "min=3"}, {"maxlocal=1", "maxlocal=2"},
           {"seats=1", "seats=0"}, {"release=", "release "}})
    EXPECT_FALSE(parse(std::string(valid).replace(valid.find(from), from.size(), to))) << to;
}

class OmcLocalMeshDeathTest : public OmcMeshTests::OmcSignedMesh
{
protected:
  using Json = picojson::value;

  enum class Run
  {
    Play, Reconnect, LostPair, ChangedRefresh, ChangedRevision,
    Hosted, HostedReconnect, HostedMismatch, HostedCancel, HostedStop, HostedQueuedStop,
    HostedReplace, HostedBadCommit, HostedTimeout, HostedOpen, HostedGuest, HostedLaunchOnly,
    HostedNoAuthority, HostedOtherBuild, HostedMalformed, HostedWrongWelcome, HostedInvalidCounts,
    HostedGenericInvalid, HostedMissingRoom, HostedReservedReconnect, HostedRoster, HostedRoomEnded,
    HostedEarlyOffer, HostedEarlyTimeout, HostedEarlyRefusal, HostedIssuerChange, HostedTeamChange,
    HostedDelayedStop, HostedConflict, HostedChangedPairs, HostedRetry, HostedMissingBinding,
    HostedBadProjection, HostedLimit, HostedOversize, HostedGuestRewelcome, HostedHostRewelcome,
    HostedReuseClaim, HostedReseat, HostedWrongMachine, HostedWrongRemoteSeat, HostedClose,
    HostedVouchers, HostedPeerVoid, HostedNoFingerprint, HostedTeamStocks, HostedNextMatch,
    HostedMidMatchRevision, HostedResultsVoid, HostedRepeatVoid, HostedLeaverVoid, HostedQuitOwed,
  };

  // Binary list fields (OMC1 §3), in order.
  static std::vector<std::pair<u8, std::span<const u8>>> Fields(std::span<const u8> list)
  {
    std::vector<std::pair<u8, std::span<const u8>>> out;
    while (list.size() >= 5)
    {
      const size_t size = size_t(list[1]) << 24 | size_t(list[2]) << 16 | size_t(list[3]) << 8 |
                          list[4];
      if (size > list.size() - 5)
        break;
      out.emplace_back(list[0], list.subspan(5, size));
      list = list.subspan(5 + size);
    }
    return out;
  }

  static std::span<const u8> Field(std::span<const u8> list, u8 key)
  {
    for (const auto& [k, value] : Fields(list))
      if (k == key)
        return value;
    return {};
  }

  // The receipt ID covers everything before the first voucher.
  static std::span<const u8> Core(std::span<const u8> receipt)
  {
    size_t n = 0;
    for (const auto& [key, value] : Fields(receipt))
    {
      if (key == 16)
        break;
      n = static_cast<size_t>(value.data() + value.size() - receipt.data());
    }
    return receipt.first(n);
  }

  static Omc::ReceiptTrust TrustFor(const YG::Admission& admission, std::span<const u8> receipt)
  {
    Omc::Digest agreement{};
    const auto a = Field(receipt, 1);
    omc_sha256(a.data(), a.size(), agreement.data());
    return admission.TrustForReceipt(agreement);
  }

  // Requests up to and including the next of `type`, unanswered. Empty: none came in time.
  static std::vector<picojson::value> Until(std::string_view type, std::chrono::milliseconds timeout)
  {
    std::vector<picojson::value> taken;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock lock(s_mutex);
    while (s_ready.wait_until(lock, deadline, [] { return !s_requests.empty(); }))
    {
      taken.push_back(std::move(s_requests.front()));
      s_requests.pop_front();
      if (taken.back().get("type").to_str() == type)
        return taken;
    }
    return {};
  }

  static std::vector<picojson::value> UntilClose(std::chrono::milliseconds timeout)
  {
    return Until("netClose", timeout);
  }

  static bool SaysLeave(const std::vector<picojson::value>& requests)
  {
    return std::ranges::any_of(requests, [](const Json& request) {
      return request.get("type") == Json("netSend") &&
             OmcMeshTests::Parse(request.get("data").to_str()).get("t") == Json("leave");
    });
  }

  // playerSeat's answer for a hosted seat: `player` delegated to the asking session.
  static Json SeatFor(const Json& ask, const omc_key& player)
  {
    const auto key = ask.get("session").to_str();
    u8 session_key[32]{};
    EXPECT_EQ(key.size(), 64u);
    for (size_t i = 0; i < 32 && 2 * i + 2 <= key.size(); ++i)
      std::from_chars(key.data() + 2 * i, key.data() + 2 * i + 2, session_key[i], 16);
    omc_seat seat{};
    EXPECT_EQ(omc_seat_sign(&seat, &player, OMC_BPP0_PROFILE, session_key, 0,
                            std::time(nullptr) + 3600), 0);
    return Json(picojson::object{{"player", Json(OmcMeshTests::Hex(seat.player))},
                                 {"delegation", Json(OmcMeshTests::Hex(seat.delegation))},
                                 {"notAfter", Json(double(seat.not_after))}});
  }

  // The declaration of a room for another Orca: its `field`, "version" or "commit", differs.
  static void OtherBuild(Json& declaration, std::string_view field)
  {
    auto& build = declaration.get<picojson::object>()["orca_build"].get<picojson::object>();
    build[std::string(field)] = Json(field == "commit" ? std::string(40, 'b') : "0.0.1");
  }
  static constexpr const char OTHER_BUILD[] =
      "launch: room, release or commit is not this build's";

  static std::string Command(unsigned count, const std::string& code)
  {
    const std::string shape = count == 4 ? "pool=omc-1:pplus-2v2 mode=2v2 k=4 min=4" :
                                           "pool=omc-0:pplus mode=1v1 k=2 min=2";
    return std::to_string(count) + " " + code + " " + shape + " maxlocal=1 seats=1 release=" +
           std::string(Orca::Mod::EngineVersion());
  }

  void StartSingles()
  {
    Launch("omc-0:pplus", true);
    SetOption("YOUGAME_GAME", "pplus");
    SetOption("ORCA_ROOM", "oldone");
    SetOption("OMC_K", "2");
    YG::SetCardFingerprintForTests(std::string(64, '0'));
    ASSERT_NO_FATAL_FAILURE(StartHostedDoubles());
    LocalAnswer(Next("hello"), HelloAnswer());
  }

  void PlatformTimeout()
  {
    ASSERT_NO_FATAL_FAILURE(StartSingles());
    Next("playerSeat");
    ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckPlatformTimeout(Command(4, "expire")));
    ASSERT_TRUE(Saw("orca room failed expire timeout"));
    Online::RequestRoomSwitch(Command(4, "second"));
    ASSERT_NO_FATAL_FAILURE(Omc::Test::PumpRoomSwitch(4));
    Refuse(Next("hello"), "notAvailable");
    ASSERT_TRUE(Saw("orca room failed second refused"));
    ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckFailedRoomSwitch(2));
    EXPECT_EQ(s_lines.find("orca room failed expire"), s_lines.rfind("orca room failed expire"));
    EXPECT_FALSE(s_lines.contains("orca room switched"));
  }

  void SwitchWithClosingSocket(bool silent)
  {
    s_direct = true;
    AppChannel channel;
    ASSERT_TRUE(channel.Ready());
    ASSERT_NO_FATAL_FAILURE(StartSingles());
    const auto prepared = Next("playerSeat");
    LocalAnswer(prepared, SeatFor(prepared, players[0]).serialize());
    Online::RequestJoin("oldone");
    LocalAnswer(Next("mpTicket"), R"({"ticket":"e30.fake","room":"oldone"})");
    const auto ask = Next("playerSeat");
    LocalAnswer(ask, SeatFor(ask, players[0]).serialize());
    LocalAnswer(Next("netOpen"), R"({"conn":1})");
    WelcomePeer(1);
    const auto attach = Until("directAttach", 2s);
    ASSERT_FALSE(attach.empty());
    for (const auto& request : attach)
      LocalAnswer(request, request == attach.back() ? channel.Attach() : "{}");
    const auto opening = Until("directOpen", 2s);
    ASSERT_FALSE(opening.empty());
    for (const auto& request : opening)
      if (request != opening.back())
        LocalAnswer(request, "{}");
    const auto& open = opening.back();
    ASSERT_EQ(open.get("conn"), Json(1.));
    Online::RequestRoomSwitch(Command(4, "newone"));
    ASSERT_NO_FATAL_FAILURE(Omc::Test::PumpRoomSwitch(4));
    const auto closing = UntilClose(2s);
    ASSERT_TRUE(SaysLeave(closing));
    for (const auto& request : closing)
      if (request != closing.back())
        LocalAnswer(request, "{}");
    ASSERT_EQ(closing.back().get("conn"), Json(1.));
    const auto discarded = YG::DiscardedRoomCallsForTests();
    LocalAnswer(open, R"({"link":7})");
    const auto close_link = Next("directClose");
    EXPECT_EQ(close_link.get("link"), Json(7.));
    LocalAnswer(close_link, "{}");
    // Even the same-room obsolete-id fallback closes links. Verify this answer did not
    // reach that handler at all.
    EXPECT_EQ(YG::DiscardedRoomCallsForTests(), discarded + 1);
    EXPECT_TRUE(YG::Take().empty());
    if (silent)
    {
      YG::AdvanceRoomTimeForTests(16s);
      ASSERT_TRUE(Saw("orca room failed newone timeout"));
      ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckFailedRoomSwitch(2));
    }
    else
    {
      Refuse(closing.back(), "busy");
      const auto retry = Next("netClose");
      ASSERT_EQ(retry.get("conn"), Json(1.));
      ASSERT_NE(retry.get("id"), closing.back().get("id"));
      LocalAnswer(retry, "{}");
      {
        std::unique_lock lock(s_mutex);
        EXPECT_FALSE(s_ready.wait_for(lock, 50ms, [] { return !s_requests.empty(); }));
      }
      Online::RequestLeave();
      ASSERT_TRUE(Saw("orca room failed newone refused"));
      ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckFailedRoomSwitch(2));
      LocalSend(R"(yg {"push":{"type":"net","conn":1,"event":"close","code":1000}})");
    }
    Online::RequestRoomSwitch(Command(2, "second"));
    ASSERT_NO_FATAL_FAILURE(Omc::Test::PumpRoomSwitch(2));
    LocalAnswer(Next("hello"), HelloAnswer());
    LocalAnswer(Next("mpTicket"), R"({"ticket":"e30.fake","room":"second"})");
    const auto seat = Next("playerSeat");
    LocalAnswer(seat, SeatFor(seat, players[0]).serialize());
    LocalAnswer(Next("netOpen"), R"({"conn":2})");
    LocalSend(R"(yg {"push":{"type":"net","conn":2,"event":"open"}})");
    if (silent)
    {
      LocalAnswer(closing.back(), "{}");
      LocalSend(R"(yg {"push":{"type":"net","conn":1,"event":"close","code":1000}})");
    }
    Frame(2, R"({"t":"welcome","me":"0","host":"0","players":[{"id":"0"}],)"
             R"("room":{"code":"second","size":2}})");
    EXPECT_TRUE(Saw("orca room switched 2 second"));
    EXPECT_TRUE(YG::Take().empty());
  }

  enum class SwitchRun
  {
    QuitOpening,
    QuitWelcomed,
    Trips,
    GuestTrips,
    Refusals,
    Stages,
    Handoffs
  };

  void SwitchRooms(SwitchRun run)
  {
    using namespace OmcMeshTests;
    Doubles();
    auto& broker = decl.get<picojson::object>();
    broker["orca_build"] = Json(picojson::object{
        {"version", Json(std::string(Orca::Mod::EngineVersion()))},
        {"commit", Json(Common::GetScmRevGitStr())}});
    ASSERT_NO_FATAL_FAILURE(StartSingles());
    const auto old_seat = Next("playerSeat");
    // The old room's pending ticket must not open a socket, even if it answers successfully.
    Online::RequestJoin("oldone");
    const auto old_ticket = Next("mpTicket");
    const bool guest = run == SwitchRun::GuestTrips || run == SwitchRun::Handoffs;
    int open = 0;
    int closed = 0;
    const auto drain = [&](bool mesh) {
      const auto requests = UntilClose(2s);
      ASSERT_TRUE(SaysLeave(requests));
      bool emptied = false;
      bool asked_for_code = false;
      for (const auto& request : requests)
      {
        if (request.get("type") == Json("netSend"))
        {
          const auto frame = Parse(request.get("data").to_str());
          if (frame.get("t") == Json("msg") && frame.get("d").get("k") == Json("want"))
            asked_for_code = true;  // Only OMC0 player 1 asks the host for a code.
        }
        if (request.get("type") == Json("mpRoom"))
        {
          EXPECT_TRUE(request.get("host").is<picojson::null>());
          emptied = true;
        }
        LocalAnswer(request, "null");
      }
      EXPECT_EQ(emptied, mesh);
      EXPECT_EQ(asked_for_code, guest && !mesh);
      ASSERT_EQ(requests.back().get("conn"), Json(double(++closed)));
      // The desktop acknowledges netClose first. Its normal net close event frees the SDK slot.
      LocalSend(R"(yg {"push":{"type":"net","conn":)" + std::to_string(closed) +
                R"(,"event":"close","code":1000}})");
    };
    if (run == SwitchRun::Stages)
    {
      using Omc::Test::SwitchStage;
      for (auto stage : {SwitchStage::Results, SwitchStage::Characters, SwitchStage::Ready})
      {
        const auto code = "cancel" + std::to_string(static_cast<int>(stage));
        Json receipt;
        if (stage == SwitchStage::Ready)
        {
          YG::SendResult(std::array<u8, 3>{1, 2, 3});
          receipt = Next("matchReceipt");
        }
        Online::RequestRoomSwitch(Command(4, code));
        ASSERT_NO_FATAL_FAILURE(Omc::Test::PumpRoomSwitch(4, stage));
        Online::RequestLeave();
        ASSERT_TRUE(Saw("orca room failed " + code + " refused"));
        ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckFailedRoomSwitch(2, stage == SwitchStage::Results));
        if (stage == SwitchStage::Ready)
          LocalAnswer(receipt, "{}");
      }
    }
    // Ten full trips. Each switch uses the normal finder, SDK bridge, guest and SI timer.
    const int turns = run == SwitchRun::Trips || run == SwitchRun::GuestTrips ? 20 : 2;
    for (int turn = 0; turn < turns; ++turn)
    {
      SCOPED_TRACE(turn);
      const bool mesh = turn % 2 == 0;
      const unsigned count = mesh ? 4 : 2;
      const std::string code = "room" + std::to_string(10 + turn);
      const std::string name = std::to_string(count) + " " + code;
      // A receipt from the last attempt still awaits its reply when this seat switches.
      Json receipt;
      if (turn == 1)
      {
        YG::SendResult(std::array<u8, 3>{1, 2, 3});
        receipt = Next("matchReceipt");
      }
      Online::SetChosenDelay(6);
      Online::RequestRoomSwitch(Command(count, code));
      EXPECT_FALSE(Online::ChosenDelay());
      ASSERT_TRUE(Saw("orca room switching " + name));
      Online::RequestRoomSwitch(Command(count, "second"));
      ASSERT_TRUE(Saw("orca room failed second busy"));
      ASSERT_NO_FATAL_FAILURE(Omc::Test::PumpRoomSwitch(count));
      if (turn)
        ASSERT_NO_FATAL_FAILURE(drain(!mesh));
      ASSERT_EQ(open, closed);
      if (turn == 1)
      {
        {
          std::unique_lock lock(s_mutex);
          EXPECT_FALSE(s_ready.wait_for(lock, 50ms, [] { return !s_requests.empty(); }));
        }
        LocalAnswer(receipt, "{}");
      }
      const auto hello = Next("hello");
      const int discarded = YG::DiscardedRoomCallsForTests();
      if (!turn)
      {
        LocalAnswer(old_seat, SeatFor(old_seat, players[0]).serialize());
        LocalAnswer(old_ticket, R"({"ticket":"e30.fake","room":"oldone"})");
      }
      broker["room"] = Json(code);
      LocalAnswer(hello, mesh ? R"({"netBroker":{"version":1},"omc1":)" + decl.serialize() + "}" :
                                HelloAnswer());
      const auto delegate = [&] {
        const auto ask = Next("playerSeat");
        EXPECT_EQ(ask.get("profile"), Json(OMC_BPP0_PROFILE));
        LocalAnswer(ask, SeatFor(ask, players[0]).serialize());
      };
      if (mesh)
        delegate();
      const auto ticket = Next("mpTicket");
      if (!turn)
        EXPECT_EQ(YG::DiscardedRoomCallsForTests(), discarded + 2);
      ASSERT_EQ(ticket.get("room"), Json(code));
      EXPECT_EQ(ticket.get("players"), Json(double(count)));
      EXPECT_EQ(ticket.get("lobby").get("compatibility"),
                Json(mesh ? DOUBLES_POOL : "omc-0:pplus"));
      EXPECT_EQ(ticket.get("mode"), Json(mesh ? "2v2" : "unranked"));
      if (run == SwitchRun::Refusals)
      {
        Refuse(ticket, "notAvailable");
        ASSERT_TRUE(Saw("orca room failed " + code + " refused"));
        ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckFailedRoomSwitch(2));
        EXPECT_TRUE(YG::Take().empty());
        Online::RequestRoomSwitch(Command(2, "expire"));
        ASSERT_NO_FATAL_FAILURE(Omc::Test::PumpRoomSwitch(2));
        const auto late = Next("hello");
        YG::AdvanceRoomTimeForTests(16s);
        ASSERT_TRUE(Saw("orca room failed expire timeout"));
        ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckFailedRoomSwitch(2));
        EXPECT_TRUE(Omc::Match::Active()->Offline());
        LocalAnswer(late, HelloAnswer());
        Online::RequestRoomSwitch(Command(4, "noseat"));
        ASSERT_NO_FATAL_FAILURE(Omc::Test::PumpRoomSwitch(4));
        broker["room"] = Json("noseat");
        LocalAnswer(Next("hello"), R"({"netBroker":{"version":1},"omc1":)" + decl.serialize() + "}");
        Refuse(Next("playerSeat"), "notAvailable");
        ASSERT_TRUE(Saw("orca room failed noseat refused"));
        EXPECT_EQ(YG::LastRoomFailureForTests(), "seat: playerSeat refused");
        ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckFailedRoomSwitch(2));
        // A running Orca can't switch into another build's room either.
        Online::RequestRoomSwitch(Command(4, "build1"));
        ASSERT_NO_FATAL_FAILURE(Omc::Test::PumpRoomSwitch(4));
        broker["room"] = Json("build1");
        auto other = decl;
        OtherBuild(other, "commit");
        LocalAnswer(Next("hello"), R"({"netBroker":{"version":1},"omc1":)" + other.serialize() + "}");
        ASSERT_TRUE(Saw("orca room failed build1 refused"));
        EXPECT_EQ(YG::LastRoomFailureForTests(), OTHER_BUILD);
        ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckFailedRoomSwitch(2));
        Online::RequestRoomSwitch(Command(4, "wrong1"));
        ASSERT_NO_FATAL_FAILURE(Omc::Test::PumpRoomSwitch(4));
        broker["room"] = Json("wrong1");
        LocalAnswer(Next("hello"), R"({"netBroker":{"version":1},"omc1":)" + decl.serialize() + "}");
        delegate();
        LocalAnswer(Next("mpTicket"), R"({"ticket":"e30.fake","room":"wrong1"})");
        LocalAnswer(Next("netOpen"), R"({"conn":1})");
        LocalSend(R"(yg {"push":{"type":"net","conn":1,"event":"open"}})");
        Frame(1, R"({"t":"welcome","me":"0","host":"1","players":[{"id":"0"}],"revision":1,)"
                 R"("room":{"code":"wrong1","mode":"2v2","queue":"private","slug":"pplus","size":4}})");
        ASSERT_TRUE(Saw("orca room failed wrong1 refused"));
        EXPECT_EQ(YG::LastRoomFailureForTests(), "host not in players");
        ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckFailedRoomSwitch(2));
        ASSERT_NO_FATAL_FAILURE(drain(false));
        EXPECT_TRUE(YG::Take().empty());
        Online::RequestRoomSwitch(Command(2, "absent"));
        ASSERT_NO_FATAL_FAILURE(Omc::Test::PumpRoomSwitch(2));
        LocalAnswer(Next("hello"), HelloAnswer());
        LocalAnswer(Next("mpTicket"), R"({"ticket":"e30.fake","room":"absent"})");
        delegate();
        LocalAnswer(Next("netOpen"), R"({"conn":2})");
        LocalSend(R"(yg {"push":{"type":"net","conn":2,"event":"open"}})");
        Frame(2, R"({"t":"welcome","me":"1","host":"0","players":[{"id":"0"}],)"
                 R"("room":{"code":"absent","size":2}})");
        ASSERT_TRUE(Saw("orca room failed absent refused"));
        EXPECT_EQ(YG::LastRoomFailureForTests(), "me not in players");
        ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckFailedRoomSwitch(2));
        ASSERT_NO_FATAL_FAILURE(drain(false));
        EXPECT_TRUE(YG::Take().empty());
        Online::RequestRoomSwitch("2 broken pool=omc-0:pplus mode=1v1");
        ASSERT_NO_FATAL_FAILURE(Omc::Test::PumpRoomSwitch(2));
        ASSERT_TRUE(Saw("orca room failed broken refused"));
        EXPECT_EQ(YG::LastRoomFailureForTests(), "invalid room declaration");
        ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckFailedRoomSwitch(2));
        Online::RequestRoomSwitch(Command(2, "files1"));
        ASSERT_NO_FATAL_FAILURE(Omc::Test::PumpRoomSwitch(2));
        LocalAnswer(Next("hello"), HelloAnswer());
        LocalAnswer(Next("mpTicket"), R"({"ticket":"e30.fake","room":"files1","omcProfile":"other"})");
        ASSERT_TRUE(Saw("orca room failed files1 unsupported"));
        EXPECT_EQ(YG::LastRoomFailureForTests(), "ticket profile differs");
        ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckFailedRoomSwitch(2));
        Omc::Test::LoseHostedGuest();
        Online::RequestRoomSwitch(Command(4, "guest1"));
        EXPECT_TRUE(Saw("orca room failed guest1 guest"));
        EXPECT_FALSE(Online::RoomSwitchPending());
        return;
      }
      LocalAnswer(ticket, R"({"ticket":"e30.fake","room":)" + Json(code).serialize() + "}");
      if (!mesh)
        delegate();
      const int conn = ++open;
      const auto number = std::to_string(conn);
      LocalAnswer(Next("netOpen"), R"({"conn":)" + number + "}");
      LocalSend(R"(yg {"push":{"type":"net","conn":)" + number + R"(,"event":"open"}})");
      ASSERT_TRUE(Online::RoomSwitchPending());  // No success at mint or netOpen.
      if (run == SwitchRun::QuitOpening)
      {
        s_farewell = Farewell::Prompt;
        StopHosted();
        EXPECT_FALSE(Online::RoomSwitchPending());
        EXPECT_TRUE(Saw("orca room failed " + code + " refused"));
        const auto lines = TakeFarewell();
        EXPECT_TRUE(std::ranges::any_of(lines, [conn](const FarewellLine& line) {
          return line.request.get("type") == Json("netClose") &&
                 line.request.get("conn") == Json(double(conn));
        }));
        return;
      }
      auto welcome = Parse(R"({"t":"welcome","me":"0","host":"0","players":[{"id":"0"}],)"
                           R"("participants":[{"id":"0","connectionId":"0","port":0,"team":0,)"
                           R"("slot":0,"localIndex":0}],"lifecycle":"game","playing":false,)"
                           R"("matchId":null,"revision":1,"full":false,"room":{"queue":"private",)"
                           R"("slug":"pplus","omc":{"v":1}}})");
      if (guest)
      {
        welcome.get("me") = Json("1");
        welcome.get("players").get<picojson::array>().push_back(Parse(R"({"id":"1"})"));
        welcome.get("participants").get<picojson::array>().push_back(Parse(
            R"({"id":"1","connectionId":"1","port":1,"team":0,"slot":1,"localIndex":0})"));
      }
      auto& room = welcome.get("room").get<picojson::object>();
      room["code"] = Json(code);
      room["size"] = Json(double(count));
      room["mode"] = ticket.get("mode");
      room["lobby"] = ticket.get("lobby");
      Frame(conn, welcome.serialize());
      ASSERT_TRUE(Saw("orca room switched " + name));
      if (mesh)
      {
        const auto report = Next("mpRoom");
        EXPECT_EQ(report.get("code"), Json(code));
        EXPECT_EQ(report.get("host"), Json("0"));
        EXPECT_EQ(report.get("me"), welcome.get("me"));
        LocalAnswer(report, "{}");
      }
      if (run == SwitchRun::QuitWelcomed)
      {
        // The finder has welcomed the new room. No CPU boundary has adopted its path yet.
        s_farewell = Farewell::Prompt;
        StopHosted();
        const auto lines = TakeFarewell();
        const auto leave = std::ranges::find_if(lines, [](const FarewellLine& line) {
          return line.request.get("type") == Json("netSend") &&
                 line.request.get("data") == Json(LEAVE);
        });
        ASSERT_NE(leave, lines.end());
        EXPECT_EQ(leave->request.get("conn"), Json(double(conn)));
        EXPECT_TRUE(std::ranges::any_of(leave, lines.end(), [conn](const FarewellLine& line) {
          return line.request.get("type") == Json("netClose") &&
                 line.request.get("conn") == Json(double(conn));
        }));
        return;
      }
      // The line comes a moment before the flag.
      for (int i = 0; i < 2000 && Online::RoomSwitchPending(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckSwitchedSession(count, guest));
      if (run == SwitchRun::Stages)
      {
        ASSERT_TRUE(mesh);
        Online::RequestRoomSwitch(Command(2, "unplug"));
        ASSERT_NO_FATAL_FAILURE(Omc::Test::PumpRoomSwitch(2, Omc::Test::SwitchStage::Unplugged));
        ASSERT_NO_FATAL_FAILURE(drain(true));
        Online::RequestLeave();
        ASSERT_TRUE(Saw("orca room failed unplug refused"));
        ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckFailedRoomSwitch(4));
        // After unplug has completed, refusal of the new socket still has to reattach.
        Online::RequestRoomSwitch(Command(2, "socket"));
        ASSERT_NO_FATAL_FAILURE(Omc::Test::PumpRoomSwitch(2));
        LocalAnswer(Next("hello"), HelloAnswer());
        LocalAnswer(Next("mpTicket"), R"({"ticket":"e30.fake","room":"socket"})");
        delegate();
        Refuse(Next("netOpen"), "notAvailable");
        ASSERT_TRUE(Saw("orca room failed socket refused"));
        ASSERT_NO_FATAL_FAILURE(Omc::Test::CheckFailedRoomSwitch(4));
        return;
      }
      if (!mesh && !guest)
        ASSERT_TRUE(Saw("orca room failed busy12 busy"));
      EXPECT_TRUE(YG::Take().empty());
      EXPECT_EQ(Omc::EnvVar("ORCA_ROOM"), "oldone");
    }
    YG::Leave("test done");
    ASSERT_NO_FATAL_FAILURE(drain(false));
    EXPECT_EQ(open, closed);
    EXPECT_TRUE(Omc::Match::Active()->Offline());
    EXPECT_FALSE(Online::RoomSwitchPending());
  }

  void PrivateRoom(const std::string& owners, Run run, const char* option = "",
                   const char* override_value = "")
  {
    using namespace OmcMeshTests;
    const auto version = std::string(Orca::Mod::EngineVersion());
    const int seats = std::ranges::count(owners, '0');
    Private(version, Common::GetScmRevGitStr(), seats, seats);
    const bool hosted = run >= Run::Hosted;
    const std::string_view variant(option);
    // Long enough that only a report of this attempt (the CPU's own, or a drop of the match it
    // never took) or a new room can release the held room before a test ends.
    // A run that plays to its result with vouchers attached.
    const bool vouched = run == Run::HostedVouchers || run == Run::HostedTeamStocks;
    if ((run == Run::HostedPeerVoid && variant != "silent") || vouched ||
        run == Run::HostedQueuedStop || run == Run::HostedNoFingerprint ||
        run == Run::HostedNextMatch || run == Run::HostedMidMatchRevision ||
        run == Run::HostedResultsVoid || run == Run::HostedRepeatVoid ||
        run == Run::HostedLeaverVoid || run == Run::HostedQuitOwed)
      YG::SetReportWaitForTests(30s);
    if (hosted)
    {
      for (auto& session : sessions)
        ASSERT_EQ(omc_key_new(&session), 0);
      u8 hash[32];
      omc_sha256(issuer.id, sizeof(issuer.id), hash);
      decl.get<picojson::object>()["keyId"] = Json(Hex({hash, 8}));
      decl.get<picojson::object>()["orca_branch"] = Json("30000000-0000-4000-8000-000000000000");
      decl.get<picojson::object>()["mode"] = Json("2v2");
      if (owners == "1203")
        decl.get<picojson::object>()["teams"] = Parse("[0,0,1,1]");
      decl.get<picojson::object>()["lobby"].get<picojson::object>()["compatibility"] =
          Json(DOUBLES_POOL);
      pool = MeshPool::Read(decl, DOUBLES_POOL);
      ASSERT_TRUE(pool);
      // Under the pinned issuerName and keyId (or not: `variant`).
      if (vouched)
        ASSERT_NO_FATAL_FAILURE(Vouch(variant));
    }
    const bool early = run == Run::HostedEarlyOffer || run == Run::HostedEarlyTimeout ||
                       run == Run::HostedEarlyRefusal;
    const bool changed = run == Run::HostedIssuerChange || run == Run::HostedTeamChange;
    const bool generic = early || changed || run == Run::HostedLaunchOnly ||
                         run == Run::HostedNoAuthority || run == Run::HostedInvalidCounts ||
                         run == Run::HostedGenericInvalid;
    const bool guest = run == Run::HostedGuest || run == Run::HostedGuestRewelcome || early;
    const u8 finder = guest ? 1 : 0;
    const auto my_port = owners.find(char('0' + finder));
    if (hosted)
    {
      LaunchDoubles();
      ASSERT_EQ(Omc::SelectLivePath(false), Omc::LivePath::HostedMesh);
      if (run == Run::HostedMismatch || run == Run::HostedGenericInvalid)
      {
        SetOption(option, override_value);
      }
      if (run == Run::HostedReplace)
      {
        Bridge::SetWriter(nullptr);
        ASSERT_TRUE(Omc::Match::Active()->HasMenu());
        ASSERT_FALSE(YG::Started());
      }
      auto broker = decl;
      if (run == Run::HostedMissingRoom)
      {
        SetOption("ORCA_ROOM", "");
        SetOption("OMC_ROOM", "abcdef");  // Neither the direct handoff nor hello can reserve C.
      }
      if (guest)
        SetOption("ORCA_JOIN", "1");
      if (run == Run::HostedMalformed)
        broker.get<picojson::object>().erase("issuer");
      if (run == Run::HostedOtherBuild)
        OtherBuild(broker, option);
      if (run == Run::HostedInvalidCounts)
        SetOption("OMC_MIN", "3");
      ASSERT_NO_FATAL_FAILURE(StartHostedDoubles());
      LocalAnswer(Next("hello"), generic ? R"({"app":true,"netBroker":{"version":1}})" :
          R"({"app":true,"signedIn":true,"netBroker":{"version":1},"omc1":)" +
          broker.serialize() + "}");
      if (run == Run::HostedMissingRoom)
      {
        const auto failure = TerminalOrMatch();
        ASSERT_EQ(failure.kind, YG::News::Kind::Failed);
        EXPECT_TRUE(failure.text.contains("ORCA_ROOM"));
        std::lock_guard lock(s_mutex);
        EXPECT_TRUE(s_requests.empty());
        return;
      }
      if (run == Run::HostedMismatch || run == Run::HostedMalformed ||
          run == Run::HostedInvalidCounts || run == Run::HostedGenericInvalid ||
          run == Run::HostedOtherBuild)
      {
        const std::string_view field(option);
        ExpectHostedFailure(field == "ORCA_ROOM" ? override_value : "abcdef");
        if (run == Run::HostedOtherBuild && field == "commit")
          EXPECT_EQ(YG::LastRoomFailureForTests(), OTHER_BUILD);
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
    ASSERT_EQ(ask.get("localPlayers"), Json(double(seats)));
    ASSERT_EQ(ask.get("profile"), Json(OMC_BPP0_PROFILE));
    if (hosted)
      ASSERT_EQ(ask.get("ask_sign_in"), Json(false));
    const auto key = ask.get("session").to_str();
    u8 session_key[32];
    ASSERT_EQ(key.size(), 64u);
    for (int i = 0; i < 32; ++i)
    {
      const auto at = key.data() + 2 * i;
      ASSERT_EQ(std::from_chars(at, at + 2, session_key[i], 16).ptr, at + 2);
    }
    picojson::array signed_seats;
    // A delegation with 90 s left: valid, but under the commit wait + 60 s a vote needs.
    const bool short_seat = variant == "shortSeat" || variant == "shortRefresh";
    for (size_t port = 0; port < owners.size(); ++port)
    {
      if (owners[port] != '0' + finder)
        continue;
      omc_seat seat{};
      ASSERT_EQ(omc_seat_sign(&seat, &players[port], OMC_BPP0_PROFILE, session_key,
                              static_cast<u8>(signed_seats.size()),
                              std::time(nullptr) + (short_seat ? 90 : 3600)), 0);
      signed_seats.emplace_back(picojson::object{{"player", Json(Hex(seat.player))},
          {"delegation", Json(Hex(seat.delegation))}, {"notAfter", Json(double(seat.not_after))}});
      if (!vouchers[port].empty())
        signed_seats.back().get<picojson::object>()["voucher"] = Json(Hex(vouchers[port]));
    }
    if (hosted)
    {
      sessions[finder] = {};  // The room sees only the finder's public key.
      std::ranges::copy(session_key, sessions[finder].id);
    }
    LocalAnswer(ask, hosted ? signed_seats.front().serialize() :
                            Json(picojson::object{{"seats", Json(signed_seats)}}).serialize());
    auto mint = Next("mpTicket");
    int conn = 1;
    const auto code = mint.get("room").to_str();
    ASSERT_EQ(code, "abcdef");
    for (const auto& [field, value] : pool->launch)
    {
      if (generic && field == "orca_branch")
        EXPECT_FALSE(mint.contains(field));
      else
        ASSERT_EQ(mint.get(field), value) << field;
    }
    // w5x4d: this seat's clock runs behind the room's, so the room's offer time + OFFER_LIFETIME
    // is beyond this PC's now + OFFER_LIFETIME. Field: 1-2 s; 5 s keeps it independent of how
    // long this test takes between here and the offer.
    if (variant == "behind")
      deadline = std::time(nullptr) + OFFER_LIFETIME + 5;
    const auto local = Check(owners, "", finder);
    ASSERT_TRUE(local);
    auto grant = wire_grant;
    if (owners == "1203")
    {
      const Json expected("6a71a9dd0130b2790fe41a3b023fff79249480b0fffe4df39c4f83b3f5a97bae");
      EXPECT_EQ(Parse(offer).get("rosterDigest"), expected);
      EXPECT_EQ(Parse(offer).get("rosterHash"), expected);
    }
    const auto encoded = Orca::Net::EncodeInlineKeyframe(Bytes(offer.begin(), offer.end()));
    const auto n = local->Lineup().PeerCount();
    ASSERT_EQ(mint.get("omc_session").to_str(), key);
    ASSERT_EQ(mint.get("omc_player").to_str(), Hex(players[my_port].id));
    ASSERT_EQ(mint.get("omc_fingerprint").to_str(), std::string(64, '0'));
    auto offer_message = [&](const Json& g) {
      return Json(picojson::object{{"t", Json("omc1-offer")}, {"revision", g.get("revision")},
                                   {"claim", g.get("claim")}, {"offer", g.get("offer")}});
    };
    const auto offer_frame = hosted ? offer_message(grant).serialize() :
        R"({"t":"omc1-offer","revision":7,"claim":"fixture-7","offer":)" + Json(encoded).serialize() + "}";
    Json welcome = Parse(R"({"t":"welcome","room":{"omc":{"fps":150}},"me":"0","host":"0"})");
    picojson::array roster, ids;
    for (const auto& id : local->Ids())
    {
      roster.emplace_back(picojson::object{{"id", Json(id)}});
      ids.emplace_back(id);
    }
    welcome.get<picojson::object>()["players"] = Json(roster);
    auto& room = welcome.get("room").get<picojson::object>();
    room["code"] = run == Run::HostedWrongWelcome ? Json("wrong1") : Json(code);
    room["mode"] = mint.get("mode");
    room["queue"] = Json("private");
    welcome.get<picojson::object>()["participants"] =
        Parse(R"([{"id":"first","connectionId":"0","slot":0,"localIndex":0}])");
    welcome.get<picojson::object>()["revision"] = Json(7.);
    picojson::array seats_by_port;
    if (hosted)
    {
      auto& state = welcome.get<picojson::object>();
      state["me"] = Json(std::to_string(finder));
      state["lifecycle"] = Json("game");
      state["full"] = Json(true);
      state["playing"] = Json(false);
      state["matchId"] = Json();
      state["ready"] = Json(picojson::array{});
      room["slug"] = mint.get("slug");
      room["size"] = Json(4.);
      room["lobby"] = mint.get("lobby");
      room["lobby"].get<picojson::object>()["compatibility"] = Parse(offer).get("compatibility");
      for (int port = 0; port < 4; ++port)
      {
        const auto id = ids[owners[port] - '0'];
        seats_by_port.emplace_back(picojson::object{{"id", id}, {"connectionId", id},
            {"localIndex", Json(0.)}, {"slot", Json(double(port))}, {"port", Json(double(port))},
            {"team", Json(double(pool->teams[port]))}});
      }
      state["participants"] = Json(seats_by_port);
    }
    auto lobby = [&](int revision, picojson::array ready) {
      auto snapshot = welcome.get<picojson::object>();
      snapshot.erase("me");
      snapshot.erase("room");
      snapshot["t"] = Json("lobby");
      snapshot["revision"] = Json(double(revision));
      snapshot["size"] = Json(4.);
      snapshot["ready"] = Json(std::move(ready));
      return Json(snapshot);
    };
    auto request_offer = [&](int revision) {
      auto request = Next("netSend");
      EXPECT_EQ(Parse(request.get("data").to_str()), Json(picojson::object{
          {"t", Json("omc1-offer")}, {"revision", Json(double(revision))}}));
      LocalAnswer(request, "null");
    };
    auto connect = [&](const Json& ticket) {
      LocalAnswer(ticket, R"({"ticket":"e30.fake","room":)" + Json(code).serialize() + "}");
      const auto open = Next("netOpen");
      EXPECT_FALSE(open.contains("accept"));
      EXPECT_FALSE(open.contains("room"));
      LocalAnswer(open, R"({"conn":)" + std::to_string(conn) + "}");
      LocalSend(R"(yg {"push":{"type":"net","conn":)" + std::to_string(conn) + R"(,"event":"open"}})");
      Frame(conn, welcome.serialize());
    };
    if (hosted && !guest)
    {
      welcome.get<picojson::object>()["players"] = Json(picojson::array{roster.front()});
      welcome.get<picojson::object>()["participants"] = Json(picojson::array{seats_by_port[my_port]});
      welcome.get<picojson::object>()["full"] = Json(false);
    }
    ASSERT_NO_FATAL_FAILURE(connect(mint));
    if (run == Run::HostedWrongWelcome)
    {
      ExpectHostedFailure(code);
      EXPECT_EQ(Parse(Next("netSend").get("data").to_str()).get("t"), Json("leave"));
      Next("netClose");
      return;
    }
    if (hosted)
    {
      const auto report = Next("mpRoom");
      ASSERT_EQ(report.get("code"), Json(code));
      EXPECT_EQ(report.get("lifecycle"), Json("game"));
      EXPECT_EQ(report.get("queue"), Json("private"));
      EXPECT_EQ(report.get("mode"), Json("2v2"));
      EXPECT_EQ(report.get("size"), Json(4.));
      EXPECT_EQ(report.get("doubles"), Json(true));
      EXPECT_EQ(report.get("ready"), Json(false));
      EXPECT_EQ(report.get("readyIds"), Json(picojson::array{}));
      ASSERT_TRUE(report.contains("matchId"));
      EXPECT_TRUE(report.get("matchId").is<picojson::null>());
      EXPECT_EQ(report.get("lobby"), mint.get("lobby"));
      EXPECT_EQ(report.get("me"), Json(std::to_string(finder)));
      EXPECT_EQ(report.get("host"), welcome.get("host"));
      EXPECT_EQ(report.get("revision"), Json(7.));
      EXPECT_EQ(report.get("players"), welcome.get("players"));
      EXPECT_EQ(report.get("participants"), welcome.get("participants"));
      EXPECT_FALSE(report.contains("ticket"));
      LocalAnswer(report, "{}");
      Json refresh;
      const auto declared = R"({"netBroker":{"version":1},"omc1":)" + decl.serialize() + "}";
      if (generic)
      {
        refresh = Next("hello");
        if (changed)
        {
          auto first = decl;
          if (run == Run::HostedIssuerChange)
          {
            u8 hash[32];
            omc_sha256(players[1].id, 32, hash);
            first.get<picojson::object>()["issuer"] = Json(Hex(players[1].id));
            first.get<picojson::object>()["keyId"] = Json(Hex({hash, 8}));
          }
          else
            first.get<picojson::object>()["teams"] = Parse("[0,0,1,1]");
          LocalAnswer(refresh, R"({"netBroker":{"version":1},"omc1":)" + first.serialize() + "}");
          // A repeated hello must neither reopen the room nor replace the first pin.
          YG::FlushLeave(std::chrono::steady_clock::now() + 1s);
          YG::RepeatHelloForTests();
          LocalAnswer(Next("hello"), declared);
        }
        else if (run == Run::HostedNoAuthority && !variant.empty())
        {
          auto other = decl;
          OtherBuild(other, variant);
          LocalAnswer(refresh, R"({"netBroker":{"version":1},"omc1":)" + other.serialize() + "}");
        }
        else if (!early)
          LocalAnswer(refresh, run == Run::HostedNoAuthority ? R"({"netBroker":{"version":1}})" :
                                                             declared);
      }
      if (run == Run::HostedNoAuthority)
      {
        ExpectHostedFailure(code);
        EXPECT_EQ(Parse(Next("netSend").get("data").to_str()).get("t"), Json("leave"));
        return;
      }
      // The owner can sit alone beyond the queue timeout. Wait for Update to
      // process the elapsed time before sending anything else.
      YG::AdvanceRoomTimeForTests(75s);
      YG::FlushLeave(std::chrono::steady_clock::now() + 1s);
      ASSERT_TRUE(Omc::Test::PumpHostedLive().empty());
      ASSERT_TRUE(Omc::Match::Active()->Offline());
      if (run == Run::HostedRoomEnded)
      {
        const bool kicked = variant == "kicked";
        Json end(picojson::object{{"t", Json(kicked ? "kicked" : "roomClosed")},
                                  {"reason", Json(std::string(variant))}});
        Frame(conn, end.serialize());  // No socket close from Rooms.
        const auto failure = NewsOf(YG::News::Kind::Failed);
        ASSERT_TRUE(failure);
        EXPECT_TRUE(failure->room.empty());
        EXPECT_EQ(failure->text, kicked ? "The host removed you from this room." :
                                          "The room was closed.");
        LocalAnswer(Next("netClose"), "{}");
        const auto ended = Next("mpRoom");
        EXPECT_TRUE(ended.get("host").is<picojson::null>());
        LocalAnswer(ended, "{}");
        LocalSend(R"(yg {"push":{"type":"net","conn":1,"event":"close","code":4012}})");
        ASSERT_NO_FATAL_FAILURE(AdvanceFinder(30s));
        std::lock_guard lock(s_mutex);
        EXPECT_TRUE(s_requests.empty());
        return;
      }
      if (run == Run::HostedReservedReconnect)
      {
        LocalSend(R"(yg {"push":{"type":"net","conn":1,"event":"close","code":1006}})");
        const auto renewal = Next("mpTicket");
        for (const auto& [field, value] : mint_payload)
          EXPECT_EQ(renewal.get(field), mint.get(field)) << field;
        ++conn;
        ASSERT_NO_FATAL_FAILURE(connect(renewal));
      }
      if (early)
      {
        Frame(conn, offer_frame);
        YG::FlushLeave(std::chrono::steady_clock::now() + 1s);
        YG::AdvanceRoomTimeForTests(45s);
        Frame(conn, offer_frame);
        YG::FlushLeave(std::chrono::steady_clock::now() + 1s);
        {
          std::lock_guard lock(s_mutex);
          ASSERT_TRUE(s_requests.empty());  // Neither ready nor leave before the refresh.
        }
        LocalAnswer(refresh, run == Run::HostedEarlyRefusal ? R"({"netBroker":{"version":1}})" :
                                                              declared);
      }
      if (run == Run::HostedCancel || run == Run::HostedStop || run == Run::HostedDelayedStop)
      {
        if (run == Run::HostedCancel)
        {
          Online::RequestLeave();
          ASSERT_TRUE(Omc::Test::PumpHostedLive().empty());
        }
        else
        {
          s_delay_terminal = run == Run::HostedDelayedStop;
          StopHosted();
          EXPECT_EQ(s_terminal_written.load(), s_delay_terminal.load());
        }
        const auto leave = Next("netSend");
        EXPECT_EQ(Parse(leave.get("data").to_str()).get("t"), Json("leave"));
        LocalAnswer(leave, "{}");
        const auto ended = Next("mpRoom");
        EXPECT_EQ(ended.get("code"), Json(code));
        EXPECT_EQ(ended.get("players"), Json(picojson::array{}));
        EXPECT_EQ(ended.get("participants"), Json(picojson::array{}));
        EXPECT_TRUE(ended.get("host").is<picojson::null>());
        EXPECT_EQ(ended.get("ready"), Json(false));
        EXPECT_EQ(ended.get("readyIds"), Json(picojson::array{}));
        EXPECT_TRUE(ended.get("matchId").is<picojson::null>());
        if (!s_delay_terminal)
          LocalAnswer(ended, "{}");
        Next("netClose");
        EXPECT_TRUE(YG::Take().empty());
        return;
      }
      if (!guest)
      {
        welcome.get<picojson::object>()["players"] = Json(roster);
        welcome.get<picojson::object>()["participants"] = Json(seats_by_port);
        welcome.get<picojson::object>()["full"] = Json(true);
        Frame(conn, lobby(7, {}).serialize());
        Frame(conn, lobby(7, {}).serialize());
        const auto joined = Next("mpRoom");
        EXPECT_EQ(joined.get("players"), Json(roster));
        LocalAnswer(joined, "{}");
        if (run != Run::HostedTeamChange)
          request_offer(7);
        if (run == Run::HostedRetry)
        {
          YG::AdvanceRoomTimeForTests(6s);
          request_offer(7);
        }
      }
    }
    if (run == Run::HostedLimit || run == Run::HostedOversize)
    {
      // These lengths have identical base64 sizes. Pad inside the JSON object.
      const size_t length = run == Run::HostedLimit ? 8192 : 8193;
      ASSERT_LT(offer.size(), length);
      auto payload = offer;
      payload.insert(payload.size() - 1, length - payload.size(), ' ');
      const auto padded = Base64(Bytes(payload.begin(), payload.end()));
      ASSERT_EQ(padded.size(), 10924u);
      auto frame = offer_message(grant);
      frame.get<picojson::object>()["offer"] = Json(padded);
      Frame(conn, frame.serialize());
      if (run == Run::HostedOversize)
      {
        ExpectHostedFailure(code);
        EXPECT_EQ(Parse(Next("netSend").get("data").to_str()).get("t"), Json("leave"));
      }
      else
      {
        const auto vote = Parse(Next("netSend").get("data").to_str());
        EXPECT_EQ(vote.get("t"), Json("ready"));
        EXPECT_EQ(vote.get("offer"), Json(padded));
      }
      return;
    }
    if (run == Run::HostedBadProjection)
    {
      auto fields = Parse(offer);
      const std::string_view field(option);
      if (field == "session")
        fields.get("peers").get(finder).get<picojson::object>()["session"] = Json(std::string(64, '0'));
      else if (field == "replay")
        fields.get("declaration").get<picojson::object>()["replay"] = Json(1.);
      else if (field == "deadline")
        fields.get<picojson::object>()["deadline"] = Json(1.);
      else if (field == "farDeadline")  // Beyond any clock skew: not the room's offer time + 6 h.
        fields.get<picojson::object>()["deadline"] =
            Json(double(std::time(nullptr) + OFFER_LIFETIME + CLOCK_SKEW + 60));
      else
        fields.get<picojson::object>()[option] = Json("wrong");
      const auto payload = fields.serialize();
      auto bad = offer_message(grant);
      bad.get<picojson::object>()["offer"] = Json(Base64(Bytes(payload.begin(), payload.end())));
      Frame(conn, bad.serialize());
      ExpectHostedFailure(code);
      EXPECT_EQ(Parse(Next("netSend").get("data").to_str()).get("t"), Json("leave"));
      // The line before "search ended" names the check that refused the offer.
      const std::string_view expected =
          field == "session"     ? "offer: this seat's session or player key" :
          field == "replay"      ? "offer: declaration policy, queue, friends or replay" :
          field == "code"        ? "offer: code is not the room" :
          field == "deadline"    ? "offer: deadline -" :
          field == "farDeadline" ? "offer: deadline +" :
                                   "offer: roster hash is not the live roster's";
      const std::string failure = YG::LastRoomFailureForTests();
      EXPECT_TRUE(failure.starts_with(expected)) << failure;
      return;
    }
    if (!early)
      Frame(conn, offer_frame);
    if (short_seat)
    {
      // No vote yet: the same session asks for its seat again, before anything is sent.
      const auto again = Next("playerSeat");
      EXPECT_EQ(again.get("session"), ask.get("session"));
      EXPECT_EQ(again.get("localPlayers"), Json(1.));
      omc_seat seat{};
      ASSERT_EQ(omc_seat_sign(&seat, &players[my_port], OMC_BPP0_PROFILE, session_key, 0,
                              std::time(nullptr) + (variant == "shortRefresh" ? 90 : 3600)), 0);
      auto& refreshed = signed_seats.front().get<picojson::object>();
      refreshed["delegation"] = Json(Hex(seat.delegation));
      refreshed["notAfter"] = Json(double(seat.not_after));
      LocalAnswer(again, signed_seats.front().serialize());
      if (variant == "shortRefresh")
      {
        // Asking again would only loop: the seat leaves before voting and says why.
        ExpectHostedFailure(code);
        EXPECT_EQ(Parse(Next("netSend").get("data").to_str()).get("t"), Json("leave"));
        const std::string failure = YG::LastRoomFailureForTests();
        EXPECT_TRUE(failure.starts_with("seat: the refreshed delegation ends +")) << failure;
        return;
      }
    }
    if (run == Run::HostedTeamChange || run == Run::HostedEarlyRefusal)
    {
      ExpectHostedFailure(code);
      EXPECT_EQ(Parse(Next("netSend").get("data").to_str()).get("t"), Json("leave"));
      return;
    }
    auto sent = Next("netSend");
    auto ready = Parse(sent.get("data").to_str());
    // A seat that leaves instead of voting says which check refused the offer.
    ASSERT_EQ(ready.get("t").to_str(), "ready") << YG::LastRoomFailureForTests();
    EXPECT_EQ(ready.get("revision"), Json(7.));
    EXPECT_EQ(ready.get("offer"), Json(encoded));
    if (hosted)
    {
      EXPECT_EQ(ready.get("claim"), grant.get("claim"));
      ASSERT_EQ(ready.get<picojson::object>().size(), 5u);
      // Verify every delegated session before the injected room publishes unanimity.
      for (u8 i = 0; i < n; ++i)
      {
        const auto port = owners.find(char('0' + i));
        omc_identity peer{};
        ASSERT_EQ(omc_identity_new(&peer, &sessions[i]), 0);
        peer.n_seats = 1;
        auto& seat = peer.seats[0];
        ASSERT_EQ(omc_seat_sign(&seat, &players[port], OMC_BPP0_PROFILE, sessions[i].id, 0,
                                u64(signed_seats[0].get("notAfter").get<double>())), 0);
        const auto identity = i == finder ? ready.get("identity") :
            DoublesIdentity(peer, grant.get("claim").to_str(), std::string(64, '0'), std::time(nullptr));
        ASSERT_TRUE(identity.is<picojson::object>());
        EXPECT_EQ(identity.get<picojson::object>().size(), 6u);
        EXPECT_EQ(identity.get("session"), Json(Base64(sessions[i].id)));
        EXPECT_EQ(identity.get("profile"), Json(OMC_BPP0_PROFILE));
        EXPECT_EQ(identity.get("mode"), Json("2v2"));
        EXPECT_EQ(identity.get("fingerprint"), Json(Base64(Bytes(32))));
        EXPECT_EQ(identity.get("seats"), Json(picojson::array{Json(picojson::object{
            {"player", Json(Base64(seat.player))}, {"notAfter", Json(double(seat.not_after))},
            {"delegation", Json(Base64(seat.delegation))}})}));
        const auto sig = Orca::Net::DecodeInlineKeyframe(identity.get("sig").to_str(), 64);
        ASSERT_TRUE(sig);
        const u8 challenge[]{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
        ASSERT_EQ(omc_verify(sessions[i].id, "yougame accept1", challenge, 16, sig->data()), 0);
      }
    }
    else
    {
      EXPECT_EQ(ready.get("claim"), Json("fixture-7"));
      for (auto field : {"omc_session", "omc_player", "omc_fingerprint"})
        EXPECT_EQ(ready.get("identity").get(field), mint.get(field));
    }
    LocalAnswer(sent, "{}");
    if (run == Run::HostedGuestRewelcome || run == Run::HostedHostRewelcome)
    {
      LocalSend(R"(yg {"push":{"type":"net","conn":1,"event":"close","code":1006}})");
      const auto refresh = Next("mpTicket");
      ++conn;
      if (!guest)
        welcome.get<picojson::object>()["ready"] = Json(ids);
      ASSERT_NO_FATAL_FAILURE(connect(refresh));
      if (guest)
      {
        // Rooms replays the saved offer immediately after the guest's welcome.
        Frame(conn, offer_frame);
        const auto duplicate = Next("netSend");
        EXPECT_EQ(duplicate.get("data"), sent.get("data"));
        LocalAnswer(duplicate, "{}");
      }
      else
      {
        // No lobby update is needed to notice unanimity on the replacement socket.
        const auto begin = Next("netSend");
        EXPECT_EQ(Parse(begin.get("data").to_str()), Json(picojson::object{
            {"t", Json("begin")}, {"revision", Json(7.)}, {"claim", ready.get("claim")}}));
        LocalAnswer(begin, "{}");
        Frame(conn, welcome.serialize());
      }
    }
    if (run == Run::HostedConflict)
    {
      auto different = offer;
      different[different.find("20000000-")] = '3';
      auto conflict = offer_message(grant);
      conflict.get<picojson::object>()["offer"] = Json(Base64(Bytes(different.begin(), different.end())));
      Frame(conn, conflict.serialize());
      ExpectHostedFailure(code);
      return;
    }
    if (run == Run::HostedEarlyTimeout)
    {
      YG::AdvanceRoomTimeForTests(20s);
      ExpectHostedFailure(code);
      return;
    }
    if (run == Run::HostedReuseClaim || run == Run::HostedReseat)
    {
      auto short_lobby = lobby(8, {});
      short_lobby.get("players").get<picojson::array>().pop_back();
      short_lobby.get("participants").get<picojson::array>().pop_back();
      short_lobby.get<picojson::object>()["full"] = Json(false);
      Frame(conn, short_lobby.serialize());
      const auto left = Next("mpRoom");
      EXPECT_EQ(left.get("participants"), short_lobby.get("participants"));
      LocalAnswer(left, "{}");
      Frame(conn, offer_frame);  // Stale delivery cannot restore the lost vote.
      YG::AdvanceRoomTimeForTests(75s);
      YG::FlushLeave(std::chrono::steady_clock::now() + 1s);
      ASSERT_TRUE(Omc::Test::PumpHostedLive().empty());

      private_revision = 9;
      ASSERT_TRUE(Check(owners, ""));
      Frame(conn, lobby(9, {}).serialize());
      const auto reseated = Next("mpRoom");
      EXPECT_EQ(reseated.get("participants"), Json(seats_by_port));
      LocalAnswer(reseated, "{}");
      request_offer(9);
      if (run == Run::HostedReuseClaim)
      {
        auto rebound = offer_message(wire_grant);
        auto fields = Parse(offer);
        fields.get<picojson::object>()["claim"] = grant.get("claim");
        const auto payload = fields.serialize();
        rebound.get<picojson::object>()["claim"] = grant.get("claim");
        rebound.get<picojson::object>()["offer"] = Json(Base64(Bytes(payload.begin(), payload.end())));
        Frame(conn, rebound.serialize());
        ExpectHostedFailure(code);
        EXPECT_EQ(Parse(Next("netSend").get("data").to_str()).get("t"), Json("leave"));
        return;
      }
      grant = wire_grant;
      Frame(conn, offer_message(grant).serialize());
      sent = Next("netSend");
      ready = Parse(sent.get("data").to_str());
      ASSERT_EQ(ready.get("t"), Json("ready"));
      EXPECT_EQ(ready.get("revision"), Json(9.));
      EXPECT_EQ(ready.get("claim"), grant.get("claim"));
      LocalAnswer(sent, "{}");
    }
    if (hosted)
    {
      Frame(conn, lobby(6, ids).serialize());
      Frame(conn, lobby(7, {ids[0], ids[1], ids[2], ids[2]}).serialize());
      auto reversed = ids;
      std::ranges::reverse(reversed);
      Frame(conn, lobby(private_revision, reversed).serialize());
      Frame(conn, lobby(private_revision, reversed).serialize());
    }
    else
      Frame(conn, R"({"t":"ready","revision":7,"readyIds":)" + Json(ids).serialize() + "}");
    if (!guest && run != Run::HostedHostRewelcome)
    {
      sent = Next("netSend");
      ASSERT_EQ(Parse(sent.get("data").to_str()), Json(picojson::object{
          {"t", Json("begin")}, {"revision", Json(double(private_revision))},
          {"claim", ready.get("claim")}}));
      LocalAnswer(sent, "{}");
    }
    if (run == Run::HostedHostRewelcome)
    {
      YG::FlushLeave(std::chrono::steady_clock::now() + 1s);
      std::lock_guard lock(s_mutex);
      EXPECT_TRUE(s_requests.empty());  // Repeated welcome and lobby must not send a second begin.
    }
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
      if (hosted)
      {
        auto& state = welcome.get<picojson::object>();
        state["playing"] = Json(true);
        state["matchId"] = Parse(offer).get("matchId");
        state["matchParticipants"] = Json(seats_by_port);
        state["matchConnections"] = Json(ids);
      }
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
      Frame(conn, offer_frame);
      const auto duplicate = Next("netSend");
      EXPECT_EQ(Parse(duplicate.get("data").to_str()), ready);
      LocalAnswer(duplicate, "{}");
      YG::AdvanceRoomTimeForTests(14s);
      YG::FlushLeave(std::chrono::steady_clock::now() + 1s);
      ASSERT_TRUE(Omc::Test::PumpHostedLive().empty());
      YG::AdvanceRoomTimeForTests(2s);
      ExpectHostedFailure("abcdef");
      return;
    }
    if (run == Run::HostedReplace || run == Run::HostedBadCommit)
    {
      YG::AdvanceRoomTimeForTests(45s);
      private_revision = 8;
      ASSERT_TRUE(Check(owners, ""));
      Frame(conn, lobby(8, {}).serialize());
      LocalAnswer(Next("mpRoom"), "{}");
      request_offer(8);
      Frame(conn, offer_message(wire_grant).serialize());
      sent = Next("netSend");
      ASSERT_EQ(Parse(sent.get("data").to_str()).get("revision"), Json(8.));
      LocalAnswer(sent, "{}");
      YG::AdvanceRoomTimeForTests(20s);
      Frame(conn, R"({"t":"omc1-commit","revision":7,"host":"1","omc1":)" + grant.serialize() + "}");
      auto nested = grant;
      nested.get<picojson::object>()["revision"] = Json(7.);
      Frame(conn, R"({"t":"start","host":"1","omc1":)" + nested.serialize() + "}");
      Frame(conn, lobby(8, ids).serialize());
      sent = Next("netSend");
      ASSERT_EQ(Parse(sent.get("data").to_str()), Json(picojson::object{
          {"t", Json("begin")}, {"revision", Json(8.)}, {"claim", wire_grant.get("claim")}}));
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
    auto commit = [](Json g) {
      g.get<picojson::object>()["t"] = Json("omc1-commit");
      return g.serialize();
    };
    // The next request to the desktop, unanswered, or none in `timeout`.
    auto take = [](std::chrono::milliseconds timeout) {
      std::optional<Json> request;
      std::unique_lock lock(s_mutex);
      if (s_ready.wait_for(lock, timeout, [] { return !s_requests.empty(); }))
      {
        request = std::move(s_requests.front());
        s_requests.pop_front();
      }
      return request;
    };
    // The next netSend, answering the lobby mirrors and room pings before it.
    auto next_send = [&] {
      for (;;)
      {
        auto request = take(5000ms);
        if (!request)
        {
          ADD_FAILURE() << "no netSend: " << YG::LastRoomFailureForTests();
          return Json(picojson::object{{"data", Json("{}")}});
        }
        if (request->get("type") != Json("mpRoom") &&
            (request->get("type") != Json("netSend") ||
             Parse(request->get("data").to_str()).get("t") != Json("ping")))
        {
          return *request;
        }
        LocalAnswer(*request, "{}");
      }
    };
    // 8b9rwcte: a guest left after the commit. Rooms voided the attempt and took the room back
    // to its lobby at `revision`, one seat short (the last port's).
    auto short_of_one = [&](int revision) {
      auto three = lobby(revision, {});
      three.get("players").get<picojson::array>().pop_back();
      three.get("participants").get<picojson::array>().pop_back();
      three.get<picojson::object>()["full"] = Json(false);
      return three;
    };
    // Rooms' lobby at the attempt's own `revision` as a guest leaves it: still playing that match
    // (playing:true, its matchId and seats), the player list without the leaver. Rooms sends it
    // before its leave broadcast and its lobby at a newer revision.
    auto departed = [&](int revision) {
      auto left = ids;
      left.pop_back();
      auto state = lobby(revision, left).get<picojson::object>();
      state["players"].get<picojson::array>().pop_back();
      state["participants"].get<picojson::array>().pop_back();
      state["full"] = Json(false);
      state["playing"] = Json(true);
      state["matchId"] = Parse(offer).get("matchId");
      state["matchParticipants"] = Json(seats_by_port);
      state["matchConnections"] = Json(ids);
      return Json(state);
    };
    // This seat stays in that lobby: it mirrors it at `revision`, three of four, with the same
    // host, and sends no leave, no close and (three of four) no offer request. No failure.
    auto stays = [&](int revision) {
      bool mirrored = false;
      const auto check = [&](const Json& request) {
        const auto type = request.get("type").to_str();
        EXPECT_NE(type, "netClose") << YG::LastRoomFailureForTests();
        if (type == "netSend")
        {
          const auto t = Parse(request.get("data").to_str()).get("t");
          EXPECT_NE(t, Json("leave")) << YG::LastRoomFailureForTests();
          EXPECT_NE(t, Json("omc1-offer"));
        }
        if (type == "mpRoom" && request.get("revision") == Json(double(revision)))
        {
          mirrored = true;
          EXPECT_EQ(request.get("code"), Json(code));
          EXPECT_EQ(request.get("host"), Json("0"));
          EXPECT_EQ(request.get("me"), Json("0"));
          EXPECT_EQ(request.get("players").get<picojson::array>().size(), 3u);
          EXPECT_EQ(request.get("participants").get<picojson::array>().size(), 3u);
          EXPECT_EQ(request.get("ready"), Json(false));
          EXPECT_TRUE(request.get("matchId").is<picojson::null>());
        }
        LocalAnswer(request, "{}");
      };
      while (!mirrored)
      {
        const auto request = take(5000ms);
        ASSERT_TRUE(request) << "no lobby mirror at rev " << revision << ": "
                             << YG::LastRoomFailureForTests();
        check(*request);
      }
      // Whatever this seat would still send for that lobby comes within the flush.
      YG::FlushLeave(std::chrono::steady_clock::now() + 1s);
      std::this_thread::sleep_for(100ms);
      while (const auto request = take(0ms))
        check(*request);
      EXPECT_EQ(YG::LastRoomFailureForTests(), "");
      for (const auto& news : YG::Take())
        EXPECT_NE(news.kind, YG::News::Kind::Failed);
    };
    // Lines of the desktop's output so far that report a void.
    auto void_lines = [] {
      Saw(R"(yg {"match":0})");
      size_t n = 0;
      for (size_t at = 0; (at = s_lines.find("\"matchVoid\"", at)) != std::string::npos; ++at)
        ++n;
      return n;
    };
    // The fourth seat is back: a full idle lobby at `revision`. The playing host asks for the
    // next offer there once and votes on it: a fresh claim and T.
    auto next_offer = [&](int revision) {
      private_revision = revision;
      ASSERT_TRUE(Check(owners, ""));
      grant = wire_grant;
      Frame(conn, lobby(revision, {}).serialize());
      const auto request = next_send();
      ASSERT_EQ(Parse(request.get("data").to_str()), Json(picojson::object{
          {"t", Json("omc1-offer")}, {"revision", Json(double(revision))}}))
          << request.serialize() << " " << YG::LastRoomFailureForTests();
      LocalAnswer(request, "null");
      Frame(conn, offer_message(grant).serialize());
      sent = next_send();
      ready = Parse(sent.get("data").to_str());
      ASSERT_EQ(ready.get("t"), Json("ready")) << YG::LastRoomFailureForTests();
      EXPECT_EQ(ready.get("revision"), Json(double(revision)));
      EXPECT_EQ(ready.get("claim"), grant.get("claim"));
      LocalAnswer(sent, "{}");
    };
    // Unanimity at `revision`: the host begins, and rooms starts and commits that attempt.
    auto begin_and_commit = [&](int revision, double round) {
      Frame(conn, lobby(revision, ids).serialize());
      const auto begin = next_send();
      ASSERT_EQ(Parse(begin.get("data").to_str()), Json(picojson::object{
          {"t", Json("begin")}, {"revision", Json(double(revision))}, {"claim", grant.get("claim")}}));
      LocalAnswer(begin, "{}");
      auto start = lobby(revision, ids).get<picojson::object>();
      start["t"] = Json("start");
      start["matchId"] = Parse(offer).get("matchId");
      start["matchParticipants"] = Json(seats_by_port);
      start["matchConnections"] = Json(ids);
      start["seed"] = Json(789.);
      start["round"] = Json(round);
      start["omc1"] = grant;
      Frame(conn, Json(start).serialize());
      Frame(conn, commit(grant));
    };
    if (hosted)
    {
      if (reconnect || private_revision == 8)
        Frame(conn, commit(grant));
      else
      {
        auto start = lobby(private_revision, ids).get<picojson::object>();
        start["t"] = Json("start");
        start["matchId"] = Parse(offer).get("matchId");
        start["matchParticipants"] = Json(seats_by_port);
        start["matchConnections"] = Json(ids);
        start["seed"] = Json(123.);
        start["round"] = Json(1.);
        if (run == Run::HostedMissingBinding)
          grant.get<picojson::object>().erase("offer");
        if (run == Run::HostedWrongMachine || run == Run::HostedWrongRemoteSeat)
        {
          // Both have a valid issuer signature and retain the original offer binding.
          const auto original = offer;
          if (run == Run::HostedWrongMachine)
            ASSERT_TRUE(Check(owners, "", 1));
          else
            ASSERT_TRUE(Check(owners, "remoteSeat"));
          ASSERT_EQ(offer, original);
          grant = wire_grant;
        }
        start["omc1"] = grant;
        Frame(conn, Json(start).serialize());
      }
      if (run == Run::HostedChangedPairs)
        grant.get("pairs").get(0).get<picojson::object>()["secret"] = Json(std::string(64, 'f'));
      const bool rejected = run == Run::HostedMissingBinding || run == Run::HostedWrongMachine ||
                            run == Run::HostedWrongRemoteSeat;
      if (run != Run::HostedIssuerChange && !rejected)
        Frame(conn, commit(grant));
      if (run == Run::HostedChangedPairs || rejected)
      {
        ExpectHostedFailure(code);
        ASSERT_TRUE(Saw(R"(yg {"match":0})"));
        return;
      }
    }
    else
      Frame(conn, R"({"t":"start","revision":7,"omc1":)" + grant.serialize() + "}");

    if (run == Run::HostedIssuerChange)
    {
      // The grant is valid for the second issuer only.
      ExpectHostedFailure(code);
      return;
    }

    // HostedNextMatch plays a second game in the same room after the first one's result.
    Bytes first_receipt;
    for (int game = 1;; ++game)
    {
      // One peer runs the actual SDK finder. Route its room frames to the other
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
        // The frame this peer's game set (its GameSetAt), and the OMC_RESULT events it saw.
        std::optional<u32> game_set;
        int results = 0;
      };
      std::array<Peer, 4> all;
      std::deque<std::pair<u8, Json>> messages;
      auto now = std::chrono::steady_clock::now();
      const auto accepted = offer;
      for (u8 i = 0; i < n; ++i)
      {
        if (i == finder)
          continue;
        auto other = Check(owners, "", i);
        ASSERT_TRUE(other);
        if (hosted)
          EXPECT_EQ(offer, accepted);
        all[i].match = std::make_shared<MeshMatch>(other);
        all[i].room =
            std::make_unique<MeshRoom>(*other, now, [&, i](std::string_view data) {
              messages.emplace_back(i, Parse(std::string(data)));
              return 0;
            });
        welcome.get<picojson::object>()["me"] = Json(std::to_string(i));
        all[i].room->Frame(welcome, now);
        for (u8 j = 0; j < n; ++j)
          if (i != j)
            all[i].room->Answer(j, {});
      }
      std::vector<Json> mirrors;
      auto pump = [&] {
        now = std::chrono::steady_clock::now();
        for (u8 i = 0; i < n; ++i)
          if (i != finder)
            all[i].room->Tick(now);
        std::deque<Json> pending;
        {
          std::lock_guard lock(s_mutex);
          pending.swap(s_requests);
        }
        for (const auto& line : pending)
        {
          if (hosted && line.get("type") == Json("mpRoom"))
          {
            mirrors.push_back(line);
            LocalAnswer(line, "{}");
            continue;
          }
          if (run == Run::HostedRoster && line.get("type") == Json("netClose"))
            continue;
          ASSERT_EQ(line.get("type").to_str(), "netSend");
          messages.emplace_back(finder, Parse(line.get("data").to_str()));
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
            if (i != finder)
              all[i].room->Frame(msg, now);
            else
              Frame(conn, msg.serialize());
          }
        }
      };
      if (run == Run::HostedReplace || run == Run::HostedQueuedStop ||
          run == Run::HostedNoFingerprint || run == Run::HostedQuitOwed)
      {
        for (int i = 0; i < 500 && !YG::HasPendingMeshForTests(); ++i)
        {
          ASSERT_NO_FATAL_FAILURE(pump());
          std::this_thread::sleep_for(5ms);
        }
        ASSERT_TRUE(YG::HasPendingMeshForTests());
        ASSERT_TRUE(Omc::Match::Active()->Offline());
        if (run == Run::HostedNoFingerprint)
        {
          // The CPU takes the match without its card's fingerprint. It voids the attempt without
          // a session and reports that, so the room leaves and closes now, not at the wait.
          Omc::Test::DropHostedFingerprint();
          Omc::Test::PumpHostedLive();
          const auto closing = UntilClose(5s);
          ASSERT_FALSE(closing.empty());
          EXPECT_TRUE(SaysLeave(closing));
          ASSERT_TRUE(Saw(R"(yg {"match":0})"));
          EXPECT_TRUE(s_lines.contains(R"("matchVoid":{"reason":"admission")"));
          EXPECT_TRUE(s_lines.contains(R"("room":"abcdef","rev":7)"));
          EXPECT_EQ(s_lines.find("matchVoid"), s_lines.rfind("matchVoid"));
          return;
        }
        if (run == Run::HostedReplace || run == Run::HostedQuitOwed)
        {
          ASSERT_TRUE(Omc::Test::PumpHostedLive().empty());
          ASSERT_FALSE(Omc::Match::Active()->Offline());
        }
        if (run == Run::HostedQuitOwed)
        {
          // A 4-PC staging walk: a guest's "Exit game" quit its Orca while the match it played
          // still owed its report, and rooms saw a bare 1006, never its leave. The app quits Orca
          // now. The CPU's void goes out first, then the room's leave, then its close-1000, and
          // the app answers both before the quit completes. A deaf app answers neither, and the
          // quit still completes, at AppQuit's bound.
          const bool deaf = variant == "deaf";
          s_farewell = deaf ? Farewell::Deaf : Farewell::Prompt;
          if (!deaf)
            ASSERT_NO_FATAL_FAILURE(pump());  // what was asked before
          const auto start = std::chrono::steady_clock::now();
          StopHosted();
          const auto stopped = std::chrono::steady_clock::now();
          const auto lines = TakeFarewell();
          const auto leave = std::ranges::find_if(lines, [](const FarewellLine& line) {
            return line.request.get("type") == Json("netSend") &&
                   line.request.get("data") == Json(LEAVE);
          });
          ASSERT_NE(leave, lines.end());
          const auto close = std::ranges::find_if(lines, [&](const FarewellLine& line) {
            return line.request.get("type") == Json("netClose") &&
                   line.request.get("conn") == leave->request.get("conn");
          });
          ASSERT_NE(close, lines.end());
          // The report, then the leave: the void was on the app's pipe before the leave.
          EXPECT_TRUE(leave->status.contains(R"(yg {"matchVoid":{)")) << leave->status;
          EXPECT_TRUE(leave->status.contains(R"("room":"abcdef","rev":)" +
                                             std::to_string(private_revision)))
              << leave->status;
          // Then the close, at 1000: netClose names no code.
          EXPECT_LT(leave, close);
          EXPECT_FALSE(close->request.contains("code"));
          EXPECT_EQ(close->request.get("reason"), Json("left"));
          EXPECT_LE(close->written, stopped);
          if (deaf)
          {
            EXPECT_FALSE(close->answered);
            EXPECT_GE(stopped - start, 450ms);
          }
          else
          {
            // The quit completed only once the app had answered both.
            for (const auto& line : {*leave, *close})
            {
              ASSERT_TRUE(line.answered);
              EXPECT_LE(*line.answered, stopped);
            }
            EXPECT_LT(stopped - start, 450ms);
          }
          // One void in all, and the match over (the void's pair says both, in that order).
          const std::string said = leave->status + TakeStatus();
          EXPECT_EQ(said.find("matchVoid"), said.rfind("matchVoid"));
          EXPECT_LT(said.find("matchVoid"), said.find(R"(yg {"match":0})")) << said;
          return;
        }
        StopHosted();
        ASSERT_TRUE(Saw(R"(yg {"match":0})"));
        EXPECT_TRUE(
            s_lines.contains(R"("room":"abcdef","rev":)" + std::to_string(private_revision)));
        EXPECT_EQ(s_lines.find("matchVoid"), s_lines.rfind("matchVoid"));
        if (run == Run::HostedQueuedStop)
        {
          // Dropping the match the CPU never took reports its void, so the room leaves and closes
          // now, not at the report wait.
          const auto closing = UntilClose(5s);
          ASSERT_FALSE(closing.empty());
          EXPECT_TRUE(SaysLeave(closing));
        }
        return;
      }
      if (run == Run::HostedLeaverVoid && game == 2)
      {
        // 8b9rwcte in the order the wire has it. Rooms committed the next attempt while all four
        // games still showed the last result, and the finder handed it to the game. Guest 3 then
        // leaves on purpose: its own EndRoom voids its mesh, so its void_all reaches every peer
        // first, then rooms' leave without it, then rooms' lobby at a newer revision.
        for (int i = 0; i < 500 && !YG::HasPendingMeshForTests(); ++i)
        {
          ASSERT_NO_FATAL_FAILURE(pump());
          std::this_thread::sleep_for(5ms);
        }
        ASSERT_TRUE(YG::HasPendingMeshForTests());
        EXPECT_EQ(void_lines(), 0u);
        const auto three = short_of_one(9);
        const auto quiet = [&] {
          YG::FlushLeave(std::chrono::steady_clock::now() + 1s);
          std::this_thread::sleep_for(200ms);
          while (const auto request = take(0ms))
          {
            const auto type = request->get("type").to_str();
            EXPECT_NE(type, "netClose") << YG::LastRoomFailureForTests();
            if (type == "netSend")
            {
              const auto t = Parse(request->get("data").to_str()).get("t");
              EXPECT_NE(t, Json("leave")) << YG::LastRoomFailureForTests();
              EXPECT_NE(t, Json("omc1-offer"));
            }
            LocalAnswer(*request, "{}");
          }
          EXPECT_EQ(YG::LastRoomFailureForTests(), "");
          for (const auto& news : YG::Take())
            EXPECT_NE(news.kind, YG::News::Kind::Failed);
        };
        const auto withdrawn = [] {
          for (int i = 0; i < 1000 && YG::HasPendingMeshForTests(); ++i)
            std::this_thread::sleep_for(5ms);
          EXPECT_FALSE(YG::HasPendingMeshForTests());
        };
        // Rooms' same-revision lobby, still playing, can come before any mesh void ("rooms-
        // first") or after it ("departed"). Neither is a conflict.
        if (variant == "rooms-first")
        {
          Frame(conn, departed(8).serialize());
          ASSERT_NO_FATAL_FAILURE(withdrawn());
          ASSERT_NO_FATAL_FAILURE(quiet());
        }
        all[3].room->Lost(OMC_NO_PEER, "this seat left");
        for (; !messages.empty(); messages.pop_front())
        {
          auto& [from, msg] = messages.front();
          if (from != 3 || msg.get("t") != Json("msg"))
            continue;
          msg.get<picojson::object>()["from"] = Json("3");
          Frame(conn, msg.serialize());
        }
        if (variant == "departed")
          Frame(conn, departed(8).serialize());
        Frame(conn, Json(picojson::object{{"t", Json("leave")}, {"players", three.get("players")}})
                        .serialize());
        // The attempt is void at once (the game never opens it), reported once as a drop of its
        // revision, and the seat stays in the room: no leave, no close, no failure yet.
        ASSERT_NO_FATAL_FAILURE(withdrawn());
        ASSERT_NO_FATAL_FAILURE(quiet());
        EXPECT_EQ(void_lines(), 1u);
        EXPECT_TRUE(
            s_lines.contains(R"("matchVoid":{"reason":"drop","frame":0,"room":"abcdef","rev":8})"));
        // Each way out leaves at once and closes: never a second void line.
        const auto leaves = [&](std::string_view why) {
          const auto closing = UntilClose(5s);
          ASSERT_FALSE(closing.empty()) << YG::LastRoomFailureForTests();
          EXPECT_TRUE(SaysLeave(closing));
          EXPECT_NE(YG::LastRoomFailureForTests().find(why), std::string::npos)
              << YG::LastRoomFailureForTests();
          EXPECT_EQ(TerminalOrMatch().kind, YG::News::Kind::Failed);
          EXPECT_EQ(void_lines(), 1u);
        };
        if (variant == "settle")
        {
          // (b) Rooms never sends its lobby: at ROOM_SETTLE the seat gives up and leaves, not
          // before (the real time spent here is a second or two of it).
          YG::AdvanceRoomTimeForTests(5s);
          ASSERT_NO_FATAL_FAILURE(quiet());
          YG::AdvanceRoomTimeForTests(6s);
          ASSERT_NO_FATAL_FAILURE(
              leaves("peer 3 voided the attempt (no lobby from the room within 10 s)"));
          return;
        }
        if (variant == "playing")
        {
          // (c) A newer revision that still plays a match is no lobby but a conflict: it fails
          // closed at once, long before ROOM_SETTLE.
          auto moved = three;
          moved.get<picojson::object>()["playing"] = Json(true);
          moved.get<picojson::object>()["matchId"] = Json("another-match");
          Frame(conn, moved.serialize());
          ASSERT_NO_FATAL_FAILURE(leaves("room: the revision moved on after the attempt failed"));
          return;
        }
        if (variant == "welcome")
        {
          // (c) A welcome for another room, in its lobby: the welcome checks still fail closed.
          auto other = welcome;
          auto& fields = other.get<picojson::object>();
          fields["me"] = Json("0");
          fields["revision"] = Json(9.);
          fields["players"] = three.get("players");
          fields["participants"] = three.get("participants");
          fields["full"] = Json(false);
          fields["playing"] = Json(false);
          fields["matchId"] = Json();
          fields["room"].get<picojson::object>()["code"] = Json("zzzzzz");
          Frame(conn, other.serialize());
          ASSERT_NO_FATAL_FAILURE(leaves("welcome: another room code"));
          return;
        }
        // (a) Rooms' lobby without the guest settles it: the seat stays, three of four, the host
        // still host, and offers nothing there; full again, it offers.
        Frame(conn, three.serialize());
        ASSERT_NO_FATAL_FAILURE(stays(9));
        EXPECT_EQ(void_lines(), 1u);
        ASSERT_NO_FATAL_FAILURE(next_offer(10));
        EXPECT_EQ(YG::LastRoomFailureForTests(), "");
        return;
      }
      if ((run == Run::HostedResultsVoid || run == Run::HostedRepeatVoid) && game == 2)
      {
        // 8b9rwcte: rooms offered and committed the next attempt while all four games still
        // showed the last result. The finder handed it to the game, which hasn't taken it yet.
        for (int i = 0; i < 500 && !YG::HasPendingMeshForTests(); ++i)
        {
          ASSERT_NO_FATAL_FAILURE(pump());
          std::this_thread::sleep_for(5ms);
        }
        ASSERT_TRUE(YG::HasPendingMeshForTests());
        EXPECT_EQ(void_lines(), 0u);
        // A guest leaves. Rooms voids the attempt (its matchVoid) and takes the room back to its
        // lobby at a newer revision, without that guest. Every other seat stays, and the host
        // stays host: no leave, no failure. The attempt is void here too, reported once as a
        // drop of its revision; the game never opens it.
        Frame(conn, short_of_one(9).serialize());
        ASSERT_NO_FATAL_FAILURE(stays(9));
        EXPECT_FALSE(YG::HasPendingMeshForTests());
        EXPECT_EQ(void_lines(), 1u);
        EXPECT_TRUE(
            s_lines.contains(R"("matchVoid":{"reason":"drop","frame":0,"room":"abcdef","rev":8})"));
        // The guest's seat is taken again: the room is full, and the host offers there.
        ASSERT_NO_FATAL_FAILURE(next_offer(10));
        if (run == Run::HostedResultsVoid)
        {
          EXPECT_EQ(YG::LastRoomFailureForTests(), "");
          return;
        }
        // The same seat leaves again after the next commit, before its mesh: a second void in
        // a row. It is reported, and the seat stays again.
        ASSERT_NO_FATAL_FAILURE(begin_and_commit(10, 3.));
        const auto second_void = std::chrono::steady_clock::now();  // VOID_BACKOFF starts after
        Frame(conn, short_of_one(11).serialize());
        ASSERT_NO_FATAL_FAILURE(stays(11));
        EXPECT_EQ(void_lines(), 2u);
        EXPECT_TRUE(s_lines.contains(
            R"("matchVoid":{"reason":"drop","frame":0,"room":"abcdef","rev":10})"));
        // Two voids in a row. Someone new takes the leaver's seat: the streak ends, and the full
        // idle lobby gets its offer at once.
        if (variant == "newcomer")
        {
          auto fresh = lobby(12, {});
          const auto leaver = fresh.get("players").get<picojson::array>().back().get("id");
          for (auto& player : fresh.get("players").get<picojson::array>())
            if (player.get("id") == leaver)
              player.get<picojson::object>()["id"] = Json("9");
          for (auto& seat : fresh.get("participants").get<picojson::array>())
          {
            if (seat.get("id") != leaver)
              continue;
            seat.get<picojson::object>()["id"] = Json("9");
            seat.get<picojson::object>()["connectionId"] = Json("9");
          }
          Frame(conn, fresh.serialize());
          const auto request = next_send();
          EXPECT_EQ(Parse(request.get("data").to_str()), Json(picojson::object{
              {"t", Json("omc1-offer")}, {"revision", Json(12.)}}))
              << YG::LastRoomFailureForTests();
          LocalAnswer(request, "null");
          EXPECT_EQ(YG::LastRoomFailureForTests(), "");
          return;
        }
        // The same four seats again: this seat waits VOID_BACKOFF (30 s) before its next offer,
        // even once the room is full and idle again and the retry time has passed, then offers.
        // The real time since the second void counts too: none of 29 s, then 31 s.
        Frame(conn, lobby(12, {}).serialize());
        bool full = false;
        for (int i = 0; i < 100 && !full; ++i)
        {
          const auto request = take(5000ms);
          ASSERT_TRUE(request) << "no lobby mirror at rev 12";
          if (request->get("type") == Json("netSend"))
            EXPECT_NE(Parse(request->get("data").to_str()).get("t"), Json("omc1-offer"));
          full = request->get("type") == Json("mpRoom") && request->get("revision") == Json(12.) &&
                 request->get("participants") == Json(seats_by_port);
          LocalAnswer(*request, "{}");
        }
        ASSERT_TRUE(full);
        const auto waited = std::chrono::steady_clock::now() - second_void;
        ASSERT_LT(waited, 20s);
        YG::AdvanceRoomTimeForTests(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(29s - waited));
        const auto quiet_until = std::chrono::steady_clock::now() + 200ms;
        while (std::chrono::steady_clock::now() < quiet_until)
        {
          const auto request = take(20ms);
          if (!request)
            continue;
          EXPECT_NE(request->get("type"), Json("netClose"));
          if (request->get("type") == Json("netSend"))
          {
            const auto t = Parse(request->get("data").to_str()).get("t");
            EXPECT_NE(t, Json("omc1-offer")) << "an offer before 30 s";
            EXPECT_NE(t, Json("leave"));
          }
          LocalAnswer(*request, "{}");
        }
        EXPECT_EQ(YG::LastRoomFailureForTests(), "");
        YG::AdvanceRoomTimeForTests(2s);
        const auto request = next_send();
        EXPECT_EQ(Parse(request.get("data").to_str()), Json(picojson::object{
            {"t", Json("omc1-offer")}, {"revision", Json(12.)}}))
            << YG::LastRoomFailureForTests();
        LocalAnswer(request, "null");
        EXPECT_EQ(YG::LastRoomFailureForTests(), "");
        if (variant.empty())
          return;
        // Rooms committed a new attempt: the other three machines join its mesh as they did at
        // this game's start, so this seat's mesh gets ready and is handed to the game.
        const auto rejoin = [&] {
          now = std::chrono::steady_clock::now();
          for (u8 i = 0; i < n; ++i)
          {
            if (i == finder)
              continue;
            const auto other = Check(owners, "", i);
            ASSERT_TRUE(other);
            all[i].room = std::make_unique<MeshRoom>(
                *other, now, [&, i](std::string_view data) {
                  messages.emplace_back(i, Parse(std::string(data)));
                  return 0;
                });
            welcome.get<picojson::object>()["me"] = Json(std::to_string(i));
            all[i].room->Frame(welcome, now);
            for (u8 j = 0; j < n; ++j)
              if (i != j)
                all[i].room->Answer(j, {});
          }
          for (int i = 0; i < 500 && !YG::HasPendingMeshForTests(); ++i)
          {
            ASSERT_NO_FATAL_FAILURE(pump());
            std::this_thread::sleep_for(5ms);
          }
          ASSERT_TRUE(YG::HasPendingMeshForTests()) << YG::LastRoomFailureForTests();
          // The room relay's last link choices, sent as the mesh started, reach the peers too.
          for (int i = 0; i < 20; ++i)
          {
            ASSERT_NO_FATAL_FAILURE(pump());
            std::this_thread::sleep_for(5ms);
          }
        };
        // The four vote on that offer, and rooms commits it.
        private_revision = 12;
        ASSERT_TRUE(Check(owners, ""));
        grant = wire_grant;
        Frame(conn, offer_message(grant).serialize());
        sent = next_send();
        ASSERT_EQ(Parse(sent.get("data").to_str()).get("t"), Json("ready"))
            << YG::LastRoomFailureForTests();
        LocalAnswer(sent, "{}");
        ASSERT_NO_FATAL_FAILURE(begin_and_commit(12, 4.));
        ASSERT_NO_FATAL_FAILURE(rejoin());
        if (variant == "third")
        {
          // A third void in a row (ROOM_VOID_LIMIT): the same guest leaves after this commit too.
          // It is reported as the others were, then this seat leaves the room and says why.
          Frame(conn, short_of_one(13).serialize());
          const auto closing = UntilClose(5s);
          ASSERT_FALSE(closing.empty()) << YG::LastRoomFailureForTests();
          EXPECT_TRUE(SaysLeave(closing));
          EXPECT_EQ(YG::LastRoomFailureForTests(), "room: 3 attempts in a row voided");
          for (const auto& sent_request : closing)
          {
            if (sent_request.get("type") == Json("netSend"))
              EXPECT_NE(Parse(sent_request.get("data").to_str()).get("t"), Json("omc1-offer"));
          }
          const auto failure = TerminalOrMatch();
          EXPECT_EQ(failure.kind, YG::News::Kind::Failed);
          EXPECT_EQ(failure.text, "Left the room: 3 matches in a row didn't count.");
          EXPECT_EQ(void_lines(), 3u);
          EXPECT_TRUE(s_lines.contains(
              R"("matchVoid":{"reason":"drop","frame":0,"room":"abcdef","rev":12})"));
          return;
        }
        // "counted": the game reports this attempt's receipt, counted. That ends the streak: rooms'
        // lobby after the result gets the next offer at once, and a void after it is the first in
        // a row again (no wait, and no third void to leave on).
        ASSERT_EQ(variant, "counted");
        for (const auto& news : YG::Take())
        {
          if (news.mesh)
            YG::Reported(news.mesh->reported, true);
        }
        ASSERT_NO_FATAL_FAILURE(next_offer(13));
        ASSERT_NO_FATAL_FAILURE(begin_and_commit(13, 5.));
        ASSERT_NO_FATAL_FAILURE(rejoin());
        Frame(conn, short_of_one(14).serialize());
        ASSERT_NO_FATAL_FAILURE(stays(14));
        EXPECT_EQ(void_lines(), 3u);
        ASSERT_NO_FATAL_FAILURE(next_offer(15));
        EXPECT_EQ(YG::LastRoomFailureForTests(), "");
        return;
      }
      for (int i = 0; i < 500 && !all[finder].match; ++i)
      {
        ASSERT_NO_FATAL_FAILURE(pump());
        for (const auto& news : YG::Take())
        {
          ASSERT_NE(news.kind, YG::News::Kind::Failed);
          if (news.mesh)
            all[finder].match = news.mesh;
        }
        std::this_thread::sleep_for(5ms);
      }
      ASSERT_TRUE(all[finder].match);
      ASSERT_NO_FATAL_FAILURE(pump());
      if (run == Run::HostedRoster)
      {
        ASSERT_FALSE(mirrors.empty());
        ASSERT_EQ(mirrors.front().get("matchId"), Parse(offer).get("matchId"));
        auto current = lobby(7, ids);
        auto& state = current.get<picojson::object>();
        state["playing"] = Json(true);
        state["matchId"] = Parse(offer).get("matchId");
        state["matchParticipants"] = Json(seats_by_port);
        state["matchConnections"] = Json(ids);
        auto stale = current;
        stale.get<picojson::object>()["revision"] = Json(6.);
        stale.get<picojson::object>()["host"] = Json("1");
        Frame(conn, stale.serialize());
        state["players"].get(1).get<picojson::object>()["name"] = Json("updated");
        Frame(conn, current.serialize());

        const std::string_view mismatch(option);
        if (mismatch == "host")
          state["host"] = Json("1");
        else if (mismatch == "revision")
          state["revision"] = Json(8.);
        else if (mismatch == "away")
          state["players"].get(1).get<picojson::object>()["away"] = Json(true);
        else
        {
          auto& mapping = state.at(option);
          for (auto field : {"id", "connectionId"})
            std::swap(mapping.get(1).get(field), mapping.get(2).get(field));
        }
        Frame(conn, current.serialize());  // No leave follows the conflict.
        ASSERT_EQ(TerminalOrMatch().kind, YG::News::Kind::Failed);
        ASSERT_TRUE(all[finder].match->void_all);
        for (int i = 0; i < 100 && mirrors.size() < 4; ++i)
        {
          ASSERT_NO_FATAL_FAILURE(pump());
          std::this_thread::sleep_for(5ms);
        }
        ASSERT_EQ(mirrors.size(), 4u);
        EXPECT_EQ(mirrors[1].get("ready"), Json(true));
        EXPECT_EQ(mirrors[2].get("players").get(1).get("name"), Json("updated"));
        for (const auto& report : mirrors)
          EXPECT_EQ(report.get("revision"), Json(7.));
        EXPECT_EQ(mirrors[2].get("host"), Json("0"));
        EXPECT_EQ(mirrors[2].get("participants"), Json(seats_by_port));
        EXPECT_EQ(mirrors[3].get("players"), Json(picojson::array{}));
        EXPECT_EQ(mirrors[3].get("participants"), Json(picojson::array{}));
        EXPECT_TRUE(mirrors[3].get("host").is<picojson::null>());
        EXPECT_TRUE(mirrors[3].get("matchId").is<picojson::null>());
        EXPECT_EQ(mirrors[3].get("ready"), Json(false));
        return;
      }
      for (u8 i = 0; i < n; ++i)
      {
        auto& peer = all[i];
        if (i != finder)
          ASSERT_TRUE(peer.room->Start(&peer.match->callbacks));
        const auto& evidence = *peer.match->admission;
        auto live = Omc::LiveResults(evidence.Lineup(), evidence.Room(), evidence.Revision(),
            [&peer](auto bytes) { peer.receipts.emplace_back(bytes.begin(), bytes.end()); },
            [&peer, i, finder](auto lines) {
              peer.signals.emplace_back(lines);
              if (i == finder)
                YG::SayVoid(lines);
            });
        peer.session = peer.match->Open(std::move(live), {}, std::time(nullptr), 16683, 7, 1);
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
      // w5x4b, a 4-stock Team Battle (TeamFixture.h): team 1 loses its stocks mid-match, between
      // checkpoints. Two across its two players, then 2 and 2, then one player out while the
      // partner plays on, then the team's last. The game's own game set flag (l1.game_set,
      // rule+0x74: the only thing Live's MeshGameSet ends on, OmcLive.TeamBattle*) rises a few
      // frames later. Team 0 keeps 4 stocks a player.
      const bool team_stocks = run == Run::HostedTeamStocks;
      constexpr u32 TRUE_END = Omc::Test::W5X4B_GAME_SET;
      const u32 end = team_stocks ? TRUE_END : 150;
      std::array<u8, 4> member{};
      if (team_stocks)
      {
        u8 members = 0;
        for (u8 port = 0; port < 4; ++port)
          if (pool->teams[port] == 1)
            member[port] = members++;
        ASSERT_EQ(members, 2);
      }
      const auto play = [&](u32 frame) {
        if (!team_stocks)
          return;
        for (u8 port = 0; port < 4; ++port)
        {
          state.Fighter(port).stocks = pool->teams[port] == 0 ?
                                           Omc::Test::W5X4B_STOCKS :
                                           Omc::Test::W5x4bStocks(member[port], frame);
        }
        state.base.game_set = frame >= TRUE_END;
      };
      for (u64 tick = 1; tick < 10'000'000; tick += 16683)
      {
        ASSERT_NO_FATAL_FAILURE(pump());
        bool complete = true;
        for (u8 i = 0; i < n; ++i)
        {
          auto& peer = all[i];
          auto& session = *peer.session;
          auto* handle = session.Handle();
          if (peer.started && peer.frame <= end)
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
            {
              ASSERT_EQ(e.frame, peer.frame++);
              state.base.game_frame = e.frame;
              for (u8 port = 0; port < 4; ++port)
                state.Fighter(port).damage = e.data[port * OMC_BPP0_PAD_BYTES];
              play(e.frame);
              if (e.frame % OMC_BPP0_EVERY == 0)
                ASSERT_EQ(omc_add_hash_v4(handle, e.frame, state.Hash()), 0);
              omc_frame_done_v4(handle, e.frame);
              if (!team_stocks)
              {
                if (e.frame == 150)
                  ASSERT_TRUE(session.Finish(state, 150, false));
                break;
              }
              // As Live's MeshFrameRan: a peer finishes only at the frame its own game sets, and
              // a rollback that runs that frame again finishes again.
              if (peer.game_set && e.frame <= *peer.game_set)
                peer.game_set.reset();
              if (state.base.game_set && !peer.game_set)
              {
                peer.game_set = e.frame;
                ASSERT_EQ(e.frame, TRUE_END) << "peer " << int(i);
                ASSERT_TRUE(session.Finish(state, e.frame, false));
              }
              // Two stocks lost across the team's two players, 2 and 2, one player out, and the
              // team's last stock before the game's game set form no result: nothing is
              // verified, reported or voided before the true end.
              if (e.frame < TRUE_END)
              {
                ASSERT_FALSE(session.Results().Checked()) << "peer " << int(i) << " at " << e.frame;
                ASSERT_TRUE(peer.receipts.empty());
                ASSERT_TRUE(peer.signals.empty());
              }
              break;
            }
            case OMC_RESULT:
              ++peer.results;
              if (team_stocks)
                ASSERT_TRUE(peer.game_set && *peer.game_set == TRUE_END) << "peer " << int(i);
              if (!session.Results().Verified())
              {
                size_t size = 0;
                const auto* bytes = static_cast<const u8*>(omc_session_receipt_v4(handle, &size));
                ASSERT_NE(bytes, nullptr) << "peer " << int(i);
                const std::span<const u8> receipt(bytes, size);
                const auto check = Omc::VerifyReceipt(
                    receipt, TrustFor(*peer.match->admission, receipt), session.Lineup());
                FAIL() << "peer " << int(i) << " refused the group receipt: " << check.error;
              }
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
        if (run == Run::HostedMidMatchRevision && all[finder].started && all[finder].frame > 125)
        {
          // 8b9rwcte, mid-match: a guest dropped, rooms voided the match and took the room back
          // to its lobby at a newer revision, one seat short, before this seat's report. The
          // frozen attempt binds until then, so it voids here too, never ends quietly: void_all
          // for the CPU. But the room voided it, so this seat stays in the room.
          ASSERT_FALSE(*all[finder].match->reported);
          Frame(conn, short_of_one(8).serialize());
          for (int i = 0; i < 500 && !all[finder].match->void_all; ++i)
            std::this_thread::sleep_for(5ms);
          ASSERT_TRUE(all[finder].match->void_all);
          EXPECT_TRUE(all[finder].match->room_stays);
          EXPECT_EQ(all[finder].match->DropMessage(), "P4 left. This match doesn't count.");
          // The CPU voids on it and reports the void once: a drop of the committed revision,
          // uncounted.
          all[finder].session->Leave(tick);
          ASSERT_EQ(all[finder].signals.size(), 1u);
          EXPECT_NE(all[finder].signals.front().find(R"("matchVoid":{"reason":"drop")"),
                    std::string::npos);
          EXPECT_NE(all[finder].signals.front().find(R"("room":"abcdef","rev":7})"),
                    std::string::npos);
          EXPECT_TRUE(all[finder].receipts.empty());
          EXPECT_FALSE(all[finder].session->Results().Verified());
          for (int i = 0; i < 1000 && !*all[finder].match->reported; ++i)
            std::this_thread::sleep_for(5ms);
          EXPECT_TRUE(*all[finder].match->reported);
          // No leave, no close, no failure: the seat is back in its lobby, three of four, and
          // asks for no offer there.
          ASSERT_NO_FATAL_FAILURE(stays(8));
          EXPECT_EQ(void_lines(), 1u);
          EXPECT_TRUE(s_lines.contains(R"("room":"abcdef","rev":7})"));
          // The fourth seat is back: the next offer at the new revision, voted on.
          ASSERT_NO_FATAL_FAILURE(next_offer(9));
          EXPECT_EQ(YG::LastRoomFailureForTests(), "");
          return;
        }
        if (run == Run::HostedPeerVoid && all[finder].started && all[finder].frame > 125)
        {
          // w5x4: the other machines voided and left while this one still played. In a hosted
          // room that ends the attempt, not the room (8b9rwcte): the finder voids it for the CPU,
          // which reports it, and waits up to ROOM_SETTLE for rooms' lobby. Until then no leave,
          // no close and no failure.
          // Rooms' same-revision lobby, still playing, without that machine, can come before
          // any mesh void ("rooms-first") or after it ("departed"). Neither is a conflict.
          const bool rooms_first = variant == "rooms-first";
          const bool settles = variant == "lobby" || variant == "departed" || rooms_first;
          if (rooms_first)
          {
            Frame(conn, departed(7).serialize());
            for (int i = 0; i < 1000 && !all[finder].match->void_all; ++i)
              std::this_thread::sleep_for(5ms);
            ASSERT_TRUE(all[finder].match->void_all) << YG::LastRoomFailureForTests();
            EXPECT_EQ(all[finder].match->DropMessage(), "P4 left. This match doesn't count.");
          }
          all[3].room->Lost(OMC_NO_PEER);
          for (; !messages.empty(); messages.pop_front())
          {
            auto& [from, msg] = messages.front();
            if (from != 3 || msg.get("t") != Json("msg"))
              continue;
            msg.get<picojson::object>()["from"] = Json("3");
            Frame(conn, msg.serialize());
          }
          if (variant == "departed")
            Frame(conn, departed(7).serialize());
          for (int i = 0; i < 1000 && !all[finder].match->void_all; ++i)
            std::this_thread::sleep_for(5ms);
          ASSERT_TRUE(all[finder].match->void_all);
          EXPECT_TRUE(all[finder].match->room_stays);
          std::this_thread::sleep_for(100ms);
          {
            std::lock_guard lock(s_mutex);
            EXPECT_TRUE(std::ranges::none_of(s_requests, [](const Json& request) {
              return request.get("type") == Json("netClose") ||
                     (request.get("type") == Json("netSend") &&
                      Parse(request.get("data").to_str()).get("t") == Json("leave"));
            })) << YG::LastRoomFailureForTests();
          }
          EXPECT_EQ(YG::LastRoomFailureForTests(), "");
          // "connect": the CPU's void never comes, and a new room is opened instead.
          const bool silent = variant == "silent" || variant == "connect";
          if (!silent)
          {
            // The CPU reports the void on this room, which stays.
            all[finder].session->Leave(tick);
            ASSERT_EQ(all[finder].signals.size(), 1u);
            EXPECT_NE(all[finder].signals.front().find(R"("matchVoid":{"reason":"drop")"),
                      std::string::npos);
          }
          if (settles)
          {
            // Rooms' leave without that machine, then its lobby: the attempt is settled and this
            // seat stays, three of four, then offers again once the room is full.
            const auto three = short_of_one(8);
            Frame(conn, Json(picojson::object{{"t", Json("leave")},
                                              {"players", three.get("players")}})
                            .serialize());
            Frame(conn, three.serialize());
            ASSERT_NO_FATAL_FAILURE(stays(8));
            EXPECT_EQ(void_lines(), 1u);
            EXPECT_TRUE(s_lines.contains(R"("room":"abcdef","rev":7})"));
            ASSERT_NO_FATAL_FAILURE(next_offer(9));
            EXPECT_EQ(YG::LastRoomFailureForTests(), "");
            return;
          }
          // No lobby from rooms: at ROOM_SETTLE the seat gives up on the room.
          YG::AdvanceRoomTimeForTests(11s);
          ASSERT_EQ(TerminalOrMatch().kind, YG::News::Kind::Failed);
          EXPECT_NE(YG::LastRoomFailureForTests().find("no lobby from the room within 10 s"),
                    std::string::npos)
              << YG::LastRoomFailureForTests();
          if (variant == "connect")
          {
            // The held room's report never comes. Opening the next room leaves and closes it
            // first, long before the report wait.
            std::this_thread::sleep_for(100ms);
            {
              std::lock_guard lock(s_mutex);
              EXPECT_TRUE(std::ranges::none_of(s_requests, [](const Json& request) {
                return request.get("type") == Json("netClose");
              }));
            }
            YG::RetryRoom(code);
            auto taken = Until("playerSeat", 5s);
            ASSERT_FALSE(taken.empty());
            LocalAnswer(taken.back(), SeatFor(taken.back(), players[my_port]).serialize());
            const auto minted = Until("mpTicket", 5s);
            ASSERT_FALSE(minted.empty());
            LocalAnswer(minted.back(), R"({"ticket":"e30.fake","room":"abcdef"})");
            const auto opened = Until("netOpen", 5s);
            ASSERT_FALSE(opened.empty());
            taken.insert(taken.end(), minted.begin(), minted.end());
            taken.insert(taken.end(), opened.begin(), opened.end());
            const auto close = std::ranges::find_if(
                taken, [](const Json& request) { return request.get("type") == Json("netClose"); });
            ASSERT_NE(close, taken.end());
            EXPECT_TRUE(SaysLeave(std::vector<Json>(taken.begin(), close)));
            EXPECT_TRUE(all[finder].signals.empty());
            return;
          }
          // Then leave and close, at the latest by the bounded wait.
          const auto closing = UntilClose(5s);
          ASSERT_FALSE(closing.empty());
          EXPECT_TRUE(SaysLeave(closing));
          if (silent)
          {
            EXPECT_TRUE(all[finder].signals.empty());
            all[finder].session->Leave(tick);
            ASSERT_EQ(all[finder].signals.size(), 1u);
          }
          all[finder].session->Leave(tick + 1);
          ASSERT_TRUE(Saw(R"(yg {"match":0})"));
          EXPECT_TRUE(s_lines.contains(R"("matchVoid":{"reason":"drop")"));
          EXPECT_TRUE(s_lines.contains(R"("room":"abcdef","rev":7)"));
          EXPECT_EQ(s_lines.find("matchVoid"), s_lines.rfind("matchVoid"));
          EXPECT_TRUE(all[finder].receipts.empty());
          return;
        }
        if ((run == Run::LostPair || run == Run::HostedClose) && all[0].started)
        {
          if (run == Run::HostedClose)
          {
            LocalSend(R"(yg {"push":{"type":"net","conn":1,"event":"close","code":4012}})");
          }
          else
          {
            // Lose only the final remote. The other two links are still live.
            roster.pop_back();
            Frame(conn, R"({"t":"leave","players":)" + Json(roster).serialize() + "}");
          }
          const auto lost = TerminalOrMatch();
          ASSERT_EQ(lost.kind, YG::News::Kind::Failed);
          EXPECT_EQ(lost.mesh, all[finder].match);  // which match, so the game can tell it once
          ASSERT_TRUE(all[finder].match->void_all);
          all[0].session->Leave(tick);
          all[0].session->Leave(tick + 1);
          ASSERT_EQ(all[0].signals.size(), 1u);
          EXPECT_NE(all[0].signals.front().find(R"("room":"abcdef","rev":7)"), std::string::npos);
          EXPECT_TRUE(all[0].receipts.empty());
          if (run == Run::HostedClose)
          {
            ASSERT_TRUE(Saw(R"(yg {"match":0})"));
            EXPECT_TRUE(s_lines.contains(R"("matchVoid":{"reason":"drop")"));
            EXPECT_EQ(s_lines.find("matchVoid"), s_lines.rfind("matchVoid"));
            EXPECT_EQ(s_lines.find(R"({"match":0})"), s_lines.rfind(R"({"match":0})"));
            std::lock_guard lock(s_mutex);
            EXPECT_TRUE(std::ranges::none_of(s_requests, [](const Json& request) {
              return request.get("type") == Json("matchReceipt");
            }));
            return;
          }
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
      // One group receipt. Every seat verified the same all-peer-signed core (the receipt ID)
      // and attaches only its own seat's voucher after it (OMC1 §6).
      ASSERT_EQ(all[0].receipts.size(), 1u);
      const auto core = Core(all[0].receipts.front());
      ASSERT_FALSE(core.empty());
      Omc::Digest id{}, offer_hash{};
      omc_sha256(core.data(), core.size(), id.data());
      omc_sha256(offer.data(), offer.size(), offer_hash.data());
      // HostedNextMatch's second game: another receipt, for the new attempt, in the same room.
      if (!first_receipt.empty())
        EXPECT_FALSE(std::ranges::equal(Core(first_receipt), core));
      for (u8 i = 0; i < n; ++i)
      {
        SCOPED_TRACE(i);
        const auto& peer = all[i];
        ASSERT_TRUE(peer.session->Results().Verified());
        ASSERT_EQ(peer.receipts.size(), 1u);
        EXPECT_EQ(peer.results, 1);
        const auto& bytes = peer.receipts.front();
        EXPECT_TRUE(std::ranges::equal(Core(bytes), core));
        EXPECT_TRUE(std::ranges::equal(peer.session->Results().Verified()->id, id));
        if (!vouched)
          EXPECT_TRUE(bytes == all[0].receipts.front());
        EXPECT_TRUE(peer.signals.empty());
        omc_receipt_v4 receipt{};
        receipt.struct_size = sizeof receipt;
        ASSERT_EQ(omc_receipt_read_v4(&receipt, bytes.data(), bytes.size(), issuer.id), 0);
        EXPECT_EQ(receipt.roster.n_peers, n);
        EXPECT_EQ(receipt.result.final_frame, end);
        if (!hosted)
          continue;

        // Bound to the frozen grant: its T, whose field 9 is H(O) naming room, revision and claim.
        const auto& admission = *peer.match->admission;
        const auto& config = admission.Config();
        const auto ticket = Field(bytes, 4);
        EXPECT_TRUE(std::ranges::equal(
            ticket, std::span(static_cast<const u8*>(config.ticket), config.ticket_len)));
        EXPECT_TRUE(std::ranges::equal(Field(ticket, 9), offer_hash));
        const auto frozen = Parse(offer);
        EXPECT_EQ(frozen.get("room"), Json("abcdef"));
        EXPECT_EQ(frozen.get("revision"), Json(double(private_revision)));
        EXPECT_EQ(frozen.get("claim"), wire_grant.get("claim"));
        EXPECT_EQ(admission.Room(), "abcdef");
        EXPECT_EQ(admission.Revision(), private_revision);
        const auto trust = TrustFor(admission, bytes);
        const auto check = Omc::VerifyReceipt(bytes, trust, peer.session->Lineup());
        ASSERT_TRUE(check.error.empty()) << check.error;
        EXPECT_TRUE(std::ranges::equal(check.receipt.id, id));
        EXPECT_EQ(std::string_view(check.receipt.mode), pool->mode);
        // Per port: the declared team, one placement per team (team 0 has 6 or 7 stocks to 4 or 3).
        ASSERT_EQ(check.receipt.result.n_ports, 4);
        for (const auto& row : std::span(check.receipt.result.ports, 4))
        {
          EXPECT_EQ(row.owner.team_id, pool->teams[row.owner.port]);
          EXPECT_EQ(row.placement, row.owner.team_id == 0 ? 1 : 2);
          if (team_stocks)
            EXPECT_EQ(row.stocks, row.owner.team_id == 0 ? Omc::Test::W5X4B_STOCKS : 0);
        }
        // The hello.omc1 authority is the pinned voucher key: the site's own voucher attributes
        // exactly this seat's port. One that fails a check attributes nothing (`variant`).
        const auto port = static_cast<u8>(owners.find(char('0' + i)));
        const std::string_view why =
            variant == "forged"                         ? "voucher signature" :
            variant == "early" || variant == "expired" ? "voucher not valid at the match start" :
            variant == "stranger"                       ? "voucher issuer or key not pinned" :
                                                          "";
        ASSERT_EQ(trust.voucher_keys.size(), 1u);
        EXPECT_EQ(check.vouchers, vouched ? 1 << port : 0);
        EXPECT_EQ(check.attributed, vouched && why.empty() ? 1 << port : 0);
        EXPECT_EQ(check.unattributed, why);
        // The session's own check, which decided the receipt, pinned the same key.
        const auto* live = peer.session->Results().Checked();
        ASSERT_TRUE(live);
        EXPECT_EQ(live->vouchers, check.vouchers);
        EXPECT_EQ(live->attributed, check.attributed);
        EXPECT_EQ(live->unattributed, why);
        if (!vouched)
          continue;
        std::vector<std::span<const u8>> attached;
        for (const auto& [tag, value] : Fields(bytes))
          if (tag == 16)
            attached.push_back(value);
        ASSERT_EQ(attached.size(), 1u);
        EXPECT_EQ(attached[0][0], port);
        EXPECT_TRUE(std::ranges::equal(attached[0].subspan(1), vouchers[port]));
        // Changed after signing, or moved to another seat's port: the same receipt, no account.
        const auto unattributed = [&](const std::vector<u8>& changed, u8 present) {
          const auto result = Omc::VerifyReceipt(changed, trust, peer.session->Lineup());
          ASSERT_TRUE(result.error.empty()) << result.error;
          EXPECT_TRUE(std::ranges::equal(result.receipt.id, id));
          EXPECT_EQ(result.vouchers, present);
          EXPECT_EQ(result.attributed, 0);
          EXPECT_FALSE(result.unattributed.empty());
        };
        auto forged = bytes;
        forged.back() ^= 1;
        unattributed(forged, static_cast<u8>(1 << port));
        auto moved = bytes;
        const auto other = static_cast<u8>((port + 1) % 4);
        moved[core.size() + 5] = other;
        unattributed(moved, static_cast<u8>(1 << other));
        // Only the list's structure refuses it: the same voucher twice.
        auto twice = bytes;
        twice.insert(twice.end(), bytes.begin() + core.size(), bytes.end());
        EXPECT_EQ(Omc::VerifyReceipt(twice, trust, peer.session->Lineup()).error,
                  "malformed, duplicate or unordered voucher");
      }
      const bool next_match = run == Run::HostedNextMatch || run == Run::HostedResultsVoid ||
                              run == Run::HostedRepeatVoid || run == Run::HostedLeaverVoid;
      if (!next_match || game == 2)
        break;

      // w5x4e: this seat's CPU reported its receipt. Rooms records the result, then takes the
      // room back to its lobby at a newer revision, ready cleared, in the same batch.
      for (int i = 0; i < 1000 && !*all[finder].match->reported; ++i)
        std::this_thread::sleep_for(5ms);
      ASSERT_TRUE(*all[finder].match->reported);
      ASSERT_NO_FATAL_FAILURE(pump());
      first_receipt = all[finder].receipts.front();
      Frame(conn, R"({"t":"result","matchId":)" + Parse(offer).get("matchId").serialize() + "}");
      Frame(conn, lobby(8, {}).serialize());
      // The attempt ends, never the room: no failure, no leave, no close. The seat reports the
      // room back in its lobby and, as its playing host, asks for the next offer there.
      std::vector<Json> kept;
      for (;;)
      {
        Json request;
        {
          std::unique_lock lock(s_mutex);
          ASSERT_TRUE(s_ready.wait_for(lock, 5s, [] { return !s_requests.empty(); }))
              << "no request for the next offer: " << YG::LastRoomFailureForTests();
          request = std::move(s_requests.front());
          s_requests.pop_front();
        }
        const auto type = request.get("type").to_str();
        if (type == "mpRoom")
        {
          kept.push_back(request);
          LocalAnswer(request, "{}");
          continue;
        }
        ASSERT_EQ(type, "netSend") << YG::LastRoomFailureForTests();
        const auto data = Parse(request.get("data").to_str());
        ASSERT_NE(data.get("t"), Json("leave")) << YG::LastRoomFailureForTests();
        if (data.get("t") != Json("omc1-offer"))
        {
          LocalAnswer(request, "{}");  // The first game's last relay frames.
          continue;
        }
        EXPECT_EQ(data, Json(picojson::object{{"t", Json("omc1-offer")}, {"revision", Json(8.)}}));
        LocalAnswer(request, "null");
        break;
      }
      EXPECT_EQ(YG::LastRoomFailureForTests(), "");
      for (const auto& news : YG::Take())
        EXPECT_NE(news.kind, YG::News::Kind::Failed);
      ASSERT_FALSE(kept.empty());
      for (const auto& report : kept)
        EXPECT_EQ(report.get("players"), Json(roster));
      EXPECT_EQ(kept.back().get("code"), Json(code));
      EXPECT_EQ(kept.back().get("revision"), Json(8.));
      EXPECT_EQ(kept.back().get("participants"), Json(seats_by_port));
      EXPECT_EQ(kept.back().get("ready"), Json(false));
      EXPECT_TRUE(kept.back().get("matchId").is<picojson::null>());

      // The next game, on the same socket: a fresh claim and T at the new revision.
      private_revision = 8;
      ASSERT_TRUE(Check(owners, ""));
      grant = wire_grant;
      ASSERT_NE(grant.get("claim"), ready.get("claim"));
      Frame(conn, offer_message(grant).serialize());
      // This is still the first socket. Its periodic ping can fall between the two games.
      sent = next_send();
      ASSERT_EQ(sent.get("type"), Json("netSend"));
      ready = Parse(sent.get("data").to_str());
      ASSERT_EQ(ready.get("t"), Json("ready")) << YG::LastRoomFailureForTests();
      EXPECT_EQ(ready.get("revision"), Json(8.));
      EXPECT_EQ(ready.get("claim"), grant.get("claim"));
      LocalAnswer(sent, "{}");
      Frame(conn, lobby(8, ids).serialize());
      sent = next_send();
      ASSERT_EQ(sent.get("type"), Json("netSend"));
      ASSERT_EQ(Parse(sent.get("data").to_str()), Json(picojson::object{
          {"t", Json("begin")}, {"revision", Json(8.)}, {"claim", grant.get("claim")}}));
      LocalAnswer(sent, "{}");
      auto start = lobby(8, ids).get<picojson::object>();
      start["t"] = Json("start");
      start["matchId"] = Parse(offer).get("matchId");
      start["matchParticipants"] = Json(seats_by_port);
      start["matchConnections"] = Json(ids);
      start["seed"] = Json(456.);
      start["round"] = Json(2.);
      start["omc1"] = grant;
      Frame(conn, Json(start).serialize());
      Frame(conn, commit(grant));
    }
    YG::Leave(YG::MATCH_OVER);
    if (vouched || run == Run::HostedNextMatch)
    {
      // Submit, Reported, then Leave(MATCH_OVER): the receipt was reported, so the room leaves
      // and closes now, not at the report wait.
      const auto closing = UntilClose(5s);
      ASSERT_FALSE(closing.empty());
      EXPECT_TRUE(SaysLeave(closing));
      // No check failed along the way, whatever the vouchers or this seat's clock.
      EXPECT_EQ(YG::LastRoomFailureForTests(), "");
    }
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
                              {}, std::time(nullptr), 16683, 7, 1);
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

TEST(OmcRoomContract, AcceptanceMessage)
{
  using namespace OmcMeshTests;
  omc_identity me{};
  omc_key player{};
  ASSERT_EQ(omc_key_new(&player), 0);
  ASSERT_EQ(omc_identity_new(&me, nullptr), 0);
  me.n_seats = 1;
  ASSERT_EQ(omc_seat_sign(&me.seats[0], &player, OMC_BPP0_PROFILE, me.session.id, 0, 200), 0);
  const auto identity = DoublesIdentity(me, "000102030405060708090a0b0c0d0e0f", std::string(64, '0'), 100);
  ASSERT_TRUE(identity.is<picojson::object>());
  auto signature = Orca::Net::DecodeInlineKeyframe(identity.get("sig").to_str(), 64);
  ASSERT_TRUE(signature);
  constexpr std::string_view expected = "796f7567616d652061636365707431000102030405060708090a0b0c0d0e0f";
  std::array<u8, 31> message;
  for (size_t i = 0; i < message.size(); ++i)
  {
    const auto at = expected.data() + i * 2;
    ASSERT_EQ(std::from_chars(at, at + 2, message[i], 16).ptr, at + 2);
  }
  EXPECT_EQ(omc_verify(me.session.id, "", message.data(), message.size(), signature->data()), 0);
}

TEST(OmcRoomContract, PlayingHostOnPortTwo)
{
  using namespace OmcMeshTests;
  MeshPool pool{};
  pool.teams = {0, 0, 1, 1};
  picojson::array players, seats;
  for (int port = 0; port < 4; ++port)
  {
    const Json id(std::to_string(port));
    players.emplace_back(picojson::object{{"id", id}});
    seats.emplace_back(picojson::object{{"id", id}, {"connectionId", id}, {"slot", Json(double(port))},
        {"port", Json(double(port))}, {"team", Json(double(pool.teams[port]))}, {"localIndex", Json(0.)}});
  }
  const Json state(picojson::object{{"lifecycle", Json("game")}, {"host", Json("2")},
                                    {"players", Json(players)}, {"participants", Json(seats)}});
  const auto live = DoublesRoster::Read(state, pool, "2");
  ASSERT_TRUE(live);
  EXPECT_EQ(live->ids, (std::vector<std::string>{"2", "0", "1", "3"}));
  EXPECT_EQ(Hex(live->roster), "04040401020800010000010200000200000103030001");
  u8 digest[32];
  omc_sha256(live->roster.data(), live->roster.size(), digest);
  EXPECT_EQ(Hex(digest), "6a71a9dd0130b2790fe41a3b023fff79249480b0fffe4df39c4f83b3f5a97bae");
}

TEST(OmcHostedPoolDeathTest, LaunchPaths)
{
  ASSERT_EXIT(RunIsolated(CheckLaunchPaths), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, RoomSwitchQuitOpening)
{
  ASSERT_EXIT(RunIsolated([this] {
    Omc::Test::WithSwitchGame([this] { SwitchRooms(SwitchRun::QuitOpening); });
  }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, RoomSwitchQuitWelcomed)
{
  ASSERT_EXIT(RunIsolated([this] {
    Omc::Test::WithSwitchGame([this] { SwitchRooms(SwitchRun::QuitWelcomed); });
  }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, RoomSwitchPlatformTimeout)
{
  ASSERT_EXIT(RunIsolated([this] {
    Omc::Test::WithSwitchGame([this] { PlatformTimeout(); });
  }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, RoomSwitchRefusedCloseAndLateDirectOpen)
{
  ASSERT_EXIT(RunIsolated([this] {
    Omc::Test::WithSwitchGame([this] { SwitchWithClosingSocket(false); });
  }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, RoomSwitchSilentCloseRecovery)
{
  ASSERT_EXIT(RunIsolated([this] {
    Omc::Test::WithSwitchGame([this] { SwitchWithClosingSocket(true); });
  }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, RoomSwitchFailureAtEachStage)
{
  ASSERT_EXIT(RunIsolated([this] {
    Omc::Test::WithSwitchGame([this] { SwitchRooms(SwitchRun::Stages); });
  }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, RoomSwitchGuestSetupMatchesColdBoot)
{
  ASSERT_EXIT(RunIsolated([this] {
    Omc::Test::WithSwitchGame([this] { SwitchRooms(SwitchRun::Handoffs); });
  }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, RoomSwitchTenRoundTrips)
{
  ASSERT_EXIT(RunIsolated([this] {
    Omc::Test::WithSwitchGame([this] { SwitchRooms(SwitchRun::Trips); });
  }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, RoomSwitchGuestTenRoundTrips)
{
  ASSERT_EXIT(RunIsolated([this] {
    Omc::Test::WithSwitchGame([this] { SwitchRooms(SwitchRun::GuestTrips); });
  }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, RoomSwitchRefusalTimeoutAndWrongHost)
{
  ASSERT_EXIT(RunIsolated([this] {
    Omc::Test::WithSwitchGame([this] { SwitchRooms(SwitchRun::Refusals); });
  }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesOpensPrivateRoom)
{
  for (auto run : {Run::HostedOpen, Run::HostedLaunchOnly})
    ASSERT_EXIT(RunIsolated([&] { PrivateRoom("0123", run); }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesRequiresReservedCode)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedMissingRoom); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedRoomEndsBeforeTheSocketCloses)
{
  for (const char* reason : {"host_left", "host_closed", "unknown", "kicked"})
    ASSERT_EXIT(RunIsolated([this, reason] { PrivateRoom("0123", Run::HostedRoomEnded, reason); }),
                ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesReservedCodeSurvivesReconnect)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedReservedReconnect); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesFreezesFirstDeclarationAcrossRepeatedHello)
{
  for (auto run : {Run::HostedIssuerChange, Run::HostedTeamChange})
    ASSERT_EXIT(RunIsolated([&] { PrivateRoom("0123", run); }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesGuestOfferBeforeDeclaration)
{
  for (auto run : {Run::HostedEarlyOffer, Run::HostedEarlyTimeout, Run::HostedEarlyRefusal})
    ASSERT_EXIT(RunIsolated([&] { PrivateRoom("0123", run); }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesChecksCommittedRosterBeforeMirroring)
{
  for (const auto field : {"host", "revision", "away", "participants", "matchParticipants"})
  {
    SCOPED_TRACE(field);
    ASSERT_EXIT(RunIsolated([&] { PrivateRoom("0123", Run::HostedRoster, field); }),
                ::testing::ExitedWithCode(0), "");
  }
}

TEST_F(OmcLocalMeshDeathTest, HostedStopDrainsDelayedTerminalMirror)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedDelayedStop); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedGenericRejectsOtherModesAndMalformedCodes)
{
  for (const auto& [field, value] : std::vector<std::pair<const char*, const char*>>{
           {"OMC_MODE", "ffa"}, {"OMC_MODE", "teams"}, {"ORCA_ROOM", "short"},
           {"ORCA_ROOM", "abcdefghijklm"}, {"ORCA_ROOM", "ABC123"}, {"ORCA_ROOM", "abc-23"}})
  {
    SCOPED_TRACE(field);
    ASSERT_EXIT(RunIsolated([&] { PrivateRoom("0123", Run::HostedGenericInvalid, field, value); }),
                ::testing::ExitedWithCode(0), "");
  }
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesGuestJoinsPrivateRoom)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedGuest); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesRequiresIndependentDeclaration)
{
  for (auto run : {Run::HostedMalformed, Run::HostedNoAuthority, Run::HostedInvalidCounts})
    ASSERT_EXIT(RunIsolated([&] { PrivateRoom("0123", run); }), ::testing::ExitedWithCode(0), "");
}

// F81: HELLO no longer compares versions in a friend's room, so a room for another Orca, by version
// or by commit, must end at the launch, or at the late declaration of a launch that had none.
TEST_F(OmcLocalMeshDeathTest, HostedDoublesRefusesAnotherBuildsRoom)
{
  for (auto run : {Run::HostedOtherBuild, Run::HostedNoAuthority})
    for (const char* field : {"version", "commit"})
    {
      SCOPED_TRACE(field);
      ASSERT_EXIT(RunIsolated([&] { PrivateRoom("0123", run, field); }),
                  ::testing::ExitedWithCode(0), "");
    }
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesNeverReportsAnotherRoom)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedWrongWelcome); }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, GuestWithoutRoomCannotOpenOne)
{
  ASSERT_EXIT(RunIsolated([] {
                LaunchDoubles();
                SetOption("ORCA_ROOM", "");
                SetOption("ORCA_JOIN", "1");
                EXPECT_TRUE(Online::TakePoolJoinRequest(true)->empty());
                EXPECT_FALSE(Online::TakePoolJoinRequest(true));
              }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesSignedStart)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::Hosted); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesSignedStartFromPortTwo)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("1203", Run::Hosted); }),
              ::testing::ExitedWithCode(0), "");
}

// w5x4 (Orca 0.9.55): signed-in seats each attach their own voucher from playerSeat. All four
// must still verify one all-peer-signed receipt to the end of the match.
TEST_F(OmcLocalMeshDeathTest, HostedDoublesSignedInGroupReceipt)
{
  for (const char* owners : {"0123", "1203"})
    ASSERT_EXIT(RunIsolated([this, owners] { PrivateRoom(owners, Run::HostedVouchers); }),
                ::testing::ExitedWithCode(0), "");
}

// The site checks vouchers itself. One that names the pinned issuer and keyId but another key
// signed, or one not yet valid at the host's start, attributes no account: still one receipt
// for every seat, and no void.
TEST_F(OmcLocalMeshDeathTest, HostedDoublesUnverifiedVoucherKeepsReceipt)
{
  for (const char* change : {"forged", "early", "expired", "stranger"})
  {
    SCOPED_TRACE(change);
    ASSERT_EXIT(RunIsolated([this, change] { PrivateRoom("0123", Run::HostedVouchers, change); }),
                ::testing::ExitedWithCode(0), "");
  }
}

// w5x4d (Orca 0.9.56): seat C's clock ran 1-2 s behind the room's. Rooms sets an offer's
// deadline to its own offer time + 6 h, so C saw it past its now + 6 h, refused the offer and
// left 2-12 ms after it arrived, before voting, 4 of 4 times, without saying why. A seat behind
// the room's clock votes, plays to the end and forms the one group receipt with the others.
TEST_F(OmcLocalMeshDeathTest, HostedDoublesSeatBehindRoomClockPlays)
{
  for (const char* owners : {"0123", "1203"})
  {
    SCOPED_TRACE(owners);
    ASSERT_EXIT(RunIsolated([this, owners] { PrivateRoom(owners, Run::HostedVouchers, "behind"); }),
                ::testing::ExitedWithCode(0), "");
  }
}

// A hosted seat's delegation is asked for once, when the room is joined, and kept. A seat whose
// delegation would end within the commit wait + 60 s must not vote with it: its HELLO at the
// match's start would fail and void the match for all four. It asks for its seat again first,
// then votes with the refreshed one and plays; a refresh that still ends that soon leaves.
TEST_F(OmcLocalMeshDeathTest, HostedDoublesRefreshesExpiringSeatBeforeVoting)
{
  for (const char* variant : {"shortSeat", "shortRefresh"})
  {
    SCOPED_TRACE(variant);
    ASSERT_EXIT(RunIsolated([this, variant] { PrivateRoom("0123", Run::Hosted, variant); }),
                ::testing::ExitedWithCode(0), "");
  }
}

// w5x4b: a 4-stock 2v2 whose losing team drops two stocks across its two players, then more,
// then one player, mid-match plays on to the game's own game set after the team's last stock.
// Only then does each seat finish, and all four form exactly one group receipt; a voucher that
// fails its check still voids nothing.
TEST_F(OmcLocalMeshDeathTest, HostedDoublesTeamStockLossPlaysToTrueEnd)
{
  for (const char* owners : {"0123", "1203"})
    ASSERT_EXIT(RunIsolated([this, owners] { PrivateRoom(owners, Run::HostedTeamStocks); }),
                ::testing::ExitedWithCode(0), "");
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedTeamStocks, "forged"); }),
              ::testing::ExitedWithCode(0), "");
}

// w5x4: the host's matchVoid reached the app after its own room close. A peer's void mid-match
// is provisional in a hosted room (8b9rwcte): the seat stays for rooms' lobby ("lobby"), also
// with rooms' same-revision lobby still playing after the void ("departed") or before it
// ("rooms-first"), and without a lobby leaves at ROOM_SETTLE. Leaving, the finder holds the room until the CPU's void is
// queued, closes it anyway at the bounded wait, and at once before it opens the next room.
TEST_F(OmcLocalMeshDeathTest, HostedPeerVoidReportsBeforeRoomClose)
{
  for (const char* option : {"", "silent", "connect", "lobby", "departed", "rooms-first"})
  {
    SCOPED_TRACE(option);
    ASSERT_EXIT(RunIsolated([this, option] { PrivateRoom("0123", Run::HostedPeerVoid, option); }),
                ::testing::ExitedWithCode(0), "");
  }
}

// w5x4e: after every seat's receipt, rooms records the result and takes the room back to its
// lobby at a newer revision. The reported attempt ends there, the room stays: no failure, leave
// or close, and the next offer at that revision plays a second match to a second receipt on the
// same socket.
TEST_F(OmcLocalMeshDeathTest, HostedDoublesNextMatchInTheSameRoom)
{
  for (const char* owners : {"0123", "1203"})
    ASSERT_EXIT(RunIsolated([this, owners] { PrivateRoom(owners, Run::HostedNextMatch); }),
                ::testing::ExitedWithCode(0), "");
}

// 8b9rwcte, mid-match drop: rooms' lobby at a newer revision while the match still plays, before
// this seat's report, voids it here too, uncounted, and reports that. The seat stays in the room
// (no leave, no close), offers nothing while it is three of four, and offers once it is full.
TEST_F(OmcLocalMeshDeathTest, HostedRevisionDuringTheMatchVoidsAndStays)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedMidMatchRevision); }),
              ::testing::ExitedWithCode(0), "");
}

// 8b9rwcte: rooms committed the next attempt while every game still showed the last result,
// then a guest left. The other seats stay in the room, the host stays host, and nothing fails.
TEST_F(OmcLocalMeshDeathTest, HostedGuestLeavingAfterTheNextCommitKeepsTheRoom)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedResultsVoid); }),
              ::testing::ExitedWithCode(0), "");
}

// 8b9rwcte in the wire's order: the leaving guest's own void_all reaches this seat first, then
// rooms' leave, then its lobby without that guest. The void is provisional: the seat stays, the
// host stays host, no offer at three of four, an offer at four.
TEST_F(OmcLocalMeshDeathTest, HostedGuestLeavingVoidsFirstThenTheLobbyKeepsTheRoom)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedLeaverVoid); }),
              ::testing::ExitedWithCode(0), "");
}

// Rooms' own order for that leave: its lobby at the attempt's revision, still playing and
// without the guest, comes after the guest's void_all ("departed") or before any mesh void
// ("rooms-first"), then its leave and its newer lobby. Same-revision frames are no conflict: the
// seat stays throughout and offers only once the room is full again.
TEST_F(OmcLocalMeshDeathTest, HostedSameRevisionPlayingLobbyKeepsTheRoom)
{
  for (const char* option : {"departed", "rooms-first"})
  {
    SCOPED_TRACE(option);
    ASSERT_EXIT(RunIsolated([this, option] { PrivateRoom("0123", Run::HostedLeaverVoid, option); }),
                ::testing::ExitedWithCode(0), "");
  }
}

// The same, but rooms never sends the lobby: the seat leaves at ROOM_SETTLE, not before.
TEST_F(OmcLocalMeshDeathTest, HostedGuestLeavingWithoutALobbyLeavesAtTheSettle)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedLeaverVoid, "settle"); }),
              ::testing::ExitedWithCode(0), "");
}

// The same, but a conflicting rooms frame comes during the settle: a newer revision that still
// plays, or a welcome for another room. Each fails closed at once.
TEST_F(OmcLocalMeshDeathTest, HostedConflictDuringTheSettleFailsClosed)
{
  for (const char* option : {"playing", "welcome"})
  {
    SCOPED_TRACE(option);
    ASSERT_EXIT(RunIsolated([this, option] { PrivateRoom("0123", Run::HostedLeaverVoid, option); }),
                ::testing::ExitedWithCode(0), "");
  }
}

// The same seat voided twice in a row: it stays in the room, and waits VOID_BACKOFF (no offer at
// 29 s, one at 31 s) before its next offer there, unless someone new joins ("newcomer"). It never
// stops offering for good: as the room's only one to offer it would stall the room (w5x4k). A
// counted result ends the streak ("counted"); a third void in a row leaves the room, saying why
// ("third", ROOM_VOID_LIMIT).
TEST_F(OmcLocalMeshDeathTest, HostedTwoVoidsInARowBackOff)
{
  for (const char* option : {"", "newcomer", "counted", "third"})
  {
    SCOPED_TRACE(option);
    ASSERT_EXIT(RunIsolated([this, option] { PrivateRoom("0123", Run::HostedRepeatVoid, option); }),
                ::testing::ExitedWithCode(0), "");
  }
}

// A match the CPU takes without its card's fingerprint voids with no session. It still reports
// that void, so the room doesn't wait out the bound.
TEST_F(OmcLocalMeshDeathTest, HostedNoFingerprintReportsBeforeRoomClose)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedNoFingerprint); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesChecksOfferBeforeVoting)
{
  for (const auto field :
       {"session", "replay", "rosterHash", "rosterDigest", "code", "deadline", "farDeadline"})
  {
    SCOPED_TRACE(field);
    ASSERT_EXIT(RunIsolated([&] { PrivateRoom("0123", Run::HostedBadProjection, field); }),
                ::testing::ExitedWithCode(0), "");
  }
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesDecodedOfferLimit)
{
  for (auto run : {Run::HostedLimit, Run::HostedOversize})
    ASSERT_EXIT(RunIsolated([&] { PrivateRoom("0123", run); }), ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesGuestReplaysVoteAfterWelcome)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedGuestRewelcome); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesHostBeginsOnUnanimousWelcome)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedHostRewelcome); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesRefusesClaimReuseAfterReseating)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedReuseClaim); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesReseatsDuringVoting)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedReseat); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesHostCloseDropsOnce)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedClose); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesRetriesLostRequest)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedRetry); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesRejectsReboundOffer)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedConflict); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedDoublesRequiresExactGrant)
{
  for (auto run : {Run::HostedChangedPairs, Run::HostedMissingBinding, Run::HostedWrongMachine,
                   Run::HostedWrongRemoteSeat})
    ASSERT_EXIT(RunIsolated([&] { PrivateRoom("0123", run); }), ::testing::ExitedWithCode(0), "");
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
           {"OMC_MAX_LOCAL", "2"}, {"OMC_SEATS", "01"}, {"ORCA_ROOM", "wrong1"}})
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

TEST_F(OmcLocalMeshDeathTest, HostedQuitWithAReportOwedSaysItThenLeavesAndCloses)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedQuitOwed); }),
              ::testing::ExitedWithCode(0), "");
}

TEST_F(OmcLocalMeshDeathTest, HostedQuitToADeafAppEndsAtItsBound)
{
  ASSERT_EXIT(RunIsolated([this] { PrivateRoom("0123", Run::HostedQuitOwed, "deaf"); }),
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

TEST(OmcHostedPoolDeathTest, SearchDuringTheFileCheckSaysSo)
{
  ASSERT_EXIT(RunIsolated(SearchDuringTheFileCheck), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, UnrankedTicketIsByteForByteThe0993One)
{
  ASSERT_EXIT(RunIsolated(UnrankedTicketBytes), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, ACardWithoutAListOpensOnlyUnranked)
{
  ASSERT_EXIT(RunIsolated([] { ModeNotReady(""); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, ACardThatListsUnrankedOpensOnlyUnranked)
{
  ASSERT_EXIT(RunIsolated([] {
                ModeNotReady(
                    R"(,"omcPools":[{"id":"unranked","pool":"omc-0:pplus","players":2}])");
              }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, MenuRowsDoNotInheritPermissionFromTheirPool)
{
  ASSERT_EXIT(RunIsolated([] {
    Launch(POOL, true);
    YG::Start();
    picojson::value hello;
    ASSERT_TRUE(picojson::parse(hello, ModesHello()).empty());
    auto& fields = hello.get<picojson::object>();
    ASSERT_TRUE(picojson::parse(fields["omcMenuModes"],
                               R"(["unknown",null,"direct","room-2v2","cup"])").empty());
    Answer(Next("hello"), hello.serialize());
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (!YG::ModeReady(Omc::OnlineMode::Direct) && std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(5ms);
    for (const auto& row : Omc::ONLINE_MODES)
      EXPECT_EQ(YG::ModeReady(row.mode), row.mode == Omc::OnlineMode::Direct ||
                                            row.mode == Omc::OnlineMode::PrivateTeams ||
                                            row.mode == Omc::OnlineMode::Cup) << row.name;
    using Menu = Omc::JoinPanel::ModeMenu;
    Menu teams{Menu::Level::Create, 1};
    EXPECT_TRUE(teams.Pick());  // No extra question on the old app's list.
    EXPECT_EQ(teams.At(teams.cursor).mode, Omc::OnlineMode::PrivateTeams);
    EXPECT_FALSE(teams.AskJoinSize());
    YG::FindMatch();
    EXPECT_EQ(Failure(), "Not ready yet");
    EXPECT_EQ(s_opened.load(), 0);
  }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, TwoPlayersHereFollowsTeamsAndTheFourthLetterOnlyWhenOffered)
{
  ASSERT_EXIT(RunIsolated([] {
    ASSERT_NO_FATAL_FAILURE(TheListOpensItsModes());
    using Menu = Omc::JoinPanel::ModeMenu;
    Menu menu{Menu::Level::Create};
    menu.Focus(1);
    ASSERT_FALSE(menu.Pick());
    EXPECT_EQ(menu.level, Menu::Level::TeamSize);
    EXPECT_EQ(menu.Count(), 2);
    EXPECT_EQ(menu.At(0).mode, Omc::OnlineMode::PrivateTeams);
    menu.Move(true, true);
    EXPECT_EQ(menu.Label(menu.cursor), "2 PLAYERS HERE");
    ASSERT_TRUE(menu.Pick());
    EXPECT_EQ(menu.At(menu.cursor).mode, Omc::OnlineMode::LocalTeams);
    ASSERT_TRUE(menu.Back());
    EXPECT_EQ(menu.level, Menu::Level::Create);
    EXPECT_EQ(menu.cursor, 1);
    ASSERT_TRUE(menu.AskJoinSize());
    EXPECT_EQ(menu.level, Menu::Level::JoinSize);
    EXPECT_EQ(menu.At(0).mode, Omc::OnlineMode::Room);
    menu.Move(true, true);
    ASSERT_TRUE(menu.Pick());
    EXPECT_EQ(menu.At(menu.cursor).mode, Omc::OnlineMode::LocalTeams);
    ASSERT_TRUE(menu.Back());
    EXPECT_EQ(menu.level, Menu::Level::Friends);
    EXPECT_EQ(menu.cursor, 2);
    EXPECT_EQ(s_opened.load(), 0);
  }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, ACardsListOpensTheModesThisBuildPlays)
{
  ASSERT_EXIT(RunIsolated(TheListOpensItsModes), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, TheOwnCodeIsAskedForOnce)
{
  ASSERT_EXIT(RunIsolated(OwnCodeIsAskedOnce), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, DirectHasASwitchOfItsOwn)
{
  ASSERT_EXIT(RunIsolated([] { ItsSwitchOpensOnly(Omc::OnlineMode::Direct); }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RoomsHaveASwitchOfTheirOwn)
{
  ASSERT_EXIT(RunIsolated([] { ItsSwitchOpensOnly(Omc::OnlineMode::Room); }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, PrivateTeamsHaveASwitchOfTheirOwn)
{
  ASSERT_EXIT(RunIsolated([] { ItsSwitchOpensOnly(Omc::OnlineMode::PrivateTeams); }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, DirectRetryUsesANewSessionAndCancelStopsIt)
{
  ASSERT_EXIT(RunIsolated([] { DirectRetry(false); }), ::testing::ExitedWithCode(0), "");
  ASSERT_EXIT(RunIsolated([] { DirectRetry(true); }), ::testing::ExitedWithCode(0), "");
  ASSERT_EXIT(RunIsolated([] { DirectRetry(false, true); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, DirectAsksAgainUntilItsFriendIsThere)
{
  ASSERT_EXIT(RunIsolated(DirectMeetsItsFriend), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, LocalTeamsRequestsOneAccountAndNeverRedirectsToOnePlayer)
{
  ASSERT_EXIT(RunIsolated([] {
    ASSERT_NO_FATAL_FAILURE(StartModes());
    YG::FindMatch({Omc::OnlineMode::LocalTeams, "YBCD"});
    const auto ticket = Next("mpTicket");
    ExpectModeTicket(ticket, "2v2", "omc-1:pplus-2v2");
    EXPECT_EQ(s_requested_seats.load(), 1);
    EXPECT_EQ(ticket.get("room").to_str(), "YBCD");
    EXPECT_EQ(ticket.get("queue").to_str(), "private");
    EXPECT_EQ(ticket.get("local_players"), picojson::value(2.));
    EXPECT_EQ(ticket.get("lobby").get("maxLocalPlayers"), picojson::value(2.));
    EXPECT_EQ(ticket.get("lobby").get("minPlayers"), picojson::value(4.));
    EXPECT_EQ(ticket.get("omc_player_2").to_str().size(), 64u);
    EXPECT_TRUE(ticket.get("omc_player_2") != ticket.get("omc_player"));
    EXPECT_FALSE(ticket.contains("omc_find_pair"));
    Refuse(ticket, "room_mode.2v2");
    EXPECT_EQ(Failure(), "This room isn't available right now.");
    EXPECT_EQ(s_opened.load(), 0);
    YG::FindMatch({Omc::OnlineMode::PrivateTeams, {}});
    const auto ordinary = Next("mpTicket");
    ASSERT_TRUE(ordinary.contains("create_room"));
    EXPECT_EQ(ordinary.get("local_players"), picojson::value(1.));
    EXPECT_FALSE(ordinary.contains("omc_player_2"));
    Refuse(ordinary, "search_unavailable");
    EXPECT_FALSE(Failure().empty());
    EXPECT_EQ(s_prompts.load(), 0);
    EXPECT_EQ(s_opened.load(), 0);
  }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, OnlyATypedRoomCanFollowOneKnownMode)
{
  ASSERT_EXIT(RunIsolated([] {
    ASSERT_NO_FATAL_FAILURE(StartModes());
    for (const auto* code : {"room_mode", "room_mode.other", "room_mode.ffa.extra"})
    {
      YG::FindMatch({Omc::OnlineMode::Room, "YKFB"});
      Refuse(Next("mpTicket"), code);
      EXPECT_EQ(Failure(), "This room is for another mode.");
    }
    YG::FindMatch({Omc::OnlineMode::Room, "YKFB"});
    Refuse(Next("mpTicket"), "room_mode.ffa");  // No FFA pool in this hello.
    EXPECT_EQ(Failure(), "Not ready yet");
    for (const auto& search : {Omc::OnlineSearch{Omc::OnlineMode::Room, {}},
                               Omc::OnlineSearch{Omc::OnlineMode::Direct, "PLAY#314"}})
    {
      YG::FindMatch(search);
      Refuse(Next("mpTicket"), "room_mode.2v2");
      EXPECT_EQ(Failure(), search.mode == Omc::OnlineMode::Room ?
                               "Rooms aren't available here yet." :
                               "Direct matches aren't available here yet.");
    }
    YG::FindMatch({Omc::OnlineMode::Room, "YKFB"});
    Refuse(Next("mpTicket"), "room_mode.unranked");
    const auto retry = Next("mpTicket");
    ExpectModeTicket(retry, "unranked", POOL);
    EXPECT_EQ(retry.get("room").to_str(), "YKFB");
    EXPECT_FALSE(retry.contains("create_room"));
    Refuse(retry, "room_mode.2v2");
    EXPECT_EQ(Failure(), "This room isn't available right now.");
    EXPECT_EQ(s_opened.load(), 0);
    std::lock_guard lock(s_mutex);
    EXPECT_TRUE(s_requests.empty());
  }), ::testing::ExitedWithCode(0), "");
}

// The card advertises every pool even when the site cannot yet issue private tickets.
static void RefusedPrivateTicket(Omc::OnlineMode mode, bool join, const char* words)
{
  ASSERT_NO_FATAL_FAILURE(StartModes({}, true));
  const auto& info = Omc::Info(mode);
  const bool direct = mode == Omc::OnlineMode::Direct;
  YG::FindMatch({join ? Omc::OnlineMode::Room : mode, join ? "YKFB" : direct ? "PLAY#314" : ""});
  if (join)
  {
    const auto first = Next("mpTicket");
    ASSERT_EQ(first.get("room").to_str(), "YKFB");
    Refuse(first, "room_mode." + std::string(info.ticket_mode));
  }
  const auto ticket = Next("mpTicket");
  ASSERT_EQ(ticket.get("mode").to_str(), info.ticket_mode);
  if (join)
    EXPECT_EQ(ticket.get("room").to_str(), "YKFB");
  else if (direct)
    EXPECT_EQ(ticket.get("direct").to_str(), "PLAY#314");
  else
    EXPECT_EQ(ticket.get("create_room"), picojson::value(true));
  Refuse(ticket, "search_unavailable");
  const auto failed = NewsOf(YG::News::Kind::Failed);
  ASSERT_TRUE(failed);
  EXPECT_EQ(failed->mode, mode);
  EXPECT_EQ(failed->text, words);
  EXPECT_FALSE(failed->queued);
  EXPECT_TRUE(failed->room.empty());
  ASSERT_NO_FATAL_FAILURE(AdvanceFinder(10s));
  EXPECT_FALSE(YG::Searching());
  EXPECT_EQ(s_opened.load(), 0);
  std::lock_guard lock(s_mutex);
  EXPECT_TRUE(s_requests.empty());
}

TEST(OmcHostedPoolDeathTest, RefusedPrivateTeamsCreate)
{
  ASSERT_EXIT(RunIsolated([] {
    RefusedPrivateTicket(Omc::OnlineMode::PrivateTeams, false, "Team rooms aren't available here yet.");
  }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RefusedPrivateTeamsJoin)
{
  ASSERT_EXIT(RunIsolated([] {
    RefusedPrivateTicket(Omc::OnlineMode::PrivateTeams, true, "Team rooms aren't available here yet.");
  }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RefusedPrivateFreeForAllCreate)
{
  ASSERT_EXIT(RunIsolated([] {
    RefusedPrivateTicket(Omc::OnlineMode::RoomFreeForAll, false,
                         "Free-for-all rooms aren't available here yet.");
  }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RefusedPrivateFreeForAllJoin)
{
  ASSERT_EXIT(RunIsolated([] {
    RefusedPrivateTicket(Omc::OnlineMode::RoomFreeForAll, true,
                         "Free-for-all rooms aren't available here yet.");
  }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RefusedPrivateDirect)
{
  ASSERT_EXIT(RunIsolated([] {
    RefusedPrivateTicket(Omc::OnlineMode::Direct, false, "Direct matches aren't available here yet.");
  }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RefusedPrivateSinglesCreate)
{
  ASSERT_EXIT(RunIsolated([] {
    RefusedPrivateTicket(Omc::OnlineMode::Room, false, "Rooms aren't available here yet.");
  }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RefusedPrivateDirectCodeShowsNotReadyWithoutSearching)
{
  ASSERT_EXIT(RunIsolated([] {
    ASSERT_NO_FATAL_FAILURE(StartModes());
    EXPECT_TRUE(YG::OwnCode().empty());
    Refuse(Next("mpCode"), "search_unavailable");
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (Omc::RoomCodes::OwnStatus() == Omc::RoomCodes::Result::Waiting &&
           std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(5ms);
    EXPECT_TRUE(YG::OwnCode().empty());
    EXPECT_EQ(Omc::RoomCodes::Words(Omc::RoomCodes::OwnStatus()), "Not ready yet");
    EXPECT_FALSE(YG::Searching());
    EXPECT_EQ(s_opened.load(), 0);
    std::lock_guard lock(s_mutex);
    EXPECT_TRUE(s_requests.empty());
  }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RefusedPrivateRoomCannotWaitForAReciprocalCode)
{
  ASSERT_EXIT(RunIsolated([] {
    ASSERT_NO_FATAL_FAILURE(StartModes());
    YG::FindMatch({Omc::OnlineMode::Room, "YKFB"});
    Answer(Next("mpTicket"), R"({"code":"waiting"})");
    EXPECT_EQ(Failure(), "Rooms aren't available here yet.");
    EXPECT_EQ(s_opened.load(), 0);
  }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, FirstWelcomeShowsTheRoomOwnerEvenWithoutAPeer)
{
  ASSERT_EXIT(RunIsolated([] {
    ASSERT_NO_FATAL_FAILURE(StartModes());
    YG::FindMatch({Omc::OnlineMode::Room, {}});
    Answer(Next("mpTicket"), R"({"ticket":"e30.fake","create_room":true,"room":"longroom1234",)"
                             R"("room_code":"YKFB"})");
    Answer(Next("netOpen"), R"({"conn":2})");
    EXPECT_TRUE(YG::RoomHostName().empty());
    Send(R"(yg {"push":{"type":"net","conn":2,"event":"open"}})");
    RoomFrame(R"({"t":"welcome","me":"me","host":"me","players":[{"id":"me","name":"Host"}],)"
              R"("room":{"omc":{"v":1}}})");
    const auto wait = [](std::string_view expected) {
      const auto until = std::chrono::steady_clock::now() + 5s;
      while (YG::RoomHostName() != expected && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(5ms);
      EXPECT_EQ(YG::RoomHostName(), expected);
    };
    wait("Host");
    YG::Leave("test over");
    wait("");
  }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, WaitingRoomPingsAndOnlyExtendsItsOwnCode)
{
  const auto run = [] {
    ASSERT_NO_FATAL_FAILURE(StartModes());
    YG::FindMatch({Omc::OnlineMode::Room, {}});
    Answer(Next("mpTicket"), R"({"ticket":"e30.fake","create_room":true,"room":"longroom1234",)"
                             R"("room_code":"KFQB","until":1800001800000})");
    Answer(Next("netOpen"), R"({"conn":2})");
    ASSERT_EQ(YG::RoomCodeUntil("KFQB"), 1800001800000ULL);
    Send(R"(yg {"push":{"type":"net","conn":2,"event":"open"}})");
    RoomFrame(R"({"t":"welcome","me":"me","host":"me","players":[{"id":"me","name":"Host"}],)"
              R"("room":{"omc":{"v":1}}})");
    const auto limit = std::chrono::steady_clock::now() + 5s;
    while (YG::RoomHostName().empty() && std::chrono::steady_clock::now() < limit)
      std::this_thread::sleep_for(5ms);
    ASSERT_EQ(YG::RoomHostName(), "Host");
    YG::Take();
    constexpr auto ping = R"({"t":"ping","at":0})";
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(5s));
    ASSERT_TRUE(WaitSent(ping, 1));
    RoomFrame(R"({"t":"room-code","room_code":"KFQB","until":1800003575000})");
    RoomFrame(R"({"t":"room-code","room_code":"KFQB","until":1800003575000})");
    RoomFrame(R"({"t":"room-code","room_code":"YKFB","until":1800009000000})");
    RoomFrame(R"({"t":"room-code","room_code":"KFQB","until":1800009000000.5})");
    RoomFrame(R"({"t":"room-code","room_code":"KFQB","until":1800001800000})");
    const auto wait = [](u64 expected) {
      const auto until = std::chrono::steady_clock::now() + 5s;
      while (YG::RoomCodeUntil("KFQB") != expected && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(5ms);
      ASSERT_EQ(YG::RoomCodeUntil("KFQB"), expected);
    };
    ASSERT_NO_FATAL_FAILURE(wait(1800003575000ULL));
    // Another renewal after the original half-hour. The connection stays open.
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(31min));
    ASSERT_TRUE(WaitSent(ping, 2));
    RoomFrame(R"({"t":"room-code","room_code":"KFQB","until":1800005400000})");
    ASSERT_NO_FATAL_FAILURE(wait(1800005400000ULL));
    EXPECT_EQ(YG::RoomCodeUntil("YKFB"), 0u);
    EXPECT_EQ(YG::RoomCode(), "KFQB");
    EXPECT_EQ(YG::RoomHostName(), "Host");
    EXPECT_EQ(s_opened.load(), 1);
    EXPECT_TRUE(YG::Take().empty());
    YG::Leave("test over");
    wait(0);
  };
  ASSERT_EXIT(RunIsolated(run), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, AnOwnRoomShowsItsShortCodeAndComesBackByTheLongOne)
{
  ASSERT_EXIT(RunIsolated(OwnRoomIsAFriendsRoom), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, ATicketForTheOpenQueueNeverOpensASocketForAnotherMode)
{
  ASSERT_EXIT(RunIsolated(ATicketForStrangersIsDropped), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, CupCarriesItsSetAndReturnsTheOrganizerDecision)
{
  ASSERT_EXIT(RunIsolated(CupCarriesItsSet), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, TheAppsCupCodeOpensItsBoxOnceInTheMenus)
{
  ASSERT_EXIT(RunIsolated(TheAppsCodeOpensItsBox), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, CupReportStillGoesOnceAfterTheOrganizersWord)
{
  for (const bool dropped : {false, true})
  {
    for (const bool finished : {true, false})
    {
      SCOPED_TRACE(std::string(dropped ? "dropped" : "open") + (finished ? ", finished" : ", unfinished"));
      const auto run = [=] { CupOrganizerBeforeReport(dropped, finished); };
      ASSERT_EXIT(RunIsolated(run), ::testing::ExitedWithCode(0), "");
    }
  }
}

TEST(OmcHostedPoolDeathTest, CupReportGoesOnBesideTheNextSearch)
{
  ASSERT_EXIT(RunIsolated(CupReportGoesOnBesideTheNextSearch), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, CupSaysWhenItsRoomIsGone)
{
  for (const char* answer : {"401: expired", "404 [no_room]"})
  {
    SCOPED_TRACE(answer);
    ASSERT_EXIT(RunIsolated([answer] { CupRoomGone(answer); }), ::testing::ExitedWithCode(0), "");
  }
}

TEST(OmcHostedPoolDeathTest, RankedFailedStartLeavesOnceAndWaitsForLateVoid)
{
  ASSERT_EXIT(RunIsolated([] { RankedStartExit(StartExit::Late); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RankedFailedStartStopsWaitingWithoutResult)
{
  ASSERT_EXIT(RunIsolated([] { RankedStartExit(StartExit::Never); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RankedFailedStartWhileReopeningLeavesOnceOnWelcome)
{
  ASSERT_EXIT(RunIsolated([] { RankedStartExit(StartExit::Reopening); }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RankedPlayerQuitStillSendsAbort)
{
  ASSERT_EXIT(RunIsolated([] { RankedStartExit(StartExit::Quit); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RankedCarriesItsSetAndReportsItAgainAfterADrop)
{
  ASSERT_EXIT(RunIsolated(RankedCarriesItsSet), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, AWrongPcClockNeverRefusesASetOrLosesItsReport)
{
  for (const auto ahead : {16min, 120min, -120min})
  {
    for (const int kind : {0, 1, 2})  // Ranked, a new cup match, a returning cup player
    {
      SCOPED_TRACE(std::to_string(ahead.count()) + " min ahead, kind " + std::to_string(kind));
      const auto run = [ahead, kind] {
        SetWithAWrongClock(kind ? Omc::OnlineMode::Cup : Omc::OnlineMode::Ranked, ahead, kind == 2);
      };
      ASSERT_EXIT(RunIsolated(run), ::testing::ExitedWithCode(0), "");
    }
  }
}

TEST(OmcHostedPoolDeathTest, RankedRetriesBusyAndUnreadableThenStopsOnExpiredTicket)
{
  ASSERT_EXIT(RunIsolated([] { RankedRoomRefusal("401: expired"); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RankedStopsOnMissingRoomAfterTheGame)
{
  ASSERT_EXIT(RunIsolated([] { RankedRoomRefusal("404 [no_room]: gone"); }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RankedNetworkDropsStopRetryingAfterThreeHours)
{
  ASSERT_EXIT(RunIsolated([] { RankedRoomRefusal(nullptr); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RankedRejectsAnUnprovenSeatWithoutAccepting)
{
  ASSERT_EXIT(RunIsolated(RankedNeedsProof), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RankedWaitsForTheCardBeforeAskingForATicket)
{
  ASSERT_EXIT(RunIsolated([] { RankedWaitsForCard(false, true); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RankedCardWaitIsCancellable)
{
  ASSERT_EXIT(RunIsolated([] { RankedWaitsForCard(true, true); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RankedStopsIfTheCardCannotBeRead)
{
  ASSERT_EXIT(RunIsolated([] { RankedWaitsForCard(false, false); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, PrivateSearchWaitsForCardAndNeverMintsWithoutIt)
{
  const auto run = [] {
    std::promise<std::string> card;
    ASSERT_NO_FATAL_FAILURE(StartModes(card.get_future().share()));
    YG::FindMatch({Omc::OnlineMode::Direct, "PLAY#314"});
    ASSERT_TRUE(NewsOf(YG::News::Kind::Status));
    ASSERT_NO_FATAL_FAILURE(AdvanceFinder(10s));
    EXPECT_EQ(s_players.load(), 0);
    card.set_value("");
    EXPECT_EQ(Failure(), "Couldn't check your game files. Try again.");
    YG::FindMatch({Omc::OnlineMode::Room, "YKFB"});
    EXPECT_EQ(Failure(), "Couldn't check your game files. Try again.");
    YG::FindMatch({Omc::OnlineMode::PrivateTeams, {}});
    EXPECT_EQ(Failure(), "Couldn't check your game files. Try again.");
    Online::RequestJoin("match1");
    EXPECT_EQ(Failure(), "Couldn't check your game files. Try again.");
    EXPECT_EQ(s_players.load(), 0);
    std::lock_guard lock(s_mutex);
    EXPECT_TRUE(s_requests.empty());
  };
  ASSERT_EXIT(RunIsolated(run), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, TicketVersionRefusalsShowServiceTextAndStop)
{
  ASSERT_EXIT(RunIsolated([] {
    ASSERT_NO_FATAL_FAILURE(StartModes());
    const auto check = [](Omc::OnlineSearch search, std::string code, std::string text) {
      YG::FindMatch(search);
      const auto ticket = Next("mpTicket");
      ASSERT_EQ(ticket.get("omc_fingerprint").to_str(), CARD);
      Send("yg {\"re\":" + ticket.get("id").serialize() +
           ",\"ok\":false,\"error\":" + picojson::value(text).serialize() +
           ",\"code\":" + picojson::value(code).serialize() + "}");
      EXPECT_EQ(Failure(), text);
      ASSERT_NO_FATAL_FAILURE(AdvanceFinder(10s));
      EXPECT_EQ(s_opened.load(), 0);
      std::lock_guard lock(s_mutex);
      EXPECT_TRUE(s_requests.empty());
    };
    check({Omc::OnlineMode::Room, {}}, "missing_fingerprint", "Couldn't check your game files. Try again.");
    check({Omc::OnlineMode::Room, "YKFB"}, "unsupported_version", "Update your game to play this mode.");
    check({Omc::OnlineMode::Direct, "PLAY#314"}, "build_mismatch", "Your game version differs from the host's.");
    check({Omc::OnlineMode::PrivateTeams, {}}, "unsupported_version", "Update this copy first.");
  }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, TeamsLinkSurvivesRenewalAndNewSearchUntilVersionRefusal)
{
  for (const bool advertised : {false, true})
    ASSERT_EXIT(RunIsolated([advertised] { TeamsLinkOnEverySearch(advertised); }),
                ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, OtherVersionNoticeUpdatesClearsAndStillAccepts)
{
  const auto run = [] {
    ASSERT_NO_FATAL_FAILURE(StartModes());
    int conn = 0;
    for (auto mode : {Omc::OnlineMode::Ranked, Omc::OnlineMode::Unranked})
    {
      const bool ranked = mode == Omc::OnlineMode::Ranked;
      YG::FindMatch({mode, {}});
      Answer(Next("mpTicket"), ranked ? R"({"ticket":"e30.fake","mode":"bo3","bo3":true})" :
                                        R"({"ticket":"e30.fake","mode":"unranked"})");
      const auto open = Next("netOpen");
      ++conn;
      Answer(open, "{\"conn\":" + std::to_string(conn) + "}");
      Send(R"(yg {"push":{"type":"net","conn":)" + std::to_string(conn) + R"(,"event":"open"}})");
      const auto notice = [conn](const char* key, double others, const char* text) {
        QueueFrame(conn, {{key, picojson::value("notice")}, {"code", picojson::value("other_version")},
                          {"others", picojson::value(others)}});
        const auto news = NewsOf(YG::News::Kind::VersionNotice);
        ASSERT_TRUE(news);
        EXPECT_EQ(news->text, text);
      };
      const char* text = "Players are searching on another version. Check for updates.";
      notice("type", 1, text);
      notice("type", 0, "");
      notice("t", 3, text);
      notice("t", 0, "");
      notice("type", 1, text);
      {
        std::lock_guard lock(s_mutex);
        s_sent_data.clear();
      }
      QueueFrame(conn, {{"type", picojson::value("proposal")}, {"id", picojson::value(PROPOSAL_ID)},
                        {"mode", picojson::value(ranked ? "bo3" : "unranked")}});
      ASSERT_TRUE(Sent("accept"));
      auto go = Go({});
      if (ranked)
      {
        go["set"] = RankedGrant();
        go["ticket"] = picojson::value("e30.room");
      }
      QueueFrame(conn, go);
      const auto cleared = NewsOf(YG::News::Kind::VersionNotice);
      ASSERT_TRUE(cleared);
      EXPECT_TRUE(cleared->text.empty());
      Answer(Next("netOpen"), "{\"conn\":" + std::to_string(++conn) + "}");
      YG::Leave("test over");
      ASSERT_NO_FATAL_FAILURE(AdvanceFinder(1s));
    }
  };
  ASSERT_EXIT(RunIsolated(run), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RankedNeverStartsWithoutASet)
{
  ASSERT_EXIT(RunIsolated(RankedNeedsItsSet), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RankedNeverUsesTheSearchTicketForTheRoom)
{
  ASSERT_EXIT(RunIsolated(RankedNeedsRoomTicket), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, UnrankedKeepsItsTicketAndRenewal)
{
  ASSERT_EXIT(RunIsolated(UnrankedKeepsSearchTicket), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, UpdateRequiredEndsEverySearch)
{
  ASSERT_EXIT(RunIsolated([] { OutOfDateEndsEverySearch("update_required"); }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, OldBuildEndsEverySearch)
{
  ASSERT_EXIT(RunIsolated([] { OutOfDateEndsEverySearch("old_build"); }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, BuildReplacedEndsEverySearch)
{
  ASSERT_EXIT(RunIsolated([] { OutOfDateEndsEverySearch("build_replaced"); }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, AppNotReadyIsAskedThreeTimesThenEnds)
{
  ASSERT_EXIT(RunIsolated(AnAppThatIsNotReadyIsAskedThreeTimes), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, AppNotReadyStopsAtCancel)
{
  ASSERT_EXIT(RunIsolated(CancelStopsAskingAnAppThatIsNotReady), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, NewerVersionIsSaidOnceAndTheSearchGoesOn)
{
  ASSERT_EXIT(RunIsolated(ANewerVersionIsSaidOnce), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, NoBrokerSaysWhy)
{
  ASSERT_EXIT(RunIsolated([] { NoWayOnline(true); }), ::testing::ExitedWithCode(0), "");
  ASSERT_EXIT(RunIsolated([] { NoWayOnline(false); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, OrcaOutdatedKeepsTheSitesWords)
{
  ASSERT_EXIT(RunIsolated(AnOutdatedOrcaKeepsTheSitesWords), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, ARefusedRenewalKeepsTheMatch)
{
  for (const char* code : {"update_required", "old_build", "build_replaced", "app_not_ready"})
  {
    ASSERT_EXIT(RunIsolated([code] { ARefusedRenewalKeepsTheMatch(code); }),
                ::testing::ExitedWithCode(0), "") << code;
  }
}

TEST(OmcHostedPoolDeathTest, WithoutTheAppTheSiteSaysWhetherANewerVersionIsOut)
{
  struct Case { int status; const char* body; bool newer; };
  for (const Case c : {Case{200, R"({"current":false})", true}, Case{410, "", true},
                       Case{200, R"({"current":true})", false}, Case{200, "{}", false},
                       Case{404, R"({"error":"Unknown build"})", false}, Case{503, "", false},
                       Case{0, "", false}})
  {
    ASSERT_EXIT(RunIsolated([c] { ACopyWithoutTheAppAsksTheSite(c.status, c.body, c.newer); }),
                ::testing::ExitedWithCode(0), "") << c.status << c.body;
  }
}

TEST(OmcHostedPoolDeathTest, ExpiredSearchRenewsSilentlyUnlessTheReplacementExpiresTooSoon)
{
  ASSERT_EXIT(RunIsolated([] { SearchExpiry(false, false); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, CancelStopsTheDelayedSearchRenewal)
{
  ASSERT_EXIT(RunIsolated([] { SearchExpiry(true, false); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, OtherSearchErrorsDoNotRenew)
{
  ASSERT_EXIT(RunIsolated([] { SearchExpiry(false, true); }), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, TheMenusTeamsSearchNamesNoPageAndNoRoom)
{
  ASSERT_EXIT(RunIsolated(TeamsSearchWithoutAPage), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, ASearchKeepsItsCodesOutOfTheLog)
{
  RunInAFreshProgram();
  ASSERT_EXIT(RunIsolated([] {
                KeepsOutOfTheLog(
                    [] {
                      RankedCarriesItsSet();
                      YG::Leave("test over");
                    },
                    {"e30.search", "e30.second", "match1", "match2"});
              }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, ARoomByCodeKeepsItsCodesOutOfTheLog)
{
  RunInAFreshProgram();
  ASSERT_EXIT(RunIsolated([] {
                KeepsOutOfTheLog(
                    [] {
                      MeetInARoom({Omc::OnlineMode::Room, "KF7B"},
                                  R"({"ticket":"e30.fake","room":"longroom1234","mode":"unranked",)"
                                  R"("room_code":"KF7B"})");
                    },
                    {"KF7B", "longroom1234", "e30.fake", "fake-code"});
              }),
              ::testing::ExitedWithCode(0), "");
}

// A test copy may write the code its room was made with, and nothing else of the room's.
TEST(OmcHostedPoolDeathTest, ATestCopyLogsItsRoomsCode)
{
  RunInAFreshProgram();
  ASSERT_EXIT(RunIsolated([] {
                SetOption("ORCA_TEST_COMMANDS", "room_code");
                KeepsOutOfTheLog(
                    [] {
                      MeetInARoom({Omc::OnlineMode::Room, "KF7B"},
                                  R"({"ticket":"e30.fake","room":"longroom1234","mode":"unranked",)"
                                  R"("room_code":"KF7B"})");
                    },
                    {"longroom1234", "e30.fake", "fake-code"});
                std::lock_guard lock(s_log_mutex);
                EXPECT_NE(s_log.find("this room's code is KF7B"), std::string::npos);
              }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, ADirectMatchKeepsItsCodesOutOfTheLog)
{
  RunInAFreshProgram();
  ASSERT_EXIT(RunIsolated([] {
                KeepsOutOfTheLog(
                    [] {
                      MeetInARoom({Omc::OnlineMode::Direct, "PLAY#314"},
                                  R"({"ticket":"e30.fake","room":"longroom1234","mode":"unranked",)"
                                  R"("direct_code":true})");
                    },
                    {"PLAY#314", "longroom1234", "e30.fake", "fake-code"});
              }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, AFriendWatchesOnlyOnTheRoomsWordAndNoAddressIsLogged)
{
  RunInAFreshProgram();
  ASSERT_EXIT(RunIsolated([] {
                KeepsOutOfTheLog(AFriendWatchesTheRoom,
                                 {"api/omc/live", "KF7B", "longroom1234", "e30.fake"});
              }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, WarmSearchStartsImmediatelyAndStopsOnFailure)
{
  ASSERT_EXIT(RunIsolated(WarmSearchFailure), ::testing::ExitedWithCode(0), "");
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

// The app advertises netBroker.direct: the hosted copy attaches, opens a link to its peer and
// plays over it. Without the advertisement (FullMatchOverRoomRelay) no direct call goes out.
TEST(OmcHostedPoolDeathTest, DirectLinkWhenTheAppAdvertisesOne)
{
  ASSERT_EXIT(RunIsolated(CheckHostedDirectLink), ::testing::ExitedWithCode(0), "");
}

// ORCA_TEST_COMMANDS=no_direct still sends a staging build's hosted match through the room relay
// (its link came up and it answers NO). A production build ignores the switch: the link carries it.
TEST(OmcHostedPoolDeathTest, TestNoDirectSwitch)
{
  ASSERT_EXIT(RunIsolated(CheckHostedTestNoDirect), ::testing::ExitedWithCode(0), "");
}

// An app that advertises direct and refuses the attach costs one call: the match takes the relay.
TEST(OmcHostedPoolDeathTest, RefusedDirectAttachTakesTheRoomRelay)
{
  ASSERT_EXIT(RunIsolated(CheckHostedRefusedLink), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, AcceptProvesTheSeatAndTheGoTicketRidesInIt)
{
  ASSERT_EXIT(RunIsolated(CheckAcceptProof), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, GoTicketOnlyForTheAcceptedProposal)
{
  ASSERT_EXIT(RunIsolated([] { CheckGoTicketOnlyForTheAcceptedProposal(false); }),
              ::testing::ExitedWithCode(0), "");
  ASSERT_EXIT(RunIsolated([] { CheckGoTicketOnlyForTheAcceptedProposal(true); }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, RequeueForgetsTheGoTicket)
{
  ASSERT_EXIT(RunIsolated(CheckTicketClearedOnRequeue), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, IdleSearchStopsAfterTwoLocalTimeouts)
{
  ASSERT_EXIT(RunIsolated([] { Omc::Test::WithSwitchGame([] { CheckIdleSearch(false); }); }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, IdleSearchCancelsPendingSearchAndRefusesLatePairing)
{
  ASSERT_EXIT(RunIsolated([] { Omc::Test::WithSwitchGame([] { CheckIdleSearch(true); }); }),
              ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, MissingProofStillMatches)
{
  ASSERT_EXIT(RunIsolated(CheckMissingProofStillMatches), ::testing::ExitedWithCode(0), "");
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

TEST(OmcHostedPoolDeathTest, AFailedReturnToTheLobbyIsMarked)
{
  ASSERT_EXIT(RunIsolated(CheckFailedReturnIsMarked), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, OldHostCannotFallBack)
{
  ASSERT_EXIT(RunIsolated(CheckOldHost), ::testing::ExitedWithCode(0), "");
}

TEST(OmcHostedPoolDeathTest, PoolGrammarOwnershipAndDelayProfiles)
{
  ASSERT_EXIT(RunIsolated(CheckPoolsAndDelay), ::testing::ExitedWithCode(0), "");
}
