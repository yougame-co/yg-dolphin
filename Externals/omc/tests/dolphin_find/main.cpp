// Exercise Find's real option handling with a local driver and online-library mock.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKit.h"
#include "OmcKitFind.h"
#include "OmcKitPacing.h"
#include "OmcKitMenu.h"
#include "OmcKitEvents.h"
#include "OmcKitSession.h"
#include "VideoCommon/OnScreenDisplay.h"
#include <filesystem>
#include <chrono>
#include <thread>
#include <fstream>
#include <utility>
#include "../../src/evidence.h"
#include "yougame_online.h"

static bool ready;
static OmcKit::DriverState driver = OmcKit::DriverState::Idle;
static int event, attempts;
static yg_match_event reply;
static std::string notice, handed_over;
static std::string build = "display label 0.2.52";
static bool important;
static void Reply(int kind, const char* phase = "", const char* text = "")
{
  event = kind;
  std::snprintf(reply.phase, sizeof reply.phase, "%s", phase);
  std::snprintf(reply.text, sizeof reply.text, "%s", text);
  OmcKitFind::Poll();
}
static std::string mode, request;
static OmcKit::Admission keys{"toy@0", std::string(64, 'a'), "net-1"};

const yg_match_api* yg_online_match()
{
  static const yg_match_api api{
      [](yg_match_event* out, omc_link*) {
        *out = event ? reply : yg_match_event{};
        return std::exchange(event, 0);
      },
      [](const char* name, const char* options) {
        ++attempts;
        mode = name;
        request = options;
      }};
  return &api;
}

namespace OmcKit
{
bool Watching() { return false; }
bool Attached() { return false; }
void Detach() {}
Launch PlayReplay(const std::filesystem::path&) { return Launch::Error; }
Admission QueueAdmission() { return ready ? keys : Admission{}; }
bool InMatch() { return driver != DriverState::Idle && driver != DriverState::Over; }
DriverState State() { return driver; }
std::string StatusLine() { return InMatch() ? "Connected" : "The other player left"; }
void Leave() { driver = DriverState::Over; }
std::string Build() { return build; }
bool HasDriver() { return ready; }
bool JoinCode(const std::string&, std::string*) { return false; }
std::string DataDir()
{
  static const std::string path = [] {
    char id[33] = {};
    omc_random_id(id);
    return std::string("search-test-") + id;
  }();
  return path;
}
bool Matched(const void*, size_t, const omc_link*, const Admission* queued, const std::string& journal)
{
  if (!queued || *queued != keys)
    return false;
  handed_over = journal;
  driver = DriverState::Meeting;
  return true;
}
}  // namespace OmcKit

static bool Has(const std::string& text)
{
  return request.find(text) != std::string::npos;
}

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "Failed at %d: %s\n", __LINE__, #x); return 1; } } while (0)
static void Advance(int seconds)
{
  MockClock::time += std::chrono::seconds(seconds);
  OmcKitFind::Poll();
}

// Probe both ends of the jitter window without assuming a particular random draw.
static bool RetriedWithin(int seconds)
{
  const int before = attempts;
  MockClock::time += std::chrono::milliseconds(750 * seconds - 1);
  OmcKitFind::Poll();
  if (attempts != before || !OmcKitFind::Searching())
    return false;
  MockClock::time += std::chrono::milliseconds(500 * seconds + 1);
  OmcKitFind::Poll();
  return attempts == before + 1;
}

static int SearchTests()
{
  using namespace OmcKitFind;
  using OmcKitMenu::Phase;
  ready = true;
  OmcKitMenu::Search("duo", true, 2);
  CHECK(State() == SearchState::Searching && attempts == 1);
  for (int delay : {1, 2, 4})
  {
    Reply(YG_MATCH_FAILED, "idle", "Couldn't reach YouGame. Check your connection.");
    CHECK(Searching() && OmcKitMenu::State().phase == Phase::Searching);
    CHECK(RetriedWithin(delay) && Has("duo") && Has("ranked") && Has("\"seats\":2"));
  }
  ready = false;
  Reply(YG_MATCH_READY);
  CHECK(State() == SearchState::Matched && Searching());
  ready = true;
  Poll();
  CHECK(State() == SearchState::Linking && OmcKitMenu::State().phase == Phase::Connected);
  CHECK(handed_over.starts_with("search retry=1 delay_ms="));
  CHECK(handed_over.find("\nsearch retry=3 delay_ms=") != std::string::npos);
  CHECK(handed_over.find("YouGame") == std::string::npos);
  driver = OmcKit::DriverState::Playing;
  Poll();
  CHECK(State() == SearchState::Playing);
  OmcKit::Leave();
  Poll();
  CHECK(State() == SearchState::Ended && OmcKitMenu::State().phase == Phase::Idle);
  Poll();
  CHECK(State() == SearchState::Idle);
  OmcKitMenu::Search("duo");
  CHECK(attempts == 5 && Searching());
  Advance(59);
  CHECK(!cancels);
  Reply(YG_MATCH_STATUS, "waiting");
  Advance(59);
  CHECK(!cancels);
  Advance(1);
  CHECK(cancels == 1 && attempts == 5);
  CHECK(RetriedWithin(1) && attempts == 6);
  Reply(YG_MATCH_FAILED, "transient");
  OmcKitMenu::Stop();
  Advance(600);
  CHECK(attempts == 6 && State() == SearchState::Idle);
  CHECK(Find());
  Reply(YG_MATCH_STATUS, "signing_in");
  Advance(120);
  CHECK(cancels == 1);
  Reply(YG_MATCH_STATUS, "waiting");
  for (int delay : {1, 2, 4, 8, 16, 32, 60})
  {
    Reply(YG_MATCH_FAILED, "transient", "Offline");
    CHECK(RetriedWithin(delay));
  }
  Reply(YG_MATCH_FAILED, "transient", "Still offline");
  Advance(600);
  CHECK(attempts == 14 && !Searching() && LastResult().text == "Still offline");
  OmcKitMenu::Search("duo");
  Reply(YG_MATCH_FAILED, "refused", "This pool is closed");
  CHECK(OmcKitMenu::State().phase == Phase::Failed && OmcKitMenu::State().text == "This pool is closed");
  CHECK(Find());
  status_json = R"({"code":"unreachable"})";
  Reply(YG_MATCH_FAILED, "refused", "Offline");
  CHECK(RetriedWithin(1));
  status_json = R"({"code":"refused"})";
  Reply(YG_MATCH_FAILED, "idle", "This pool is closed");
  CHECK(!Searching() && LastResult().result == OMC_SEARCH_FAILED);
  status_json.clear();
  CHECK(Find());
  Reply(YG_MATCH_FAILED, "queue", "guest queue refused: 0 unreachable");
  CHECK(RetriedWithin(1));
  Cancel();
  return 0;
}

static int PhaseTests()
{
  using namespace OmcKitFind;
  ready = true;
  OmcKitMenu::Search("duo");
  Reply(YG_MATCH_STATUS, "waiting");
  Advance(50);
  Reply(YG_MATCH_STATUS, "room");
  Advance(10);
  CHECK(Searching() && cancels == 0);
  Advance(60);  // still linking, even past 60 seconds since the last status
  CHECK(Searching() && cancels == 0 && attempts == 1);
  for (const char* phase : {"connecting", "linking"})
  {
    Reply(YG_MATCH_STATUS, phase);
    Advance(61);
    CHECK(Searching() && cancels == 0 && attempts == 1);
  }
  Reply(YG_MATCH_READY);
  CHECK(State() == SearchState::Linking);
  OmcKit::Leave();
  Poll();
  CHECK(JoinRoom("abc123"));
  Reply(YG_MATCH_STATUS, "room");
  Advance(60);
  CHECK(cancels == 1 && !Searching() && LastResult().text.find("Nobody") != std::string::npos);
  CHECK(JoinRoom("abc123"));
  Advance(50);
  Reply(YG_MATCH_STATUS, "connecting");
  Advance(61);
  CHECK(cancels == 1 && Searching());
  Cancel();
  CHECK(Find("invite"));
  Reply(YG_MATCH_STATUS, "invite");
  CHECK(Searching());
  Reply(YG_MATCH_STATUS, "idle");
  CHECK(State() == SearchState::Ended && LastResult().result == OMC_CANCELLED);
  CHECK(OmcKitMenu::State().phase == OmcKitMenu::Phase::Idle);
  Advance(600);
  CHECK(State() == SearchState::Idle && cancels == 2 && attempts == 4);
  return 0;
}

static int OutcomeTests()
{
  using namespace OmcKitFind;
  ready = true;
  OmcKitMenu::Search("unranked");
  Reply(YG_MATCH_STATUS, "queue");
  Reply(YG_MATCH_STATUS, "queue");
  CHECK(LastResult().result == OMC_NONE);
  for (const char* phase : {"proposed", "room", "linking"})
  {
    Reply(YG_MATCH_STATUS, phase);
    CHECK(LastResult().result == OMC_NONE);
    Reply(YG_MATCH_STATUS, "queue", "Searching");
    CHECK(Searching() && attempts == 1 && cancels == 0);
    CHECK(LastResult().result == OMC_PEER_LEFT && LastResult().reason == "peer_left");
    CHECK(OmcKitMenu::State().outcome.result == OMC_PEER_LEFT);
    CHECK(LastResult().text == omc_left_text("quit"));
    ClearResult();
  }
  Cancel();
  CHECK(LastResult().result == OMC_CANCELLED && LastResult().reason == "cancelled");
  CHECK(Find());
  Reply(YG_MATCH_FAILED, "refused");
  CHECK(LastResult().result == OMC_SEARCH_FAILED && LastResult().reason == "failed");
  CHECK(Find());
  Reply(YG_MATCH_STATUS, "proposed");
  Reply(YG_MATCH_STATUS, "queue");
  Reply(YG_MATCH_READY);
  CHECK(LastResult().result == OMC_NONE && State() == SearchState::Linking);
  // Lose the link without ever entering Playing. Poll can see only the final state.
  std::any setup;
  OmcKit::detail::DriverNote("over", "left:unreachable", false, {}, setup);
  driver = OmcKit::DriverState::Over;
  Poll();
  CHECK(State() == SearchState::Ended && LastResult().result == OMC_MATCH_ENDED);
  CHECK(LastResult().reason == "unreachable" && LastResult().text == omc_left_text("unreachable"));
  Poll();
  CHECK(State() == SearchState::Idle && LastResult().reason == "unreachable");
  CHECK(Find() && LastResult().result == OMC_NONE);
  Cancel();
  return 0;
}

static int NoticeTests()
{
  using namespace OmcKitFind;
  using OmcKit::GameSession::Dispatch;
  static Result kind;
  static int calls;
  static std::string line;
  const auto show = [](Result result, const std::string& text) {
    kind = result;
    line = text;
    ++calls;
  };
  ready = true;
  CHECK(Find());
  Reply(YG_MATCH_STATUS, "proposed");
  Reply(YG_MATCH_STATUS, "queue");
  CHECK(!Dispatch(driver, show) && calls == 1 && kind == OMC_PEER_LEFT && Searching());
  CHECK(line == omc_left_text("quit") && !Dispatch(driver, show) && calls == 1);
  Cancel();
  CHECK(!Dispatch(driver, show) && calls == 2 && kind == OMC_CANCELLED && !line.empty());
  CHECK(Find());
  Reply(YG_MATCH_FAILED, "refused", "Try later");
  CHECK(!Dispatch(driver, show) && calls == 3 && kind == OMC_SEARCH_FAILED && !line.empty());
  CHECK(Find());
  Reply(YG_MATCH_READY);
  std::any setup;
  OmcKit::detail::DriverNote("over", "left:unreachable", false, {}, setup);
  driver = OmcKit::DriverState::Over;
  CHECK(Dispatch(driver, show) && calls == 3);
  Poll();
  CHECK(!Dispatch(driver, show) && calls == 4 && kind == OMC_MATCH_ENDED);
  CHECK(line == omc_left_text("unreachable") && !Dispatch(driver, show) && calls == 4);
  return 0;
}

static int UpdateTests()
{
  using namespace OmcKitFind;
  ready = true;
  SetNotice([](void*, const char* text, bool flag) { notice = text; important = flag; }, nullptr);
  const std::string expected = "Update to play online: you have 0.2.52, 0.2.53 or newer is needed";
  OmcKitMenu::Search("unranked");
  status_json = R"({"code":"update_required","current_version":"0.2.52","minimum_version":"0.2.53"})";
  Reply(YG_MATCH_FAILED, "transient", "guest queue refused: 0 unreachable");
  Advance(600);
  CHECK(attempts == 1 && !Searching() && LastResult().result == OMC_UPDATE_REQUIRED);
  CHECK(LastResult().current_version == "0.2.52" && LastResult().minimum_version == "0.2.53");
  CHECK(important && notice == expected && OSD::last == expected);
  const auto folder = std::filesystem::path(OmcKit::DataDir()) / "Matches";
  std::filesystem::path published;
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (published.empty() && std::chrono::steady_clock::now() < until)
  {
    if (std::filesystem::is_directory(folder))
      for (const auto& file : std::filesystem::directory_iterator(folder))
        if (file.path().extension() == ".log")
          published = file.path();
    if (published.empty())
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  CHECK(!published.empty());
  std::ifstream journal(published);
  std::string line;
  CHECK(std::getline(journal, line) && line == "search outcome=update_required");
  CHECK(!std::getline(journal, line));  // no raw failure text or status JSON
  CHECK(OmcKitMenu::State().phase == OmcKitMenu::Phase::Failed && OmcKitMenu::State().text == expected);
  OmcKitMenu::WaitForCode();
  CHECK(OmcKitMenu::State().phase == OmcKitMenu::Phase::Searching);
  CHECK(JoinRoom("abc123"));
  status_json.clear();
  Reply(YG_MATCH_FAILED, "update_required", R"({"current_version":"0.2.52","min_version":"0.2.53"})");
  CHECK(OmcKitMenu::State().text == expected && LastResult().result == OMC_UPDATE_REQUIRED);
  CHECK(Find());
  Reply(YG_MATCH_FAILED, "queue", "guest queue refused: 426 Update required: 0.2.53");
  Advance(600);
  CHECK(attempts == 3 && LastResult().result == OMC_UPDATE_REQUIRED && notice == expected);
  CHECK(Find());
  Reply(YG_MATCH_STATUS, "update_required", "0.2.53");
  Advance(600);
  CHECK(attempts == 4 && cancels == 1 && LastResult().text == expected);
  CHECK(Find());
  Reply(YG_MATCH_FAILED, "idle", "minimum version check timed out");
  CHECK(RetriedWithin(1) && LastResult().result == OMC_NONE);
  status_json = R"({"code":"update_required","current_version":"0.1.0","minimum_version":"0.2.52"})";
  Reply(YG_MATCH_FAILED, "update_required");
  CHECK(RetriedWithin(2) && LastResult().result == OMC_NONE);  // local build is already current
  for (const char* minimum : {"0.2.52", "0.2.9", "0.2", "0..53", "0.2.53!", "1.2.3.4",
                              "4294967296.0.0", "1234567890.1234567890.1234567890.1"})
  {
    CHECK(Find());
    status_json = std::string(R"({"minimum_version":")") + minimum + R"("})";
    Reply(YG_MATCH_FAILED, "transient", "Offline");
    CHECK(notice.find(minimum) == std::string::npos);
    CHECK(RetriedWithin(1) && LastResult().result == OMC_NONE);
  }
  status_json.clear();
  CHECK(Find());
  Reply(YG_MATCH_FAILED, "update_required", R"({"min_version":"0.2.53<bad>"})");
  CHECK(notice.find("<bad>") == std::string::npos && RetriedWithin(1));
  Reply(YG_MATCH_FAILED, "transient", R"({"minimum_version":"0.10.0"})");
  CHECK(LastResult().result == OMC_UPDATE_REQUIRED && LastResult().minimum_version == "0.10.0");
  build = "unknown";
  CHECK(Find());
  Reply(YG_MATCH_FAILED, "transient", R"({"current_version":"0.2.52!","min_version":"0.2.53"})");
  CHECK(notice.find("0.2.52!") == std::string::npos && RetriedWithin(1));
  Reply(YG_MATCH_FAILED, "update_required", R"({"current_version":"0.2.52","min_version":"0.2.53"})");
  CHECK(LastResult().text == expected);
  return 0;
}

int PoolTests();

int main(int argc, char** argv)
{
  if (argc == 2 && std::string(argv[1]) == "--none")
  {
    OmcKitMenu::Search("unranked");
    CHECK(!OmcKitFind::Available() && !OmcKitFind::Searching());
    CHECK(OmcKitMenu::State().phase == OmcKitMenu::Phase::Failed);
    CHECK(!OSD::last.empty() && OmcKitMenu::State().text == OSD::last);
    return 0;
  }
#ifdef OMC_KIT_TEST_CLOCK
  if (argc == 2 && std::string(argv[1]) == "--pool")
  {
    ready = true;
    return PoolTests();
  }
#endif
  if (argc == 2 && std::string(argv[1]) == "--search")
    return SearchTests();
  if (argc == 2 && std::string(argv[1]) == "--phases")
    return PhaseTests();
  if (argc == 2 && std::string(argv[1]) == "--outcomes")
    return OutcomeTests();
  if (argc == 2 && std::string(argv[1]) == "--notices")
    return NoticeTests();
  if (argc == 2 && std::string(argv[1]) == "--update")
    return UpdateTests();
  OmcKit::Pacing pacing;
  OmcKit::Options options;
  omc_drv_config config{};
  config.pacing = 1;  // a profile cannot opt the fork in
  if (!pacing.Configure(options, config) || config.pacing || pacing.Owns(true) ||
      pacing.Configure(options, config))
    return 7;
  options.honours_pacing = true;
  if (pacing.Configure(options, config) || !config.pacing || !pacing.Owns(true) || pacing.Owns(false))
    return 8;
  options.honours_pacing = false;
  if (pacing.Configure(options, config) || config.pacing || pacing.Owns(true))
    return 9;

  const char* stale = R"({"omc_fingerprint":"stale","other":"keep","omc_engine_release":"old"})";
  if (!OmcKitFind::Find("queue", stale))
    return 1;
  OmcKitFind::Poll();
  if (!request.empty())
    return 2;
  ready = true;
  OmcKitMenu::Poll();
  if (mode != "queue" || !Has(keys.fingerprint) || !Has("net-1") || !Has("keep") ||
      Has("stale") || Has("old"))
    return 3;

  keys.engine_release.clear();
  if (!OmcKitFind::Find("room", stale) || !Has(keys.fingerprint) || Has("omc_engine_release"))
    return 4;

  keys.fingerprint.clear();
  keys.engine_release = "net-1";
  for (const char* name : {"queue", "friend", "invite", "room"})
  {
    request.clear();
    if (!OmcKitFind::Find(name, stale) || mode != name || !Has("keep") || !Has("toy@0") ||
        Has("omc_fingerprint") || Has("omc_engine_release"))
      return 5;
  }
  if (!OmcKitFind::JoinRoom("abc123") || mode != "room" || !Has("abc123") ||
      Has("omc_fingerprint") || Has("omc_engine_release"))
    return 6;
  return 0;
}
