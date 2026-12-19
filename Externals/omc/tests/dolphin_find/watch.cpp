// A live toy match through the real driver, then Watch through Dolphin's mock hooks.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKit.h"
#include "OmcProfile.h"
#include "Core/ConfigManager.h"
#include "Core/System.h"
#include "InputCommon/GCPadStatus.h"
#include "check.h"
#include "toy.h"
#include "../../src/evidence.h"
#include "OmcKitFind.h"
#include <yougame_online.h>
#if OMC_KIT_YG_CLIENT
#include <chrono>
#include <thread>
#include "Core/Core.h"
#else
const yg_match_api* yg_online_match()
{
  CHECK(!OmcKit::Watching());
  static const yg_match_api api{.next = [](yg_match_event*, omc_link*) { return 0; }};
  return &api;
}
#endif

extern "C" int record_watch(const char*);
namespace fs = std::filesystem;
using namespace OmcKit;
static toy game;
static int runs, starts, ends;

struct Game final : Profile
{
  const char* Name() const override { return TOY_PROFILE; }
  bool Plays(const std::string&, const Guest&) const override { return true; }
  void Configure(omc_drv_config* c) override
  {
    static const uint8_t fp[32] = {42};
    c->pad_bytes = TOY_BYTES;
    c->first_frame = TOY_FIRST;
    c->fingerprint = fp;
    c->check = toy_check;
  }
  std::vector<HookSpec> Hooks() const override { return {}; }
  uint32_t BoundaryAddress() const override { return 0x80017504; }
  bool Loaded(const Guest&) const override { return true; }
  void OnHook(int, const Guest&, Cpu&) override {}
  At Boundary(const Guest&) override { return started ? At::Frame : At::Outside; }
  uint32_t NextFrame(const Guest&) const override { return game.frame; }
  void SetInputs(const Guest&, uint32_t frame, const uint8_t* in, bool rollback) override
  {
    CHECK(frame == game.frame && !rollback);
    ++runs;
    toy_run(&game, in);
  }
  bool LocalPads(const Guest&, uint8_t*, size_t) override { CHECK(false); return false; }
  void Saved(uint32_t) override { CHECK(false); }
  void Restored(uint32_t) override { CHECK(false); }
  size_t Picks(uint8_t*, size_t) override { CHECK(false); return 0; }
  size_t Setup(const uint8_t*, size_t, const uint8_t*, size_t, uint8_t*, size_t) override
  {
    CHECK(false);
    return 0;
  }
  int Load(const uint8_t* setup, size_t len) override
  {
    CHECK(len == 8 && setup[1] == 9 && kit->LocalPorts() == 3 && !kit->Host());
    PadState pad;
    pad.button = 4;
    kit->OverridePad(0, &pad);
    return 0;
  }
  int Barrier(uint8_t*, size_t, size_t*) override { return ++waits == 3; }
  int Start(const uint8_t* setup, size_t len) override
  {
    CHECK(waits == 3 && len == 8 && setup[1] == 9);
    toy_start(&game, setup);
    kit->OverridePad(0, nullptr);
    started = true;
    ++starts;
    return 0;
  }
  uint64_t Hash() override { return toy_l1(&game); }
  int Over(uint32_t frame, omc_result*) override { return frame + 1 == game.end; }
  void Ended(const char*) override { ++ends; }
  std::vector<std::string> SelfTest(const Guest&, const char*) override { return {}; }
  int waits = 0;
  bool started = false;
};

namespace OmcKit
{
const ProfileEntry omc_kit_profiles[] = {{"mock", []() -> Profile* { return new Game; }}};
const int omc_kit_profile_count = 1;
}

static WatchProgress RunSelected(bool cancel, const char* data = "watch-output");

static WatchProgress Play(const fs::path& file, bool app = false, bool cancel = false)
{
  runs = starts = ends = 0;
  if (app)
  {
    auto path = file.string();
    char arg[] = "game", flag[] = "--omc-replay", other[] = "--existing";
    char* argv[] = {arg, other, flag, path.data(), nullptr};
    int argc = 4;
    CHECK(PrepareWatch(argc, argv) == Launch::Watch);
    CHECK(argc == 2 && argv[1] == other && !argv[2]);
  }
  else
    CHECK(PlayReplay(file) == Launch::Watch);
  return RunSelected(cancel);
}

static WatchProgress RunSelected(bool cancel, const char* data)
{
  CHECK(Watching() && WatchStatus().phase == WatchPhase::Loading);
  CHECK(!OmcKitFind::Available() && !OmcKitFind::Find());
  OmcKitFind::Poll();
  CHECK(Attach({.data_dir = data, .receipt = [](void*, const uint8_t*, size_t) { CHECK(false); },
                .app_pad = [](int, GCPadStatus*) { CHECK(false); return false; },
                .engine_release = "toy-1", .honours_pacing = true}));
  PatchHooks(Core::System::GetInstance());
  CHECK(QueueAdmission().profile.empty() && HostCode().empty());
  OmcKitFind::Poll();
  for (int i = 0; i < 400 && !WatchStatus().Done(); ++i)
  {
    CHECK(!OwnsPacing());
    FrameBoundary();
    GCPadStatus pad{};
    pad.button = 123;
    CHECK(Pad(0, &pad) && pad.button == (i < 2 ? 4 : 0));
    if (cancel && runs == 3)
      Leave();
  }
  const auto status = WatchStatus();
  CHECK(status.Done() && !InMatch());
  FrameBoundary();
  CHECK(WatchStatus().frame == status.frame);
  if (status.phase == WatchPhase::Complete)
  {
    auto& id = SConfig::GetInstance().game_id;
    id = "another";
    PatchHooks(Core::System::GetInstance());
    FrameBoundary();
    const auto after = WatchStatus();
    CHECK(after.phase == WatchPhase::Complete && !InMatch());
    CHECK(after.frame == status.frame && after.checkpoints == status.checkpoints && after.reason == status.reason);
    id = "mock";
  }
  Detach();
  CHECK(WatchStatus().phase == WatchPhase::Idle && !Attached() && !Watching());
  return status;
}

static void AbandonedSelection(const fs::path& file)
{
  CHECK(PlayReplay(file) == Launch::Watch);
  char arg[] = "game";
  char* argv[] = {arg, nullptr};
  int argc = 1;
  CHECK(PrepareWatch(argc, argv) == Launch::Normal);
  CHECK(!Watching() && WatchStatus().phase == WatchPhase::Idle);

  // A menu can start a live game without parsing arguments again.
  CHECK(PlayReplay(file) == Launch::Watch);
  CHECK(Install({.app_pad = [](int, GCPadStatus* p) { p->button = 123; return true; }},
                {.save = [](int64_t) {}, .load = [](uint32_t) { return true; }}));
  PatchHooks(Core::System::GetInstance());
  CHECK(!Watching() && HasDriver() && OmcKitFind::Available());
  GCPadStatus pad{};
  CHECK(!Pad(0, &pad) && pad.button == 123);
  Detach();
}

#if OMC_KIT_YG_CLIENT
// The fake app sends the offer before replying to each probe. The reply is a
// barrier on the same pipe, so a negative test never depends on a timed sleep.
static void Until(auto done)
{
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!done())
  {
    CHECK(std::chrono::steady_clock::now() < until);
    OmcKitFind::Poll();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

static void Probe(const char* name)
{
  bool answered = false;
  CHECK(yg_call(name, nullptr, 3, [](void* p, const yg_result* r) {
    CHECK(r->ok);
    *static_cast<bool*>(p) = true;
  }, &answered) > 0);
  Until([&] { return answered; });
}

static void Push(const fs::path& root, const std::vector<fs::path>& files)
{
  using namespace OmcKitFind;
  Core::state = Core::State::Uninitialized;
  int boots = 0;
  CHECK(EnableWatch({root, "toy-build", std::string(64, 'a'), "toy-net", "toy-1"}, [&] {
    CHECK(Watching() && !Attached() && WatchStatus().phase == WatchPhase::Loading);
    ++boots;
  }));
  Until(yg_ready);
  Probe("incompatible");
  CHECK(Find() && Searching());
  Probe("searching");
  CHECK(Searching());
  Cancel();

  const auto data = root.string();
  CHECK(Attach({.build = "toy", .data_dir = data.c_str(), .engine_release = "toy-1"}));
  PatchHooks(Core::System::GetInstance());
  CHECK(!HostCode().empty() && InMatch());
  Probe("inMatch");
  CHECK(InMatch());
  Detach();
  Poll();
  Core::state = Core::State::Paused;
  Probe("paused");
  Core::state = Core::State::Uninitialized;
  CHECK(!boots && !Watching());

  static int errors;
  SetNotice([](void*, const char* text, bool important) {
    if (!important)
      return;
    CHECK(std::string_view(text) == "Couldn't open this replay.");
    ++errors;
  }, nullptr);
  for (const char* test : {"readFailure", "wrongSize", "badBase64", "wrongFile", "corrupt"})
  {
    const int previous = errors;
    Probe(test);
    Until([&] { return errors != previous; });
    CHECK(errors == previous + 1 && !boots && !Watching() && !Attached() && !Searching());
    CHECK(WatchStatus().phase == WatchPhase::Idle);
  }
  // A late read must never take the menu back from a new search.
  Probe("delayed");
  CHECK(Find() && Searching());
  Probe("releaseRead");
  CHECK(errors == 6 && Searching() && !boots && !Watching());
  Cancel();
  Probe("compatible");
  Until([&] { return boots == 1; });
  Probe("watching");
  CHECK(Watching() && boots == 1 && errors == 6);
  for (const auto& entry : fs::directory_iterator(root))
    CHECK(!entry.path().filename().string().starts_with("watch-"));
  const auto status = RunSelected(false, data.c_str());
  CHECK(status.phase == WatchPhase::Complete && runs == 300 && starts == 1 && ends == 1);
  CHECK(status.frame == TOY_FIRST + 299 && status.checkpoints == 10);
  CHECK(ListReplays(root) == files && !fs::exists("watch-output"));
  Probe("finished");
  yg_shutdown();
}
#endif

int main([[maybe_unused]] int count, [[maybe_unused]] char** args)
{
#if OMC_KIT_YG_CLIENT
  if (count == 2)
  {
    const auto data = fs::absolute(args[1]);
    CHECK(!record_watch(data.string().c_str()));
    const auto recordings = ListReplays(data);
    CHECK(recordings.size() == 2);
    Push(data, recordings);
    return 0;
  }
#endif
  char id[33];
  CHECK(!omc_random_id(id));
  const auto root = fs::absolute(std::string("watch match ") + id);
  CHECK(!record_watch(root.string().c_str()));
  const auto files = ListReplays(root);
  CHECK(files.size() == 2);
  AbandonedSelection(files[0]);
  // A test launcher must not turn Watch into a harness run or force an exit.
#ifdef _WIN32
  _putenv_s("OMC_REPLAY", "missing.omr");
  _putenv_s("OMC_OUT", "watch-output.omr");
#else
  setenv("OMC_REPLAY", "missing.omr", 1);
  setenv("OMC_OUT", "watch-output.omr", 1);
#endif
  const auto opened = root / "Replays" / "YouGame Opened";
  fs::create_directory(opened);
  const auto app = opened / "my match.omr";
  fs::copy_file(files[0], app);
  for (const auto& path : {app, files[1]})
  {
    auto status = Play(path, path == app);
    CHECK(status.phase == WatchPhase::Complete && runs == 300 && starts == 1 && ends == 1);
    CHECK(status.frame == TOY_FIRST + 299 && status.checkpoints == 10);
  }
  CHECK(Play(app, true, true).phase == WatchPhase::Cancelled && runs == 3);
  auto* record = omc_record_load_file(app.string().c_str());
  CHECK(record);
  const auto save = [&](const char* name) {
    const auto path = opened / name;
    CHECK(!omc_record_save_file(record, path.string().c_str()));
    return Play(path);
  };
  CHECK(!omc_record_set(record, "mode", "different"));
  CHECK(save("mode.omr").reason.find("mode") != std::string::npos && !starts);
  CHECK(!omc_record_set(record, "mode", "1v1"));
  CHECK(!omc_record_set(record, "profile", "different"));
  CHECK(save("profile.omr").reason.find("profile") != std::string::npos && !starts);
  CHECK(!omc_record_set(record, "profile", TOY_PROFILE));
  CHECK(!omc_record_set(record, "engine_release", "toy-2"));
  auto status = save("release.omr");
  CHECK(status.phase == WatchPhase::Error && status.reason.find("engine release") != std::string::npos && !starts);
  CHECK(!omc_record_set(record, "engine_release", "toy-1"));
  uint64_t start;
  CHECK(!omc_record_start_l1(record, &start));
  omc_record_set_start_l1(record, start ^ 1);
  status = save("start.omr");
  CHECK(status.phase == WatchPhase::Error && !runs && starts == 1 && status.frame == TOY_FIRST);
  omc_record_set_start_l1(record, start);
  omc_result result;
  CHECK(!omc_record_result(record, &result));
  result.final_l1 ^= 1;
  CHECK(!omc_record_set_result(record, &result));
  status = save("last.omr");
  CHECK(status.phase == WatchPhase::Error && status.reason.find("final game state") != std::string::npos);
  result.final_l1 ^= 1;
  result.input_hash ^= 1;
  CHECK(!omc_record_set_result(record, &result));
  status = save("input.omr");
  CHECK(status.phase == WatchPhase::Error && status.reason.find("recorded input") != std::string::npos);
  // Change one real input and re-encode with a valid ENDS checksum.
  std::vector<uint8_t> rows;
  for (uint32_t f = TOY_FIRST + 1; f <= result.final_frame; ++f)
  {
    auto* row = omc_record_input(record, f);
    rows.insert(rows.end(), row, row + TOY_BYTES * 2);
  }
  rows[1] ^= 1;
  for (size_t i = 0; i < rows.size(); i += TOY_BYTES * 2)
    CHECK(!omc_record_add_input(record, TOY_FIRST + 1 + i / (TOY_BYTES * 2), rows.data() + i));
  result.input_hash = omc_record_input_hash(record, result.final_frame);
  CHECK(!omc_record_set_result(record, &result));
  status = save("changed.omr");
  CHECK(status.phase == WatchPhase::Error && status.checkpoints == 1 && status.frame == 150);
  CHECK(status.reason.find("frame 150") != std::string::npos && runs == 31 && ends == 1);
  CHECK(!omc_record_set(record, "fingerprint", "wrong"));
  CHECK(save("files.omr").reason.find("gameplay files") != std::string::npos && !starts);
  omc_record_free(record);
  fs::resize_file(app, 17);
  CHECK(PlayReplay(app) == Launch::Error && WatchStatus().phase == WatchPhase::Error);
  char arg[] = "game", flag[] = "--omc-replay";
  int argc = 1;
  char* argv[] = {arg, flag, nullptr};
  CHECK(PrepareWatch(argc, argv) == Launch::Normal);
  argc = 2;
  CHECK(PrepareWatch(argc, argv) == Launch::Error);
  CHECK(ListReplays(root) == files && !fs::exists("watch-output") && !fs::exists("watch-output.omr"));
  fs::remove_all(root);
}
