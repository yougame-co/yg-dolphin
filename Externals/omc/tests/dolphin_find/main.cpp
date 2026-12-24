// Exercise Find's real option handling with a local driver and online-library mock.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKit.h"
#include "OmcKitFind.h"
#include "OmcKitPoolYouGame.h"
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
#include "omc/brawl_pplus0.h"

#ifndef OMC_KIT_POOL_FIRST
#define OMC_KIT_POOL_FIRST 0
#endif
static bool ready;
static OmcKit::DriverState driver = OmcKit::DriverState::Idle;
void PoolDriver(OmcKit::DriverState state) { driver = state; }
static int event, attempts;
static yg_match_event reply;
static std::string notice, handed_over, launch;
static std::string build = "display label 0.2.52";
static bool important;
static int released;
static omc_link active_link{};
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
      [](yg_match_event* out, omc_link* link) {
        if (event == YG_MATCH_READY)
          link->done = [](void*) { ++released; };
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
Launch detail::SelectReplay(std::string_view, std::optional<std::string_view>) { return Launch::Error; }
bool InMatch() { return driver != DriverState::Idle && driver != DriverState::Over; }
DriverState State() { return driver; }
std::string StatusLine() { return InMatch() ? "Connected" : "The other player left"; }
void Leave() { driver = DriverState::Over; }
Admission QueueAdmission()
{
  if (!InMatch())
  {
    auto link = std::exchange(active_link, {});
    if (link.done)
      link.done(link.ctx);
  }
  return ready ? keys : Admission{};
}
std::string Build() { return build; }
bool HasDriver() { return ready; }
static std::string guest_name = "Example#123";
static std::string guest_account;
std::string detail::GuestName(std::string& account)
{
  account = guest_account;
  return guest_name;
}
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
static int arms;
static const detail::ArchiveTransport* armed;
void detail::ArmQueueArchive(const ArchiveTransport* transport)
{
  ++arms;
  armed = transport;
}
static MatchSource source;
bool Matched(const void* bytes, size_t len, const omc_link* link, const Admission* queued, const std::string& journal,
             MatchSource origin)
{
  source = origin;
  if (!queued || *queued != keys)
    return false;
  handed_over = journal;
  launch.assign(static_cast<const char*>(bytes), len);
  active_link = *link;
  driver = DriverState::Meeting;
  std::any setup;
  detail::DriverNote("meeting", "", false, {}, setup);
  if (origin == MatchSource::Queue)
    detail::FollowQueueLink();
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

// A queue match arms the library's uploader just before Matched. A friend, room or
// invite match never does, and an older library without the uploader arms nothing.
static int ArchiveTests()
{
  using namespace OmcKitFind;
  ready = true;
  const auto match = [](const char* name) {
    OmcKit::arms = 0, OmcKit::armed = nullptr;
    driver = OmcKit::DriverState::Idle;
    if (!Find(name))
      return false;
    Reply(YG_MATCH_READY);
    Poll();
    const bool linked = State() == SearchState::Linking;
    OmcKit::Leave();
    Poll();
    Poll();
    return linked && OmcKit::source == (std::string(name) == QUEUE ? OmcKit::MatchSource::Queue :
                                                                     OmcKit::MatchSource::Private);
  };
  // READY is a byte span. Forward the signed ticket intact, without reading past it.
  const std::string ticket = "OMC_MACHINE=0\nOMC_SIGNED_TICKET=00ff42\n";
  ticket.copy(reply.ticket, ticket.size());
  reply.ticket_len = ticket.size();
  reply.ticket[reply.ticket_len] = '!';
  CHECK(match("queue") && OmcKit::arms == 1 && OmcKit::armed);
  CHECK(launch == ticket);
  reply = {};
  const auto* transport = OmcKit::armed;
  OmcKit::detail::ArchiveScope scope{"toy@0", "1v1"};
  const uint8_t vote[] = {0, 0, 0, 2, '{', '}'}, file[] = {'O', 'M', 'R', '0'};
  CHECK(transport->handoff(&scope, vote, sizeof vote, file, sizeof file) == 1);
  CHECK(archive_vote == std::string(reinterpret_cast<const char*>(vote), sizeof vote));
  CHECK(archive_file == "OMR0");
  // No validator for another profile: nothing it can't recognize is ever attested.
  const uint8_t setup[8] = {};
  CHECK(!transport->safe_setup(&scope, setup, sizeof setup));
  OmcKit::detail::ArchiveScope pplus{OMC_BPP0_PROFILE, OMC_BPP0_1V1};
  CHECK(!transport->safe_setup(&pplus, setup, sizeof setup));
  for (const char* name : {"friend", "room", "invite"})
    CHECK(match(name) && !OmcKit::arms);
  archive_uploader = false;
  CHECK(match("queue") && OmcKit::arms == 1 && !OmcKit::armed);
  CHECK(launch.empty());
  archive_uploader = true;
  return 0;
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
  // A quit, silence or a missed pick retries exactly once, preserving Find's
  // original options. Neither form of a permanent HELLO refusal retries.
  for (std::string_view line : {"left:timeout", "left:quit", "left:pick-timeout", "left:engine-release",
                                "left:input-schema", OMC_ENGINE_MISMATCH, OMC_INPUT_MISMATCH})
  {
    CHECK(Find(QUEUE, R"({"mode":"unranked","pool":"shared"})"));
    const auto original = request;
    Reply(YG_MATCH_READY);
    const int before = attempts;
    const bool pick = line == "left:pick-timeout";
    const bool retry = line == "left:timeout" || line == "left:quit" || pick;
    if (retry)
      OmcKit::detail::DriverNote("connected", "", false, {}, setup);
    OmcKit::detail::DriverNote("over", line, false, {}, setup);
    driver = OmcKit::DriverState::Over;
    CHECK(OmcKit::detail::PendingResume() == retry);
    Poll();
    if (retry)
    {
      CHECK(Searching() && request == original && mode == QUEUE);
      CHECK(LastResult().result == OMC_PEER_LEFT && LastResult().reason == "peer_left");
      CHECK(LastResult().text == omc_left_text(pick ? "pick-timeout" : "quit"));
      CHECK(OSD::last == LastResult().text + ". Searching again...");
    }
    else
    {
      CHECK(State() == SearchState::Ended && LastResult().result == OMC_MATCH_ENDED);
      CHECK(LastResult().text == OMC_ENGINE_MISMATCH || LastResult().text == OMC_INPUT_MISMATCH);
    }
    Poll();
    CHECK(attempts == before + int(retry));
    Cancel();
  }
  // Poll can observe Playing, or miss the entire start and see only the end.
  static int notices;
  SetNotice([](void*, const char* text, bool flag) {
    notice = text;
    important = flag;
    ++notices;
  }, nullptr);
  for (const auto phase : {"loading", "playing"})
  {
    for (std::string_view line : {"left:timeout", "left:quit", "void_all", "desync"})
    {
      CHECK(Find(QUEUE, R"({"mode":"unranked","pool":"shared"})"));
      const auto original = request;
      Reply(YG_MATCH_READY);
      OmcKit::detail::DriverNote(phase, "", false, {}, setup);
      if (line == "left:timeout" && std::string_view(phase) == "playing")
      {
        driver = OmcKit::DriverState::Playing;
        Poll();
        CHECK(State() == SearchState::Playing);
      }
      const int before = attempts, links = released, shown = notices;
      OmcKit::detail::DriverNote("over", line, false, {}, setup);
      driver = OmcKit::DriverState::Over;
      CHECK(OmcKit::detail::PendingResume());
      Poll();
      CHECK(OmcKit::detail::BeginMenuReturn());
      Poll();
      CHECK(attempts == before && notices == shown && released == links);
      OmcKit::detail::MenuRestored();
      Poll();
      CHECK(Searching() && request == original && mode == QUEUE);
      CHECK(LastResult().result == OMC_PEER_LEFT && !important && OSD::last == notice);
      CHECK(notice == (line == "left:quit" && std::string_view(phase) == "playing" ?
                           "The other player left the match. Searching again..." :
                           "The match ended with no result. Searching again..."));
      Poll();
      CHECK(attempts == before + 1 && released == links + 1 && notices == shown + 1);
      Cancel();
    }
  }
  struct Terminal
  {
    const char* mode;
    const char* line;
    const char* reason;
    omc_end_state result = OMC_END_NONE;
    OmcKit::Profile::Quit quit = OmcKit::Profile::Quit::None;
  };
  for (const Terminal& test : {
           Terminal{QUEUE, "You left the match", "ended"},
           Terminal{"room", "left:quit", "quit"},
           Terminal{"room", "left:timeout", "timeout"},
           Terminal{"code", "left:quit", "quit"},
           Terminal{QUEUE, "Match over", "ended", OMC_END_RESULT},
           Terminal{QUEUE, "You won", "ended", OMC_END_RESULT},
           Terminal{QUEUE, "Your opponent won", "ended", OMC_END_RESULT},
           Terminal{QUEUE, "Draw", "ended", OMC_END_RESULT},
           Terminal{QUEUE, "left:timeout", "timeout", OMC_END_RESULT},
           // They quit while the other side was silent, before the wait ran out.
           Terminal{QUEUE, "left:timeout", "timeout", OMC_END_NONE, OmcKit::Profile::Quit::Here},
           Terminal{QUEUE, "left:engine-release", "engine-release"},
           Terminal{QUEUE, "left:input-schema", "input-schema"},
           Terminal{QUEUE, "update_required", "update_required"}})
  {
    const bool code = std::string_view(test.mode) == "code";
    CHECK(Find(code ? QUEUE : test.mode));
    Reply(YG_MATCH_READY);
    if (code)
      OmcKit::detail::DriverNote("meeting", "", false, {}, setup);  // a new direct link
    OmcKit::detail::DriverNote("playing", "", false, {}, setup);
    driver = OmcKit::DriverState::Playing;
    Poll();
    const int before = attempts;
    OmcKit::detail::QuitBy(test.quit);
    OmcKit::detail::DriverNote("over", test.line, false, {}, setup, "", test.result);
    driver = OmcKit::DriverState::Over;
    CHECK(!OmcKit::detail::PendingResume());
    Poll();
    CHECK(State() == SearchState::Ended && LastResult().result == OMC_MATCH_ENDED);
    CHECK(LastResult().reason == test.reason);
    if (test.quit != OmcKit::Profile::Quit::None)
      CHECK(LastResult().text == omc_left_text(test.reason));
    Poll();
    CHECK(attempts == before && State() == SearchState::Idle);
  }
  // Stop can land between the CPU's over note and the Find timer.
  for (const char* reason : {"left:quit", "left:timeout", "left:pick-timeout", "void_all"})
  {
    OmcKitMenu::Search("duo");
    Reply(YG_MATCH_READY);
    CHECK(OmcKitMenu::State().phase == OmcKitMenu::Phase::Connected);
    if (std::string_view(reason) == "void_all")
    {
      OmcKit::detail::DriverNote("playing", "", false, {}, setup);
      driver = OmcKit::DriverState::Playing;
      Poll();
    }
    OmcKit::detail::DriverNote("over", reason, false, {}, setup);
    driver = OmcKit::DriverState::Over;
    CHECK(OmcKitMenu::State().phase == OmcKitMenu::Phase::Searching);
    const int sent = attempts;
    OmcKitMenu::Stop();
    Poll();
    CHECK(attempts == sent && State() == SearchState::Idle);
  }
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
  SetNotice([](void*, const char* text, bool flag) { notice = text; important = flag; }, nullptr);
  ready = true;
  CHECK(Find());
  Reply(YG_MATCH_STATUS, "signing_in", "private sign-in instructions");
  CHECK(important && notice == "private sign-in instructions" && OSD::last == notice);
  Reply(YG_MATCH_STATUS, "room", "private name\nsecond line");
  CHECK(!important && notice == "private name\nsecond line" && OSD::last == notice);
  Reply(YG_MATCH_STATUS, "proposed");
  Reply(YG_MATCH_STATUS, "queue", "Couldn't reach the other player. Searching again...");
  CHECK(!important && notice == "Couldn't reach the other player. Searching again..." && OSD::last == notice);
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
  CHECK(important && notice == line && OSD::last == notice);
  CHECK(Find());
  Reply(YG_MATCH_READY);
  OmcKit::detail::DriverNote("over", "left:quit", false, {}, setup);
  driver = OmcKit::DriverState::Over;
  Poll();
  CHECK(!important && notice == "The other player left. Searching again..." && OSD::last == notice);
  Cancel();
  // A frontend exit can skip the next SDK poll, even before lock-in.
  for (auto phase : {OmcKit::DriverState::Meeting, OmcKit::DriverState::Choosing,
                     OmcKit::DriverState::Loading, OmcKit::DriverState::Playing})
  {
    driver = phase;
    ShutdownClient();
    CHECK(driver == OmcKit::DriverState::Over);
  }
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

static constexpr auto shared_target =
    R"({"mode":"unranked","pool":"omc-0:pplus","own_mm":"brawlonline","ask_sign_in":false})";
static constexpr auto no_app =
    R"({"app":false,"signedIn":false,"netBroker":{"mode":"yougame"}})";
static constexpr auto signed_out = R"({"app":true,"signedIn":false})";
static constexpr auto signed_in =
    R"({"app":true,"signedIn":true,"netBroker":{"mode":"yougame"}})";

static int QueueWait(bool shared, std::string_view scenario)
{
  using namespace OmcKitFind;
  ready = true;
  app_hello = signed_in;
  int takes = 0;
  SetNotice([](void*, const char* text, bool) { notice = text; }, nullptr);
  if (shared)
    OmcKitPool::Search(1, [](uint64_t) { return true; },
        [&](uint64_t) { return ++takes == 1; }, shared_target);
  else
    CHECK(Find());
  CHECK(Searching() && attempts == 1);
  status_json = R"({"queued":false})";
  Reply(YG_MATCH_STATUS, "queue");  // before the ticket request
  if (scenario == "unadmitted")
  {
    Advance(59);
    CHECK(Searching() && OmcKitPool::Pending(1) && !cancels);
    Advance(1);
    CHECK(!Searching() && !OmcKitPool::Pending(1) && cancels == 1 && !takes);
    return 0;
  }

  status_json = R"({"queued":true})";
  Reply(YG_MATCH_STATUS, "queue");
  const int minutes = scenario == "quiet" ? 20 : scenario == "late" ? 19 : 5;
  for (int second = 0; second < minutes * 60; ++second)
  {
    Advance(1);  // unchanged status produces no event
    CHECK(Searching() && !cancels && attempts == 1 && !released);
    CHECK(takes == int(shared && OMC_KIT_POOL_FIRST));
    CHECK(notice == "Looking for an opponent..." && LastResult().text.empty());
  }
  if (scenario == "quiet")
    return 0;
  if (scenario == "late")
  {
    Reply(YG_MATCH_READY);
    CHECK(State() == SearchState::Linking && OmcKit::source == OmcKit::MatchSource::Queue);
    CHECK(!cancels && attempts == 1 && !released);
    return 0;
  }

  status_json = R"({"queued":false})";
  Poll();
  Advance(59);
  CHECK(Searching() && !cancels && attempts == 1);
  if (scenario == "recover")
  {
    status_json = R"({"queued":true})";
    Poll();
    Advance(120);
    CHECK(Searching() && !cancels && attempts == 1);
    status_json = R"({"queued":false})";
    Reply(YG_MATCH_FAILED, "idle", "Offline");
    CHECK(RetriedWithin(1));
    status_json = R"({"queued":true})";
    Poll();
    Advance(120);
    CHECK(Searching() && !cancels && attempts == 2);
    status_json = R"({"queued":false})";
    Reply(YG_MATCH_FAILED, "idle", "Offline");
    CHECK(RetriedWithin(1));  // the healthy wait restored the retry budget
    return 0;
  }
  Advance(1);
  for (int delay : {1, 2, 4, 8, 16, 32, 60})
  {
    CHECK(RetriedWithin(delay));
    Advance(60);
  }
  CHECK(!Searching() && cancels == 8 && attempts == 8);
  CHECK(LastResult().text == "The queue didn't respond within 60 seconds.");
  return 0;
}

static int GuestTest(const char* hello)
{
  using namespace OmcKitFind;
  ready = true;
  app_hello = hello;
  uint64_t waiting = 1;
  int takes = 0;
  auto tick = [&] {
    OmcKitPool::Search(waiting, [&](uint64_t g) { return g == waiting; },
        [&](uint64_t g) { ++takes; return std::exchange(waiting, 0) == g; }, shared_target);
  };
  tick();
  CHECK(attempts == 1 && Searching() && !takes && Has("\"guest\":true") &&
        Has("\"slug\":\"test-game\"") && Has("omc-0:pplus") && Has(keys.fingerprint) &&
        Has(keys.profile) && Has(keys.engine_release) && Has(build));
  CHECK(Has("own_mm") == !OMC_KIT_POOL_FIRST);
  Reply(YG_MATCH_STATUS, "queue");
  CHECK(!takes);
  status_json = R"({"queued":true})";
  Poll();
  tick();
  Poll();
  CHECK(takes == int(OMC_KIT_POOL_FIRST));
  Reply(YG_MATCH_READY);
  CHECK(OmcKit::armed && OmcKit::armed->share_replay);
  driver = OmcKit::DriverState::Choosing;
  Poll();
  tick();
  Poll();
  CHECK(takes == 1 && !waiting && attempts == 1);
  return 0;
}

static int AccessTests()
{
  using namespace OmcKitFind;
  ready = true;
  uint64_t waiting = 1;
  int takes = 0;
  bool win = true;
  auto tick = [&](const char* target = shared_target) {
    OmcKitPool::Search(waiting, [&](uint64_t g) { return waiting == g; },
        [&](uint64_t g) {
          ++takes;
          return win && std::exchange(waiting, 0) == g;
        }, target);
  };

  // Cold hello, then a signed-in account. Compare with the exact ordinary
  // Find line, allowing only the existing POOL_FIRST omission of own_mm.
  tick();
  Advance(3);
  app_hello = R"({"app":true,"signedIn":true,"playerPending":true})";
  tick();
  CHECK(!attempts);
  app_hello = signed_in;
  tick();
  CHECK(attempts == 1 && !Has("guest") && !Has("player_name"));
  const auto account_request = request;
  Cancel();
  CHECK(Find(QUEUE, OMC_KIT_POOL_FIRST ?
      R"({"mode":"unranked","pool":"omc-0:pplus","ask_sign_in":false})" : shared_target));
  CHECK(account_request == request);
  Cancel();
  tick();
  CHECK(attempts == 2);  // player cancellation consumed that generation

  // An account retained by Native also wins without the tray.
  waiting = 2;
  app_hello = R"({"app":false,"signedIn":true,"netBroker":{"mode":"internet"}})";
  tick();
  CHECK(attempts == 3 && request == account_request);
  Cancel();

  // The account arrives mid-guest search. Neither a socket failure nor
  // another tick transfers the active search, or claims its generation twice.
  waiting = 3;
  app_hello = signed_out;
  tick();
  CHECK(attempts == 4 && Has("\"player_name\":\"Example#123\""));
  const auto guest_request = request;
  app_hello = signed_in;
  status_json = R"({"queued":true})";
  Poll();
  tick();
  CHECK(attempts == 4 && takes == int(OMC_KIT_POOL_FIRST));
  status_json = R"({"queued":false,"code":"unreachable"})";
  Reply(YG_MATCH_FAILED, "idle", "Offline");
  CHECK(RetriedWithin(1) && request == guest_request);
  status_json = R"({"queued":true})";
  Poll();
  CHECK(attempts == 5 && takes == int(OMC_KIT_POOL_FIRST));
  // Server wins after admission, even after a pool-first take.
  OmcKitPool::Busy();
  Poll();
  tick();
  CHECK(!Searching() && attempts == 5);
  waiting = 4;
  tick();
  CHECK(attempts == 6 && request == account_request);
  // Server wins with the socket open but before the next Poll.
  const auto before = cancels;
  waiting = 0;
  Poll();
  CHECK(!Searching() && cancels == before + 1 && takes == int(OMC_KIT_POOL_FIRST));
  status_json.clear();

  // A real READY without the new status field: the last atomic take loses.
  waiting = 5;
  app_hello = no_app;
  win = false;
  tick();
  Reply(YG_MATCH_READY);
  driver = OmcKit::DriverState::Choosing;
  Poll();
  OmcKitPool::Busy();
  tick();
  CHECK(released == 1 && attempts == 7 && takes == int(OMC_KIT_POOL_FIRST) + 1);
  win = true;
  driver = OmcKit::DriverState::Idle;
  waiting = 6;
  app_hello = R"({"app":true,"signedIn":true})";
  tick();
  Advance(4);
  tick();
  CHECK(attempts == 7);
  Advance(1);
  tick();
  CHECK(attempts == 8 && request == guest_request);
  Reply(YG_MATCH_READY);
  CHECK(OmcKit::armed && !OmcKit::armed->share_replay);
  return 0;
}

static int RefusalTests()
{
  using namespace OmcKitFind;
  ready = true;
  int notices = 0, takes = 0;
  SetNotice([](void* n, const char* line, bool) {
    ++*static_cast<int*>(n);
    notice = line;
  }, &notices);
  uint64_t waiting = 1;
  auto tick = [&] {
    OmcKitPool::Search(waiting, [&](uint64_t g) { return g == waiting; },
        [&](uint64_t) { ++takes; return true; }, shared_target);
  };
  app_hello = signed_out;
  for (const char* code : {"offline", "busy", "multiplayer_off", "matchmaking_paused", "no_pool",
                           "no_slug", "signed_out", "Alex731", "Example#123"})
  {
    const int count = notices;
    tick();
    CHECK(Searching());
    Reply(YG_MATCH_STATUS, "queue", "Looking for an opponent...");
    status_json = std::string("{\"queued\":false,\"code\":\"") + code + "\"}";
    Reply(YG_MATCH_FAILED, "idle", std::string_view(code) == "no_pool" ?
          R"({"code":"Riley42"})" : "untrusted detail");
    tick();
    Advance(3);
    tick();
    CHECK(!Searching() && !takes && notices == count + 1 && attempts == int(waiting));
    CHECK(notice.ends_with("Searching this game's own players.") ||
          notice == "Still looking for players. Retrying YouGame...");
    ++waiting;
  }
  library_current = false;
  tick();
  tick();
  CHECK(notices == 10 && attempts == 9 && !takes);
  library_current = true;
  app_hello = signed_in;
  tick();
  tick();
  CHECK(Searching() && attempts == 10 && !Has("guest"));
  Cancel();

  // Signed in but no broker, then offline. Leave the server search intact
  // until a working broker appears. The same generation gets one new try.
  ++waiting;
  app_hello = R"({"app":true,"signedIn":true})";
  tick();
  Advance(5);
  tick();
  CHECK(attempts == 11 && Has("guest"));
  status_json = R"({"code":"unreachable","queued":false})";
  const int previous = notices;
  Reply(YG_MATCH_FAILED, "idle", "untrusted detail");
  for (int i = 0; i < 20; ++i)
    tick();
  CHECK(notices == previous + 1 && !takes && attempts == 11);
  app_hello = signed_in;
  tick();
  tick();
  CHECK(attempts == 12 && Searching() && !Has("guest"));
  status_json = R"({"queued":true})";
  Poll();
  CHECK(notice == "Looking for an opponent...");
  Cancel();

  // Older Native supplies Player. After the guest override the driver
  // still has a placeholder, so the handoff must report player_name=no.
  ++waiting;
  app_hello = no_app;
  OmcKit::guest_name = "Guest";
  tick();
  constexpr char ticket[] = "OMC_PLAYER_NAME=Player\n";
  std::memcpy(reply.ticket, ticket, sizeof ticket - 1);
  reply.ticket_len = sizeof ticket - 1;
  Reply(YG_MATCH_READY);
  CHECK(launch == "OMC_PLAYER_NAME=Guest\n");
  return 0;
}

static int RetryTests(std::string_view scenario)
{
  using namespace OmcKitFind;
  ready = true;
  app_hello = signed_in;
  uint64_t waiting = 1;
  int takes = 0;
  auto tick = [&] {
    OmcKitPool::Search(waiting, [&](uint64_t g) { return g == waiting; },
        [&](uint64_t) { ++takes; return true; }, shared_target);
  };
  auto pending = [&] { return OmcKitPool::Pending(waiting); };
  auto reject = [](const char* status, const char* text = "") {
    status_json = status;
    Reply(YG_MATCH_FAILED, "idle", text);
  };
  if (scenario == "--retry-routes")
  {
    mock_transport = YG_TRANSPORT_STDIO;
    for (bool lose_app : {true, false})
    {
      tick();
      CHECK(Searching() && !Has("guest"));
      const int before = attempts;
      reject(R"({"queued":false,"code":"notHere","retry_after":30})");
      CHECK(pending());
      if (lose_app)
        app_hello = nullptr;
      else
        library_current = false;
      Advance(1);
      tick();
      CHECK(!pending() && !Searching() && attempts == before);
      Advance(5);
      tick();
      CHECK(!pending() && !Searching() && attempts == before);
      Advance(30);
      tick();
      CHECK(!pending() && !Searching() && attempts == before);
      app_hello = signed_in;
      library_current = true;
      tick();
      CHECK(Searching() && pending() && attempts == before + 1 && !Has("guest"));
      Cancel();
      ++waiting;
    }
  }
  else if (scenario == "--retry-refusals")
  {
    tick();
    reject(R"({"queued":false,"code":"no_game"})");
    Advance(90);
    tick();
    CHECK(!pending() && !Searching() && attempts == 1);
    ++waiting;
    tick();
    reject(R"({"queued":false,"code":"other"})", R"({"code":"busy"})");
    CHECK(!pending());
    Advance(29);
    tick();
    CHECK(!Searching() && !pending() && attempts == 2);
    Advance(1);
    tick();
    CHECK(Searching() && !pending() && attempts == 3);
    reject(R"({"queued":false,"code":"new_code","retry_after":2})");
    CHECK(!pending());
    Advance(2);
    tick();
    CHECK(Searching() && !pending() && attempts == 4);
    status_json = R"({"queued":true})";
    Poll();
    CHECK(pending() == !OMC_KIT_POOL_FIRST && takes == int(OMC_KIT_POOL_FIRST));
    return 0;
  }
  else
  {
    tick();
    reject(R"({"code":"busy"})");
    Advance(7);
    tick();
    CHECK(Searching() && attempts == 2);
    reject(R"({"code":"notHere"})");
    Advance(1);
    tick();
    CHECK(!Searching() && attempts == 2);
    Advance(1);
    tick();
    CHECK(Searching() && attempts == 3);
    reject(R"({"code":"notHere"})");
    Advance(2);
    tick();
    CHECK(!Searching() && attempts == 3);
    Advance(5);
    tick();
    CHECK(Searching() && attempts == 4);
  }
  CHECK(!takes);
  return 0;
}

static int AccountRetryTests()
{
  using namespace OmcKitFind;
  using namespace std::chrono_literals;
  ready = true;
  app_hello = signed_in;
  int notices = 0, takes = 0;
  SetNotice([](void* n, const char* line, bool) {
    ++*static_cast<int*>(n);
    notice = line;
  }, &notices);
  uint64_t waiting = 1;
  auto tick = [&] {
    OmcKitPool::Search(waiting, [&](uint64_t g) { return g == waiting; },
        [&](uint64_t) { ++takes; return true; }, shared_target);
  };
  auto reject = [&](const char* fields) {
    status_json = std::string(R"({"queued":false,)") + fields + "}";
    Reply(YG_MATCH_FAILED, "idle", "untrusted detail");
  };
  tick();
  const auto original = request;
  CHECK(attempts == 1 && !Has("guest") && !Has("player_name") && Has("own_mm") == !OMC_KIT_POOL_FIRST);
  // A recurring app wait gets one notice and exactly one retry per two seconds.
  for (int i = 1; i <= 15; ++i)
  {
    reject(R"("code":"notHere","retry_after":2)");
    MockClock::time += 1999ms;
    tick();
    CHECK(!Searching() && attempts == i && !takes && notices == 1 && OmcKitPool::Pending(waiting));
    CHECK(notice == "Still looking for players. Retrying YouGame...");
    MockClock::time += 1ms;
    tick();
    tick();
    CHECK(Searching() && attempts == i + 1 && request == original && !takes && notices == 1);
  }
  reject(R"("code":"accountChanged","retryAfter":2)");
  Advance(1);
  tick();
  CHECK(!Searching() && !takes);
  Advance(1);
  tick();
  CHECK(Searching() && request == original && attempts == 17 && notices == 1);
  reject(R"("code":"notHere","retry_after":2)");
  Cancel();
  Advance(120);
  tick();
  CHECK(!Searching() && attempts == 17 && !takes && !OmcKitPool::Pending(waiting));

  ++waiting;
  tick();
  for (int delay : {2, 5, 10, 20, 30, 30})
  {
    const int before = attempts;
    reject(R"("code":"notHere")");
    MockClock::time += 750ms * delay - 1ms;
    tick();
    CHECK(!Searching() && attempts == before && !takes && notices == 2);
    MockClock::time += 500ms * delay + 1ms;
    tick();
    CHECK(Searching() && attempts == before + 1 && request == original);
  }
  reject(R"("code":"unknown_failure")");
  Advance(29);
  tick();
  CHECK(!Searching() && !takes && notices == 2);
  Advance(1);
  tick();
  CHECK(Searching() && request == original);

  for (auto code : {"accountChanged", "signedOut", "update_required", "no_pool", "search_replaced"})
  {
    const int before = attempts;
    status_json = std::string(R"({"queued":false,"code":")") + code + R"("})";
    Reply(YG_MATCH_FAILED, "idle");
    Advance(180);
    tick();
    CHECK(!Searching() && !takes && attempts == before && !OmcKitPool::Pending(waiting));
    ++waiting;
    tick();
  }
  // Older adapters may give just the app's line, without a code or wait.
  status_json.clear();
  Reply(YG_MATCH_FAILED, "idle", "YouGame couldn't check this copy yet. Try again in a moment.");
  Advance(2);
  tick();
  CHECK(Searching() && request == original && !takes);
  // A change of route can't bypass the app's wait. Check again at retry time.
  reject(R"("code":"new_code","retry_after":2)");
  app_hello = signed_out;
  Advance(1);
  tick();
  CHECK(!Searching() && !takes);
  Advance(1);
  tick();
  CHECK(Searching() && Has("\"guest\":true") && Has("player_name") && !takes);
  // A named rate-limit wait also covers an immediate new guest generation.
  reject(R"("code":"rate","retry_after":12)");
  ++waiting;
  Advance(11);
  tick();
  CHECK(!Searching() && !takes);
  Advance(1);
  tick();
  CHECK(Searching() && Has("\"guest\":true") && !takes);
  return 0;
}

static int AdmissionRetryTests()
{
  using namespace OmcKitFind;
  ready = true;
  app_hello = no_app;
  int notices = 0, takes = 0;
  SetNotice([](void* n, const char* line, bool) {
    ++*static_cast<int*>(n);
    notice = line;
  }, &notices);
  uint64_t waiting = 1;
  auto tick = [&] {
    OmcKitPool::Search(waiting, [&](uint64_t g) { return waiting == g; },
        [&](uint64_t) { ++takes; return true; }, shared_target);
  };
  tick();
  const auto original = request;
  for (int delay : {5, 10, 20, 30, 30, 30, 30, 30, 30, 30})
  {
    const int before = attempts;
    status_json = R"({"queued":false,"code":"busy"})";
    Reply(YG_MATCH_FAILED);
    MockClock::time += std::chrono::milliseconds(750 * delay - 1);
    tick();
    CHECK(attempts == before && !takes && !Searching() && notices == 1);
    MockClock::time += std::chrono::milliseconds(500 * delay + 1);
    tick();
    tick();
    CHECK(attempts == before + 1 && request == original && Searching() && notices == 1);
  }
  CHECK(notice == "Still looking for players. Retrying YouGame...");
  status_json = R"({"queued":false,"code":"matchmaking_paused","retryAfter":90})";
  Reply(YG_MATCH_FAILED);
  Advance(89);
  tick();
  CHECK(!Searching() && !takes && notices == 1);
  Advance(1);
  tick();
  CHECK(Searching() && request == original);
  status_json = R"({"queued":false,"code":"rate"})";
  Reply(YG_MATCH_FAILED);
  Advance(59);
  tick();
  CHECK(!Searching() && !takes && notices == 1);
  Advance(16);
  tick();
  CHECK(Searching() && request == original);
  status_json = R"({"queued":false,"code":"offline"})";
  Reply(YG_MATCH_FAILED);
  const int before = attempts;
  Cancel();
  Advance(180);
  tick();
  CHECK(!Searching() && attempts == before && !takes);
  ++waiting;
  tick();
  status_json = R"({"queued":false,"code":"no_pool"})";
  Reply(YG_MATCH_FAILED);
  Advance(180);
  tick();
  CHECK(!Searching() && attempts == before + 1 && !takes);
  ++waiting;
  tick();
  status_json = R"({"queued":false,"code":"busy"})";
  Reply(YG_MATCH_FAILED);
  OmcKitPool::Busy();  // the game's server won while awaiting the next attempt
  Advance(180);
  tick();
  CHECK(!Searching() && attempts == before + 2 && !takes && !OmcKitPool::Pending(waiting));
  ++waiting;
  tick();
  Reply(YG_MATCH_FAILED);
  app_hello = signed_in;
  Advance(7);
  tick();
  tick();
  CHECK(Searching() && attempts == before + 4 && !Has("guest") && !Has("player_name"));
  status_json = R"({"queued":true})";
  Poll();
  CHECK(notice == "Looking for an opponent..." && takes == int(OMC_KIT_POOL_FIRST));
  Cancel();

  // The game's own server can time out after ten seconds. Never claim a
  // dead wait or revive its timer when the UI still passes the old id.
  ++waiting;
  app_hello = no_app;
  const auto old = waiting;
  const int old_takes = takes;
  tick();
  status_json = R"({"queued":false,"code":"busy"})";
  Reply(YG_MATCH_FAILED);
  Advance(7);
  tick();
  Reply(YG_MATCH_FAILED);
  Advance(3);
  waiting = 0;
  OmcKitPool::Search(old, [&](uint64_t g) { return g == waiting; },
                     [&](uint64_t) { ++takes; return false; }, shared_target);
  Advance(60);
  tick();
  CHECK(!Searching() && attempts == before + 6 && takes == old_takes && !OmcKitPool::Pending(old));
  return 0;
}

static int GuestChangeTests()
{
  using namespace OmcKitFind;
  ready = true;
  app_hello = no_app;
  OmcKit::guest_account = "Brawl Online";
  uint64_t waiting = 1;
  auto tick = [&] {
    OmcKitPool::Search(waiting, [](uint64_t) { return true; }, [](uint64_t) { return true; },
                       shared_target);
  };
  tick();
  CHECK(Searching() && Has("Example#123"));
  status_json = R"({"queued":false,"code":"busy"})";
  Reply(YG_MATCH_FAILED);
  OmcKit::guest_name = "NewName";
  Advance(7);
  tick();
  CHECK(attempts == 2 && Has("NewName") && !Has("Example#123"));
  Reply(YG_MATCH_FAILED);
  OmcKit::guest_name.clear();
  Advance(15);
  tick();
  CHECK(attempts == 2 && !Searching() && !OmcKitPool::Pending(waiting));

  CHECK(OSD::last.starts_with("Sign in"));

  // Never switch the admitted seat to another player or start it as the old one.
  ++waiting;
  OmcKit::guest_name = "First";
  tick();
  CHECK(Searching() && attempts == 3 && Has("First"));
  status_json = R"({"queued":true})";
  Poll();
  OmcKit::guest_name = "Second";
  Reply(YG_MATCH_READY);
  CHECK(!Searching() && launch.empty() && released == 1);
  ++waiting;
  tick();
  CHECK(Searching() && attempts == 4 && Has("Second"));
  Poll();
  OmcKit::guest_name.clear();
  status_json = R"({"queued":false,"code":"unreachable"})";
  Reply(YG_MATCH_FAILED, "idle", "Offline");
  Advance(2);
  CHECK(!Searching() && attempts == 4);

  // An account created with a placeholder can still play. Do not advertise
  // the placeholder to the site or pass it to the older driver's HELLO.
  ++waiting;
  OmcKit::guest_name = " Guest ";
  tick();
  CHECK(Searching() && !Has("player_name"));
  Cancel();
  ++waiting;
  OmcKit::guest_name = "Player";
  tick();
  CHECK(Searching() && !Has("player_name"));
  constexpr char ticket[] = "OMC_PLAYER_NAME=Player\n";
  std::memcpy(reply.ticket, ticket, sizeof ticket - 1);
  reply.ticket_len = sizeof ticket - 1;
  Reply(YG_MATCH_READY);
  CHECK(launch == "OMC_PLAYER_NAME=Opponent\n");
  return 0;
}

static int GuestRetryTests()
{
  using namespace OmcKitFind;
  ready = true;
  app_hello = signed_out;
  int takes = 0;
  auto start = [&](uint64_t g) {
    OmcKitPool::Search(g, [](uint64_t) { return true; }, [&](uint64_t) { return ++takes == 1; },
                      shared_target);
  };
  start(1);
  const auto original = request;
  status_json = R"({"queued":true})";
  Reply(YG_MATCH_STATUS, "queue");
  status_json = R"({"queued":false})";
  Poll();
  Advance(5);
  CHECK(OSD::last == "Reconnecting to YouGame..." && attempts == 1);
  status_json = R"({"queued":true})";
  Poll();
  CHECK(OSD::last == "Looking for an opponent..." && attempts == 1);

  // Native handles a failed direct link (one didnt-start and requeue).
  // Find forwards a single plain notice without also posting a new search.
  Reply(YG_MATCH_STATUS, "room");
  Reply(YG_MATCH_STATUS, "queue", "could not connect");
  CHECK(OSD::last == "Couldn't reach the other player. Searching again..." && attempts == 1);

  std::any setup;
  for (auto phase : {"connected", "playing"})
  {
    Reply(YG_MATCH_READY);
    OmcKit::detail::DriverNote(phase, "", false, {}, setup);
    driver = OmcKit::DriverState::Choosing;
    Poll();
    const int before = attempts;
    app_hello = signed_in;
    OmcKit::detail::DriverNote("over", "left:timeout", false, {}, setup);
    driver = OmcKit::DriverState::Over;
    Poll();
    if (OmcKit::detail::BeginMenuReturn())
    {
      OmcKit::detail::MenuRestored();
      Poll();
    }
    CHECK(Searching() && attempts == before + 1 && request == original && Has("\"guest\":true"));
    Poll();
    CHECK(takes == 1 && attempts == before + 1);
  }
  status_json = R"({"queued":false,"code":"rate"})";
  Reply(YG_MATCH_FAILED, "idle", "Too many requests.");
  const int before = attempts;
  Advance(59);
  CHECK(attempts == before);
  Advance(16);
  CHECK(attempts == before + 1 && request == original);
  Cancel();
  start(1);
  Advance(180);
  CHECK(!Searching() && attempts == before + 1);
  start(2);
  CHECK(Searching() && !Has("guest"));
  Cancel();
  return 0;
}

static int Exclusions()
{
  using namespace OmcKitFind;
  ready = true;
  app_hello = no_app;
  int generation = 0;
  for (const char* target : {R"({"mode":"ranked"})", R"({"mode":"unranked","ranked":true})",
                             R"({"mode":"unranked","room":"private"})",
                             R"({"mode":"unranked","friend":"example"})",
                             R"({"mode":"unranked","cup":"example"})",
                             R"({"mode":"unranked","pool":"omc-1:toy"})",
                             R"({"mode":"unranked","omc_major":1})",
                             R"({"mode":"unranked","players":4})", R"({"mode":"2v2"})",
                             R"({"mode":"unranked","seats":2})"})
  {
    OmcKitPool::Search(++generation, [](uint64_t) { return true; },
                       [](uint64_t) { return false; }, target);
    CHECK(attempts == generation && !Has("guest") && !Has("player_name"));
    Cancel();
  }
  for (auto mode : {"friend", "room", "invite", "queue"})
  {
    CHECK(Find(mode, shared_target) && !Has("guest"));
    Cancel();
  }
  return 0;
}

// Play by code with a YouGame room code. Only a typed code may use the guest route, and only
// for a player who is signed out everywhere.
static int TypedRoomTests()
{
  using namespace OmcKitFind;
  ready = true;
  constexpr auto typed = " ABC-123 ";
#if YG_MATCH_GUEST_ROOM
  CHECK(GuestRoomCodes());
#else
  CHECK(!GuestRoomCodes());
#endif
  const auto guest = [] {
    return mode == "room" && Has("\"room\":\"abc123\"") && Has("\"guest\":true") && Has(keys.fingerprint) &&
           Has(keys.profile) && Has("\"slug\":\"test-game\"") && Has("\"staging\":true") &&
           Has("\"player_name\":\"Example#123\"") && !Has("\"mode\"") && !Has("own_mm");
  };
  const auto refuse = [](const char* code) {
    status_json = std::string(R"({"queued":false,"code":")") + code + "\"}";
    Reply(YG_MATCH_FAILED, "idle", "untrusted detail");
    status_json.clear();
  };

  // A room from the app is the ordinary account request, signed out or not.
  app_hello = signed_in;
  CHECK(JoinRoom("abc123") && Has("\"guest\":false"));  // even in a build whose default is a guest
  const auto account_request = request;
  Cancel();
  app_hello = signed_out;
  CHECK(JoinRoom("abc123") && request == account_request);
  refuse("no_room");
  CHECK(LastResult().text == "untrusted detail");
  CHECK(JoinRoom("abc123", "2v2") && Has("\"guest\":false") && !Has("account"));
  Cancel();

#if !YG_MATCH_GUEST_ROOM
  // An older library: a typed code is that same request at once, and its own words are shown.
  for (const char* hello : {no_app, signed_out, signed_in, static_cast<const char*>(nullptr)})
  {
    app_hello = hello;
    const int before = attempts;
    CHECK(Join(typed) && attempts == before + 1 && request == account_request);
    refuse("no_room");
    CHECK(!Searching() && LastResult().text == "untrusted detail");
  }
  return 0;
#endif

  // Signed in: the same request as before. No refusal of an account becomes a guest join.
  app_hello = signed_in;
  for (const char* code : {"accountChanged", "signedOut", "app_not_ready", "account_required", "no_room"})
  {
    const int before = attempts;
    CHECK(Join(typed) && attempts == before + 1 && request == account_request);
    refuse(code);
    app_hello = signed_out;  // even when the account is gone by then
    Advance(90);
    CHECK(!Searching() && attempts == before + 1 && request == account_request);
    app_hello = signed_in;
  }
  // Any other refusal keeps the library's words, as before.
  CHECK(Join(typed));
  refuse("notHere");
  CHECK(LastResult().text == "untrusted detail");

  // A player can be called like one of the options. That is their name, not an option.
  app_hello = signed_out;
  for (const char* name : {"omc_fingerprint", "omc_engine_release", "omc_profile", "profile", "staging", "account"})
  {
    const auto usual = std::exchange(OmcKit::guest_name, name);
    CHECK(Join(typed) && Searching() && Has("\"player_name\":\"" + std::string(name) + "\""));
    CHECK(Has("\"omc_fingerprint\":\"" + keys.fingerprint + "\"") && Has("\"omc_profile\":\"" + keys.profile + "\""));
    CHECK(Has("\"omc_engine_release\":\"" + keys.engine_release + "\"") && Has("\"staging\":true"));
    CHECK(Has("\"account\":\"auto\""));
    Cancel();
    OmcKit::guest_name = usual;
  }

  // Signed out, with and without the app. A sign-in the library saved itself still wins there.
  for (const char* hello : {no_app, signed_out})
  {
    app_hello = hello;
    const int before = attempts;
    CHECK(Join(typed) && attempts == before + 1 && guest() && Has("\"account\":\"auto\""));
    Cancel();
    CHECK(!Searching());
  }

  // Pending: nothing is sent until the account answer arrives.
  for (const bool account : {true, false})
  {
    app_hello = R"({"app":true,"signedIn":true,"playerPending":true})";
    const int before = attempts;
    CHECK(Join(typed) && Searching() && attempts == before);
    Advance(4);
    CHECK(Searching() && attempts == before);
    app_hello = account ? signed_in : signed_out;
    Poll();
    CHECK(Searching() && attempts == before + 1);
    CHECK(account ? request == account_request : guest());
    Cancel();
  }
  // Signed in without a broker for the whole wait: still the account.
  app_hello = R"({"app":true,"signedIn":true})";
  int before = attempts;
  CHECK(Join(typed));
  Advance(4);
  CHECK(attempts == before);
  Advance(1);
  CHECK(attempts == before + 1 && request == account_request);
  Cancel();
  // The app goes away while its signed-in player waits. The library's own answer is not theirs.
  app_hello = R"({"app":true,"signedIn":true,"playerPending":true})";
  before = attempts;
  CHECK(Join(typed));
  Advance(1);
  app_hello = no_app;
  Poll();
  CHECK(attempts == before + 1 && request == account_request);
  Cancel();
  // No answer at all leaves the choice to the library after the same wait.
  app_hello = nullptr;
  before = attempts;
  CHECK(Join(typed) && attempts == before);
  Advance(5);
  CHECK(attempts == before + 1 && guest() && Has("\"account\":\"auto\""));
  Cancel();
  // A game the app started keeps to the app.
  mock_transport = YG_TRANSPORT_STDIO;
  app_hello = signed_out;
  before = attempts;
  CHECK(Join(typed));
  Advance(5);
  CHECK(attempts == before + 1 && request == account_request);
  Cancel();
  mock_transport = YG_TRANSPORT_LOCAL;
  // A runtime library without the shared host behaves as an older one.
  library_current = false;
  CHECK(Join(typed) && request == account_request);
  Cancel();
  library_current = true;

  // Cancel while the account is pending sends nothing. Cancel in the room leaves it once.
  app_hello = R"({"app":true,"signedIn":true,"playerPending":true})";
  before = attempts;
  int left = cancels;
  CHECK(Join(typed));
  Cancel();
  app_hello = signed_out;
  Advance(90);
  CHECK(!Searching() && attempts == before && cancels == left && LastResult().result == OMC_CANCELLED);
  CHECK(Join(typed));
  Reply(YG_MATCH_STATUS, "room", "Waiting for your friend...");
  Cancel();
  Advance(90);
  CHECK(!Searching() && attempts == before + 1 && cancels == left + 1);

  // These codes have a line of ours, whatever text came with them. Each ends the join.
  for (const auto& [code, line] : std::initializer_list<std::pair<const char*, const char*>>{
           {"no_room", "Couldn't join a room with that code. Check it with your friend. "
                       "Their game must be open, and the room 1v1 with no password."},
           {"room_full", "That room is full. Ask your friend to make a new one."},
           {"room_closed", "Your friend left the room. Ask them for a new code."},
           {"removed", "The host removed you from this room."},
           {"build_mismatch", "Your game versions don't match. Update both games and try again."},
           {"replaced", "You joined this room in another copy of the game. Close that one and try again."},
           {"bad_options", "This game couldn't use that code. Check it, or update the game and try again."},
           {"unsupported", "This game can't join that room. Update the game and try again."}})
  {
    CHECK(Join(typed) && guest());
    before = attempts;
    Reply(YG_MATCH_STATUS, "room", "Waiting for your friend...");
    refuse(code);
    CHECK(!Searching() && LastResult().result == OMC_SEARCH_FAILED && LastResult().text == line);
    Advance(90);
    CHECK(attempts == before);
  }
  // Any other code shows the site's own text (never logged), or one plain line without a text.
  // The library retries a busy site itself, so the kit never sends the join again.
  for (const char* code : {"busy", "rate", "matchmaking_paused", "app_not_ready", "unreachable", "timeout",
                           "transient", "multiplayer_off", "signedOut", "accountChanged", "Riley42", ""})
    for (const char* text : {"untrusted detail", "", R"({"code":"Riley42"})"})
    {
      CHECK(Join(typed) && guest());
      before = attempts;
      status_json = std::string(R"({"queued":false,"retry_after":2,"code":")") + code + "\"}";
      Reply(YG_MATCH_FAILED, "idle", text);
      status_json.clear();
      CHECK(!Searching() && LastResult().text == (*text == 'u' ? text :
            "Couldn't join that room. Try again, or ask your friend for a new code."));
      Advance(90);
      CHECK(attempts == before);
    }
  // Nobody there: today's line.
  CHECK(Join(typed));
  Reply(YG_MATCH_STATUS, "room");
  Advance(60);
  CHECK(!Searching() && LastResult().text.starts_with("Nobody was in that room after 60 seconds."));

  // The game's own name replaces the library's placeholder, for a guest only.
  for (const char* identity : {"guest", "library"})
  {
    CHECK(Join(typed) && guest());
    status_json = std::string(R"({"queued":false,"identity":")") + identity + "\"}";
    reply.ticket_len = std::snprintf(reply.ticket, sizeof reply.ticket, "OMC_PLAYER_NAME=Player\n");
    Reply(YG_MATCH_READY);
    CHECK(OmcKit::source == OmcKit::MatchSource::Private);
    CHECK(launch == (std::string_view(identity) == "guest" ? "OMC_PLAYER_NAME=Example#123\n" :
                                                             "OMC_PLAYER_NAME=Player\n"));
    status_json.clear();
    OmcKit::Leave();
    Poll();
    Poll();
  }

  // A player whose name is an option's name doesn't lose the option.
  OmcKit::guest_name = "account";
  CHECK(Join(typed) && Has("\"account\":\"auto\"") && Has("\"player_name\":\"account\""));
  Cancel();
  // A game with its own accounts asks for that sign-in and says so in the caller's box too.
  OmcKit::guest_account = "Brawl Online";
  OmcKit::guest_name.clear();
  before = attempts;
  std::string why;
  CHECK(!Join(typed, &why) && attempts == before && !Searching());
  CHECK(why == "Sign in to Brawl Online to play across games." && LastResult().text == why);
  return 0;
}

#if YG_MATCH_GUEST_ROOM
static void Refuse(const char* code, const char* text = "site words")
{
  status_json = std::string(R"({"queued":false,"code":")") + code + "\"}";
  Reply(YG_MATCH_FAILED, "idle", text);
  status_json.clear();
}

// A code typed while the game still loads. The account is remembered from the moment of typing.
static int TypedLoadingTests()
{
  using namespace OmcKitFind;
  ready = true;
  app_hello = signed_in;
  CHECK(JoinRoom("abc123"));
  const auto account_request = request;
  Cancel();
  constexpr auto pending = R"({"app":true,"signedIn":true,"playerPending":true})";
  const auto join = [&](std::initializer_list<const char*> hellos) {
    ready = false;
    const int before = attempts;
    app_hello = *hellos.begin();
    if (!Join("abc123"))
      return false;
    for (const char* hello : hellos)
    {
      app_hello = hello;
      if (hello != *hellos.begin())
        Advance(1);
      if (attempts != before || !Searching())
        return false;
    }
    ready = true;
    Poll();
    return attempts == before + 1;
  };
  // The app is signed in as the player types, then closes. The library then answers for itself.
  for (const char* hello : {signed_in, pending})
  {
    CHECK(join({hello, no_app}) && request == account_request);
    Cancel();
  }
  // The same when the app's answer only comes during the load.
  CHECK(join({nullptr, signed_in, no_app}) && request == account_request);
  Cancel();
  // A player who was signed out all along still joins as a guest, and so does one who signs out.
  for (const char* hello : {no_app, signed_out})
  {
    CHECK(join({hello, hello}) && Has("\"guest\":true"));
    Cancel();
  }
  CHECK(join({signed_in, signed_out}) && Has("\"guest\":true"));
  Cancel();
  // Cancel during the load sends nothing.
  ready = false;
  app_hello = signed_out;
  const int before = attempts;
  CHECK(Join("abc123"));
  Cancel();
  ready = true;
  Advance(90);
  CHECK(attempts == before && !Searching());
  return 0;
}

// A room that needs an account: the ordinary request follows once, which opens the browser sign-in.
static int TypedAccountTests()
{
  using namespace OmcKitFind;
  constexpr auto line = "This room needs a YouGame account. Sign in to YouGame, then try again.";
  ready = true;
  app_hello = signed_in;
  CHECK(JoinRoom("abc123"));
  const auto account_request = request;
  int before = attempts;
  // Never for a room from the app, or for a player who joined with an account.
  Refuse("account_required");
  CHECK(!Searching() && attempts == before && LastResult().text == "site words");
  CHECK(Join("abc123"));
  before = attempts;
  Refuse("account_required");
  CHECK(!Searching() && attempts == before && LastResult().text == line);

  app_hello = signed_out;
  // A long sign-in that works: the room's minute starts when it is done, and then still ends the wait.
  CHECK(Join("abc123"));
  Refuse("account_required");
  Reply(YG_MATCH_STATUS, "signing_in", "Sign in to YouGame in your browser...");
  Advance(120);
  Reply(YG_MATCH_STATUS, "queue");
  before = cancels;
  Poll();
  CHECK(Searching() && cancels == before);
  Advance(50);
  CHECK(Searching() && cancels == before);
  Advance(15);
  CHECK(!Searching() && cancels == before + 1);

  // Refused again, or no way to sign in from here: one line, and no third request.
  for (const char* code : {"account_required", "signedOut"})
  {
    before = attempts;
    CHECK(Join("abc123") && Has("\"guest\":true"));
    Refuse("account_required");
    CHECK(Searching() && attempts == before + 2 && mode == "room" && request == account_request);
    Reply(YG_MATCH_STATUS, "signing_in", "Sign in to YouGame in your browser...");
    CHECK(Searching() && OSD::last == "Sign in to YouGame in your browser...");
    Advance(120);  // the room's minute starts after the sign-in
    CHECK(Searching());
    Refuse(code);
    CHECK(!Searching() && LastResult().text == line);
    Advance(90);
    CHECK(attempts == before + 2);
  }
  // A failed sign-in says so in the library's words. Any other refusal keeps its own line.
  for (const auto& [code, text] : {std::pair{"", "Couldn't sign in. Try again."},
                                   std::pair{"room_full", "That room is full. Ask your friend to make a new one."}})
  {
    CHECK(Join("abc123"));
    Refuse("account_required");
    before = attempts;
    Refuse(code, "Couldn't sign in. Try again.");
    CHECK(!Searching() && attempts == before && LastResult().text == text);
  }
  // Only that refusal does this.
  for (const char* code : {"no_room", "removed", "build_mismatch", "signedOut", "busy"})
  {
    CHECK(Join("abc123"));
    before = attempts;
    Refuse(code);
    CHECK(!Searching() && attempts == before);
  }
  // After the sign-in the match has the account's name, not the game's.
  CHECK(Join("abc123"));
  Refuse("account_required");
  reply.ticket_len = std::snprintf(reply.ticket, sizeof reply.ticket, "OMC_PLAYER_NAME=Player\n");
  Reply(YG_MATCH_READY);
  CHECK(launch == "OMC_PLAYER_NAME=Player\n" && OmcKit::source == OmcKit::MatchSource::Private);
  OmcKit::Leave();
  Poll();
  Poll();
  // Cancel during the sign-in ends it.
  CHECK(Join("abc123"));
  Refuse("account_required");
  before = attempts;
  Cancel();
  Advance(90);
  CHECK(!Searching() && attempts == before);
  return 0;
}

// A friend's match by typed code is never the queue's, however it ends and even right after a search.
static int TypedEndsTests()
{
  using namespace OmcKitFind;
  ready = true;
  std::any setup;
  for (const char* hello : {no_app, signed_out, signed_in})
    for (const char* phase : {"meeting", "loading", "playing"})
      for (const char* line : {"left:quit", "left:timeout", "left:unreachable", "void_all", "desync",
                               "You left the match", "Match over"})
        for (const auto quit : {OmcKit::Profile::Quit::None, OmcKit::Profile::Quit::There})
        {
          app_hello = hello;
          CHECK(Find(QUEUE, "{}"));
          Reply(YG_MATCH_READY);  // a queue match first, cancelled by the player
          CHECK(OmcKit::source == OmcKit::MatchSource::Queue && OmcKit::detail::MatchEnd().from_queue);
          Cancel();
          OmcKit::Leave();
          Poll();
          Poll();
          CHECK(Join("abc123") && mode == "room" && Has("\"guest\":true") == (hello != signed_in));
          status_json = R"({"queued":false,"identity":"guest"})";
          Reply(YG_MATCH_READY);
          status_json.clear();
          CHECK(OmcKit::source == OmcKit::MatchSource::Private && !OmcKit::detail::MatchEnd().from_queue);
          OmcKit::detail::DriverNote(phase, "", false, {}, setup);
          const int before = attempts;
          OmcKit::detail::QuitBy(quit);
          OmcKit::detail::DriverNote("over", line, false, {}, setup);
          driver = OmcKit::DriverState::Over;
          const auto end = OmcKit::detail::MatchEnd();
          CHECK(!end.ResumeQueue() && !end.waiting_for_menu && !OmcKit::detail::PendingResume());
          CHECK(end.outcome.text.find("Searching again") == std::string::npos);
          Poll();
          CHECK(State() == SearchState::Ended && LastResult().text == end.outcome.text);
          Advance(90);
          CHECK(!Searching() && attempts == before);
        }
  return 0;
}

// Nothing of a typed code reaches the next search, room or code.
static int TypedStateTests()
{
  using namespace OmcKitFind;
  ready = true;
  app_hello = signed_out;
  CHECK(Find(QUEUE, "{}"));
  const auto queue_request = request;
  Cancel();
  CHECK(JoinRoom("abc123"));
  const auto room_request = request;
  Cancel();
  uint64_t waiting = 1;
  const auto shared = [&] {
    OmcKitPool::Search(waiting, [](uint64_t) { return true; }, [](uint64_t) { return true; }, shared_target);
  };
  shared();
  const auto shared_request = request;
  CHECK(Has("\"guest\":true") && Has("\"mode\":\"unranked\"") && !Has("account"));
  Cancel();
  for (const char* end : {"cancel", "refused", "replaced", "account"})
    for (const char* next : {"queue", "room", "shared", "code"})
    {
      const std::string_view how = end, what = next;
      CHECK(Join("abc123") && Has("\"guest\":true"));
      if (how == "cancel")
        Cancel();
      else if (how == "refused")
        Refuse("room_full");
      else if (how == "account")
        Refuse("account_required");
      ++waiting;
      if (what == "shared" && Searching())
      {
        // The game's own search never replaces a join that is still on.
        const auto running = request;
        shared();
        CHECK(Searching() && request == running);
      }
      else if (what == "queue")
        CHECK(Find(QUEUE, "{}") && request == queue_request);
      else if (what == "room")
        CHECK(JoinRoom("abc123") && request == room_request);
      else if (what == "shared")
      {
        shared();
        CHECK(Searching() && request == shared_request);
      }
      else
        CHECK(Join("def456") && Has("\"room\":\"def456\"") && !Has("abc123") && Has("\"guest\":true"));
      if (what == "queue" || what == "room")
      {
        const int before = attempts;
        Refuse("no_room");
        CHECK(!Searching() && attempts == before && LastResult().text == "site words");
      }
      Cancel();
    }

  // A site's text is one clean line on screen.
  for (const auto& [text, shown] : {std::pair{"Come back\nlater\x1b\t\x7f now \x01", "Come back later now"},
                                    std::pair{"\x1b\n\x01", "Couldn't join that room. Try again, or ask your "
                                                            "friend for a new code."}})
  {
    CHECK(Join("abc123"));
    Refuse("busy", text);
    CHECK(LastResult().text == shown && OSD::last == shown);
  }

  // A code the kit can't start doesn't show the last code's reason.
  CHECK(Join("abc123"));
  Refuse("room_full");
  Poll();
  OmcKit::detail::shared_launch.emplace();
  std::string why;
  CHECK(!Join("def456", &why) && why == "Couldn't join that room.");
  OmcKit::detail::shared_launch.reset();
  return 0;
}
#endif

static int RaceTests()
{
  using namespace OmcKitFind;
  using Driver = OmcKit::DriverState;
  app_hello = signed_in;
  uint64_t waiting = 0;
  int claims = 0;
  bool lost = false;
  auto check = [&](uint64_t gen) { return waiting == gen; };
  auto claim = [&](uint64_t gen) {
    if (lost || !check(gen))
      return false;
    waiting = 0;
    ++claims;
    return true;
  };
  auto tick = [&] {
    OmcKitPool::Search(waiting, check, claim,
        R"({"mode":"unranked","pool":"omc-0:pplus","own_mm":"brawlonline","ask_sign_in":false})");
  };
  CHECK(!OmcKitPool::InstallYouGame());
  tick();
  waiting = 1;
  tick();
  CHECK(!attempts);  // server first, and no driver yet
  ready = true;
  tick();
  tick();
#if OMC_KIT_POOL_FIRST
  CHECK(waiting == 1 && attempts == 1 && !claims && Searching());
  Reply(YG_MATCH_FAILED, "refused");
  tick();
  CHECK(waiting == 1 && attempts == 1 && !claims && !Searching());
  auto other = [&] {
    OmcKitPool::Search(waiting, check, claim, R"({"mode":"duo","own_mm":"example"})");
  };
  ++waiting;
  other();
  CHECK(attempts == 2 && Has("example") && Searching() && !claims);
  Reply(YG_MATCH_READY);
  waiting = 0;
  OmcKitFind::Poll();
  CHECK(!OmcKit::InMatch() && released == 1 && LastResult().reason == "didnt-start");
  return 0;
#else
  CHECK(attempts == 1 && Searching() && Has("brawlonline") && Has("omc-0:pplus") &&
        Has("\"ask_sign_in\":false"));
  Reply(YG_MATCH_STATUS, "proposed");
  Reply(YG_MATCH_STATUS, "queue");
  tick();
  CHECK(attempts == 1 && waiting == 1 && !claims && LastResult().result == OMC_PEER_LEFT);
  waiting = 2;
  tick();
  CHECK(cancels == 1 && attempts == 2 && Searching());
  Reply(YG_MATCH_READY);
  CHECK(driver == Driver::Meeting && waiting == 2 && !claims);
  waiting = 0;  // server go during HELLO
  Poll();
  tick();
  CHECK(!OmcKit::InMatch() && !claims && released == 1 && LastResult().reason == "didnt-start");

  waiting = 3;
  tick();
  Reply(YG_MATCH_READY);
  driver = Driver::Choosing;
  lost = true;  // server wins between still_here and the claim under its lock
  Poll();
  tick();
  CHECK(!claims && released == 2 && attempts == 3 && !OmcKit::InMatch());
  lost = false;
  waiting = 4;
  tick();
  Reply(YG_MATCH_READY);
  Poll();
  CHECK(waiting == 4 && !claims);
  driver = Driver::Choosing;
  Poll();
  tick();
  driver = Driver::Playing;
  Poll();
  CHECK(!waiting && claims == 1 && released == 2 && State() == SearchState::Playing);
  OmcKit::Leave();
  Poll();
  waiting = 5;
  tick();
  Reply(YG_MATCH_FAILED, "refused", "Unavailable");
  tick();
  CHECK(waiting == 5 && attempts == 5 && claims == 1 && !Searching());
  CHECK(Find("invite"));
  waiting = 0;
  tick();
  CHECK(Searching() && mode == "invite");  // replacing Find disowns the old generation
  Cancel();
  waiting = 6;
  tick();
  OmcKitPool::Busy();
  tick();
  CHECK(!Searching() && LastResult().reason == "busy");
  waiting = 7;
  tick();
  Reply(YG_MATCH_READY);
  const int before = released;
  OmcKitPool::DidntStart();
  OmcKitPool::Busy();
  CHECK(!OmcKit::InMatch() && released == before + 1 && LastResult().reason == "didnt-start");
  return 0;
#endif
}

int PoolTests();

static int Deadlines()
{
  using namespace std::chrono;
  OmcKit::FrameDeadline clock;
  OmcKit::FrameDeadline::Clock::time_point now{};
  clock.Reset(now);
  // 600 frames in exactly ten seconds. Include misses from work and from waking late.
  for (int i = 0; i < 600; ++i)
  {
    const auto frame = microseconds(16666 + (i % 3 != 0));
    const auto due = clock.Next(static_cast<uint32_t>(frame.count()), 0);
    CHECK(due >= now + frame - 2ms);
    now = i % 60 == 10 ? now + frame + 7ms : due;
    if (i % 60 == 30)
      now += 3500us;
    clock.Arrived(now);
  }
  CHECK(now.time_since_epoch() == 10s);
  // A pause keeps at most eight steps. Explicit sync corrections take priority.
  now = clock.Next(16683, 0) + 2s;
  clock.Arrived(now);
  for (int adjustment : {2000, -2000})
  {
    const auto due = clock.Next(16683, adjustment);
    CHECK(due == now + microseconds(16683 + adjustment));
    now = due;
    clock.Arrived(now);
  }
  for (int i = 0; i < 9; ++i)
  {
    const auto due = clock.Next(16683, 0);
    CHECK(due == now + (i < 8 ? 14683us : 16683us));
    now = due;
    clock.Arrived(now);
  }
  now = clock.Next(16683, 0) + 5ms;
  clock.Arrived(now);
  now += 1s;
  clock.Reset(now);  // a new match or a deliberate network wait
  CHECK(clock.Next(16683, 0) == now + 16683us);
  return 0;
}

int main(int argc, char** argv)
{
  if (argc == 2 && std::string(argv[1]) == "--deadlines")
    return Deadlines();
  CHECK(!OmcKitFind::EnableOmc1());
  // Both the old online mock and the no-library build must keep ordinary
  // Find, without silently reusing an unresolved seat after a downgrade.
  OmcKitPool::YouGame member;
  member.journal = OmcKit::DataDir() + ".json";
  CHECK(OmcKitPool::InstallYouGame(member));
  std::ofstream(member.journal) << "{";
  CHECK(!OmcKitPool::InstallYouGame(member));
  std::filesystem::remove(member.journal);
  if (argc == 2 && std::string(argv[1]) == "--none")
  {
    CHECK(!OmcKitPool::InstallYouGame() && !OmcKitPool::Pending(1));
    int count = 0;
    OmcKitFind::SetNotice([](void* ctx, const char*, bool) { ++*static_cast<int*>(ctx); }, &count);
    OmcKitPool::Search(0, {}, {});
    for (int i = 0; i < 10; ++i)
      OmcKitPool::Search(1, [](uint64_t) { return true; }, [](uint64_t) { return false; });
    CHECK(count == 1 && OSD::last.starts_with("Cross-play is unavailable."));
    OmcKitFind::SetNotice(nullptr, nullptr);
    OmcKitMenu::Search("unranked");
    CHECK(!OmcKitFind::Available() && !OmcKitFind::Searching());
    CHECK(OmcKitMenu::State().phase == OmcKitMenu::Phase::Failed);
    CHECK(!OSD::last.empty() && OmcKitMenu::State().text == OSD::last);
    return 0;
  }
  if (argc == 2 && std::string(argv[1]) == "--no-app")
    return GuestTest(no_app);
  if (argc == 2 && std::string(argv[1]) == "--signed-out")
    return GuestTest(signed_out);
  if (argc == 2 && std::string_view(argv[1]).starts_with("--retry-"))
    return RetryTests(argv[1]);
  if (argc == 2 && std::string(argv[1]) == "--account-retry")
    return AccountRetryTests();
  if (argc == 2 && std::string(argv[1]) == "--admission-retry")
    return AdmissionRetryTests();
  if (argc == 2 && std::string(argv[1]) == "--guest-change")
    return GuestChangeTests();
  if (argc == 2 && std::string(argv[1]) == "--guest-retry")
    return GuestRetryTests();
  if (argc == 2 && std::string(argv[1]) == "--access")
    return AccessTests();
  if (argc == 2 && std::string(argv[1]) == "--refusals")
    return RefusalTests();
  if (argc == 2 && std::string(argv[1]) == "--exclusions")
    return Exclusions();
  if (argc == 2 && std::string(argv[1]) == "--typed-room")
    return TypedRoomTests();
#if YG_MATCH_GUEST_ROOM
  if (argc == 2 && std::string(argv[1]) == "--typed-loading")
    return TypedLoadingTests();
  if (argc == 2 && std::string(argv[1]) == "--typed-account")
    return TypedAccountTests();
  if (argc == 2 && std::string(argv[1]) == "--typed-ends")
    return TypedEndsTests();
  if (argc == 2 && std::string(argv[1]) == "--typed-state")
    return TypedStateTests();
#endif
  if (argc == 2 && std::string(argv[1]) == "--race")
    return RaceTests();
#ifdef OMC_KIT_TEST_CLOCK
  if (argc == 2 && std::string(argv[1]) == "--pool")
  {
    ready = true;
    return PoolTests();
  }
#endif
  if (argc == 4 && std::string_view(argv[1]) == "--queue-wait")
    return QueueWait(std::string_view(argv[2]) == "shared", argv[3]);
  if (argc == 2 && std::string(argv[1]) == "--search")
    return SearchTests();
  if (argc == 2 && std::string(argv[1]) == "--archive")
    return ArchiveTests();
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
  if (mode != "queue" || !Has("\"omc_fingerprint\":\"" + keys.fingerprint + "\"") ||
      !Has(R"("omc_profile":"toy@0")") || !Has("net-1") || !Has("keep") ||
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
        Has("omc_fingerprint") || Has("old") || !Has(R"("omc_engine_release":"net-1")"))
      return 5;
  }
  if (!OmcKitFind::JoinRoom("abc123") || mode != "room" || !Has("abc123") ||
      Has("omc_fingerprint") || Has("old") || !Has(R"("omc_engine_release":"net-1")"))
    return 6;

  keys.engine_release.clear();
  if (!OmcKitFind::Find("queue", stale) || Has("omc_fingerprint") || Has("omc_engine_release"))
    return 7;
  return 0;
}
