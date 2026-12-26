// A live toy match through the real driver, then Watch through Dolphin's mock hooks.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKit.h"
#include "OmcKitBoot.h"
#include "OmcKitEvents.h"
#include "OmcProfile.h"
#include "Common/FileUtil.h"
#include "Core/ConfigManager.h"
#include "Core/System.h"
#include "InputCommon/GCPadStatus.h"
#include "check.h"
#include "toy.h"
#include "../../src/evidence.h"
#include "OmcKitFind.h"
#include <yougame_online.h>
#include <fstream>
#ifdef QT_WIDGETS_LIB
#include <QApplication>
#include <QElapsedTimer>
#include <QLabel>
#include <QMainWindow>
#include <QStackedWidget>
#include <QStatusBar>
#include <QTimer>
#include "Core/Core.h"
#include "OmcKitQt.h"
#endif
#if OMC_KIT_YG_CLIENT
#include "../../src/bytes.h"
#include <charconv>
#include <chrono>
#include <mutex>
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
static int runs, starts, ends, offers;
static std::string_view qt_end;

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
  // The session is there and has not said HELLO yet.
  void OfferFeatures(omc_session* session) const override
  {
    ++offers;
    CHECK(session && !omc_offer_stage_hazards(session));
  }
  std::vector<HookSpec> Hooks() const override { return {}; }
  uint32_t BoundaryAddress() const override { return 0x80017504; }
  bool Loaded(const Guest&) const override { return true; }
  void OnHook(int, const Guest&, Cpu&) override {}
  At Boundary(const Guest&) override
  {
    if (!started)
      return At::Outside;
    return holding++ < 3 ? At::Holding : At::Frame;
  }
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
  void Recorded(const omc_record& record) override
  {
    CHECK(!waits && !started && std::string_view(omc_record_get(&record, "profile")) == TOY_PROFILE);
    recorded = true;
  }
  int Load(const uint8_t* setup, size_t len) override
  {
    CHECK(recorded && len == 8 && setup[1] == 9 && kit->LocalPorts() == 3 && !kit->Host());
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
  uint64_t Hash() override { return toy_l1(&game) ^ (qt_end == "--qt-error" && runs == 31); }
  int Over(uint32_t frame, omc_result*) override { return frame + 1 == game.end; }
  void Ended(const char*) override { ++ends; }
  std::vector<std::string> SelfTest(const Guest&, const char*) override { return {}; }
  int waits = 0, holding = 0;
  bool started = false, recorded = false;
};

namespace OmcKit
{
const ProfileEntry omc_kit_profiles[] = {{"mock", []() -> Profile* { return new Game; }}};
const int omc_kit_profile_count = 1;
}

static WatchProgress RunSelected(bool cancel, const char* data = "watch-output");

static void SharedEnv(const char* id)
{
#ifdef _WIN32
  _putenv_s("YOUGAME_WATCH_SHARED", id);
#else
  setenv("YOUGAME_WATCH_SHARED", id, 1);
#endif
}

static void ForkArgs(const fs::path& file)
{
  for (bool shared : {true, false})
  {
    SharedEnv(shared ? "shared:0123456789abcdef0123456789abcdef" : "");
    for (std::string exec : {"-e", "--exec", ""})
    {
      std::vector<std::string> kept = {
          "dolphin", "--mods-room", "X", "--harness-port", "1234", "-i", "foo", "-mod", "bar",
          "-slot", "baz", "-u", "User Files", "-C", "Dolphin.Core.DefaultISO=My Disc",
          "-v", "Metal", "-a", "HLE", "--batch", "-extra", "also a path.iso"};
      char target[] = "Launcher File.dol", replay[] = "--omc-replay";
      auto path = file.string();
      std::vector<char*> args, expected;
      for (auto& arg : kept)
      {
        if (arg == "-u")  // boot path between the fork's options and Dolphin's
        {
          if (!exec.empty())
            args.push_back(exec.data());
          args.push_back(target);
        }
        args.push_back(arg.data());
        expected.push_back(arg.data());
      }
      if (!shared)
      {
        expected = args;  // file Watch leaves the boot in Dolphin's command line
        args.insert(args.end(), {replay, path.data()});
      }
      int n = static_cast<int>(args.size());
      args.push_back(nullptr);
      CHECK(ParseWatchArgs(n, args.data()) && Watching() == !shared);
      CHECK(OmcKit::detail::app_watch_launch);
      CHECK(n == static_cast<int>(expected.size()) && !args[n]);
      for (int i = 0; i < n; ++i)
        CHECK(args[i] == expected[i]);
      CHECK(WatchTargets() == std::vector<std::string>{target});
      if (!shared)
      {
        Detach();
        CHECK(WatchTargets().empty());
      }
    }
  }
}

static void LaunchArgs()
{
  char program[] = "dolphin", batch[] = "-b", exec[] = "-e", file[] = "Launcher File.dol";
  for (const char* bad : {"", "shared:bad", "shared:0123456789abcdef0123456789abcdeF",
                          "shared:0123456789abcdef0123456789abcdef0",
                          "shared:0123456789abcdef0123456789abcde",
                          "public:0123456789abcdef0123456789abcdef"})
  {
    SharedEnv(bad);
    char* args[] = {program, batch, exec, file, nullptr};
    int n = 4;
    CHECK(ParseWatchArgs(n, args) && !Watching() && WatchTargets().empty());
    CHECK(!OmcKit::detail::app_watch_launch);
    CHECK(n == 4 && args[1] == batch && args[2] == exec && args[3] == file && !args[4]);
  }
  SharedEnv("shared:0123456789abcdef0123456789abcdef");
  char first[] = "--exec=disc one", second[] = "--exec", end[] = "--", path[] = "disc three";
  char* args[] = {program, batch, first, second, file, end, path, nullptr};
  int n = 7;
  CHECK(ParseWatchArgs(n, args) && n == 3 && !Watching());
  CHECK(args[1] == batch && args[2] == end && !args[3]);
  CHECK(WatchTargets() == std::vector<std::string>({"disc one", file, path}));
  SharedEnv("");
  CHECK(ParseWatchArgs(n, args) && WatchTargets().empty());
}

static WatchProgress Play(const fs::path& file, bool app = false, bool cancel = false)
{
  runs = starts = ends = 0;
  if (app)
  {
    auto path = file.string();
    char arg[] = "game", flag[] = "--omc-replay", other[] = "--existing";
    char exec[] = "-e", target[] = "Launcher File.dol";
    char* argv[] = {arg, other, flag, path.data(), exec, target, nullptr};
    int argc = 6;
    CHECK(ParseWatchArgs(argc, argv) && Watching());
    CHECK(argc == 4 && argv[1] == other && argv[2] == exec && argv[3] == target && !argv[4]);
    CHECK(WatchTargets() == std::vector<std::string>{target});
  }
  else
    CHECK(PlayReplay(file) == Launch::Watch);
  return RunSelected(cancel);
}

#ifdef QT_WIDGETS_LIB
// Exercise the actual parser, driver result, Qt timer and client shutdown.
// Only Dolphin's asynchronous core teardown is simulated here.
static void CheckQtEnd(const WatchProgress& status)
{
  const bool menu = qt_end == "--qt-menu";
  CHECK(status.phase == (qt_end == "--qt-error" ? WatchPhase::Error : WatchPhase::Complete));
  CHECK(status.phase == WatchPhase::Error ? status.reason.find("frame 150") != std::string::npos :
                                            status.reason == "Replay finished");
  char name[] = "watch";
  char* argv[] = {name, nullptr};
  int argc = 1;
  QApplication app(argc, argv);
  QMainWindow window;
  auto* stack = new QStackedWidget(&window);
  window.setCentralWidget(stack);
  stack->addWidget(new QWidget);
  OmcKitQt::InstallWatch(&window, [] { CHECK(false); });
  auto* timer = OmcKitQt::detail::PollTimer(&window);
  auto tick = [&] { CHECK(QMetaObject::invokeMethod(timer, "timeout")); };
  Core::state = Core::State::Running;
  tick();
  CHECK(Core::stops == 1 && Attached());
  Core::state = Core::State::Stopping;
  Detach();
  tick();
  Core::state = Core::State::Uninitialized;
  tick();
  const auto reason = QString::fromStdString(status.reason);
  if (menu)
    CHECK(window.statusBar()->currentMessage() == reason);
  else
  {
    auto* page = qobject_cast<QLabel*>(stack->currentWidget());
    CHECK(page && page->text() == reason);
  }
  QElapsedTimer elapsed;
  elapsed.start();
  QTimer::singleShot(menu ? 3400 : 5000, Qt::PreciseTimer, [] { QCoreApplication::exit(1); });
  CHECK(app.exec() == (menu ? 1 : 0));
  CHECK(elapsed.elapsed() >= 2950 && timer->isActive() == menu && Core::stops == 1);
}
#endif

static WatchProgress RunSelected(bool cancel, const char* data)
{
  CHECK(Watching() && WatchStatus().phase == WatchPhase::Loading);
  CHECK(detail::watch_frame_ticks == UINT64_MAX);
  CHECK(!OmcKitFind::Available() && !OmcKitFind::Find());
  OmcKitFind::Poll();
  // The usual live guard must select offline Attach even without a rollback ring.
  Boot guard(true, {.data_dir = data, .receipt = [](void*, const uint8_t*, size_t) { CHECK(false); },
                    .app_pad = [](int, GCPadStatus*) { CHECK(false); return false; },
                    .engine_release = "toy-1", .honours_pacing = true}, {});
  CHECK(guard.installed);
  PatchHooks(Core::System::GetInstance());
  CHECK(QueueAdmission().profile.empty() && HostCode().empty());
  OmcKitFind::Poll();
  int playing_before_frame = 0;
  for (int i = 0; i < 400 && !WatchStatus().Done(); ++i)
  {
    CHECK(!OwnsPacing());
    FrameBoundary();
    const auto progress = WatchStatus();
    if (!runs && progress.phase == WatchPhase::Playing)
      ++playing_before_frame;
    CHECK((detail::watch_frame_ticks != UINT64_MAX) == (runs > 0));
    if (runs)
      CHECK(playing_before_frame >= 3);
    GCPadStatus pad{};
    pad.button = 123;
    CHECK(Pad(0, &pad) && pad.button == (i < 2 ? 4 : 0));
    if (cancel && runs == 3)
      Leave();
  }
  const auto status = WatchStatus();
  CHECK(status.Done() && !InMatch());
#ifdef QT_WIDGETS_LIB
  if (!qt_end.empty())
  {
    CheckQtEnd(status);
    return status;
  }
#endif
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
  CHECK(detail::watch_frame_ticks == UINT64_MAX);
  CHECK(Core::System::GetInstance().determinism.empty());
  return status;
}

static void StarterSaves(const fs::path& root, const fs::path& file)
{
  const auto sys = root / "Sys";
  const auto live = root / "custom NAND";
  const auto replay = root / "playback NAND";
  const fs::path save = "title/00010000/41424344/data";
  const auto source = sys / "NetplaySave" / save;
  fs::create_directories(source);
  CHECK(std::ofstream(source / "banner.bin", std::ios::binary) << std::string(0x72a0, 'b'));
  CHECK(std::ofstream(source / "unlocks") << "abc");
  CHECK(std::ofstream(source.parent_path() / "title.tmd") << "excluded");
  File::sys_path = sys.generic_string();
  File::session_root = live.generic_string();
  const auto boot = [] {
    Boot guard(true, {}, {.save = [](int64_t) {}, .load = [](uint32_t) { return true; }});
    CHECK(guard.installed);
  };
#ifdef _WIN32
  _putenv_s("YOUGAME_STDIO", "");
#else
  unsetenv("YOUGAME_STDIO");
#endif
  boot();
  CHECK(!fs::exists(live));
#ifdef _WIN32
  _putenv_s("YOUGAME_STDIO", "1");
#else
  setenv("YOUGAME_STDIO", "1", 1);
#endif
  fs::create_directory(source / "unsupported");
  boot();
  CHECK(!fs::exists(live / save));
  fs::remove(source / "unsupported");
  boot();
  CHECK(fs::file_size(live / save / "banner.bin") == 0x72a0);
  CHECK(fs::file_size(live / save / "unlocks") == 3);
  CHECK(!fs::exists(live / save.parent_path() / "title.tmd"));
  CHECK(std::ofstream(live / save / "unlocks") << "player");
  boot();
  CHECK(fs::file_size(live / save / "unlocks") == 6);

  // A different session NAND may already contain an empty data directory.
  fs::create_directories(replay / save);
  File::session_root = replay.generic_string();
  CHECK(PlayReplay(file) == Launch::Watch);
  boot();
  CHECK(fs::file_size(replay / save / "unlocks") == 3);
  CHECK(fs::file_size(live / save / "unlocks") == 6);
  File::sys_path.clear();
  File::session_root.clear();
}

static void AbandonedSelection(const fs::path& file)
{
  auto path = file.string();
  char program[] = "game", flag[] = "--omc-replay";
  for (std::string conflict : {"-s", "--save_state", "-m", "--movie", "-s=state", "-m=movie",
                               "--save_state=state", "--movie=movie", "--replay-comm"})
  {
    char value[] = "file";
    char* args[] = {program, conflict.data(), value, nullptr};
    int n = 3;
    CHECK(ParseWatchArgs(n, args) && !Watching() && n == 3);
    SharedEnv("shared:0123456789abcdef0123456789abcdef");
    CHECK(!ParseWatchArgs(n, args) && !Watching());
    CHECK(!OmcKit::detail::shared_launch && !OmcKit::detail::app_watch_launch);
    SharedEnv("");
    char* file_args[] = {program, flag, path.data(), conflict.data(), value, nullptr};
    n = 5;
    CHECK(!ParseWatchArgs(n, file_args) && !Watching());
    CHECK(!OmcKit::detail::app_watch_launch && WatchTargets().empty());
  }
  char* duplicate[] = {program, flag, flag, path.data(), nullptr};
  int count = 4;
  CHECK(!ParseWatchArgs(count, duplicate) && !Watching());
  CHECK(PlayReplay(file) == Launch::Watch);
  {
    Boot blocked(false, {}, {});
    CHECK(!blocked.installed && Watching() && !Attached());
  }
  CHECK(!Watching());
  CHECK(PlayReplay(file) == Launch::Watch);
  {
    Boot guard(true, {}, {});
    CHECK(guard.installed && Watching() && Attached());
  }
  CHECK(!Watching() && !Attached());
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
// Pair the two real driver votes in memory. Only the public projection and
// completed toy receipt cross the fake app boundary.
static std::vector<uint8_t> archive_packet, archive_receipt;
static int Post(void*, const char* suffix, const uint8_t* bytes, size_t len, uint8_t* peer)
{
  static std::mutex lock;
  static std::string vote;
  std::lock_guard guard(lock);
  if (!*suffix)
  {
    archive_packet.assign(bytes, bytes + len);
    return 201;
  }
  CHECK(len > 4);
  if (vote.empty())
  {
    const std::string header(reinterpret_cast<const char*>(bytes + 4), len - 4);
    char hex[129];
    CHECK(yg_json_string(header.c_str(), "signatures.0", hex, sizeof hex) == 128 ||
          yg_json_string(header.c_str(), "signatures.1", hex, sizeof hex) == 128);
    vote = hex;
    return 202;
  }
  for (int i = 0; i < 64; ++i)
  {
    const char* p = vote.data() + 2 * i;
    CHECK(std::from_chars(p, p + 2, peer[i], 16).ptr == p + 2);
  }
  return 200;
}

extern "C" const omc_archive* watch_archive()
{
  static const omc_archive policy{sizeof(omc_archive), TOY_PROFILE, "1v1", 4, 1, {1, 1},
    {{1}, {2}}, nullptr, [](void*, const uint8_t* p, size_t n) -> int {
      return n == 8 && p[1] == 9;
    }, Post};
  return &policy;
}

extern "C" void watch_receipt(const uint8_t* bytes, size_t len)
{
  archive_receipt.assign(bytes, bytes + len);
}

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

static void Push(const fs::path& root, const std::vector<fs::path>& files, std::string_view order)
{
  using namespace OmcKitFind;
  Core::state = Core::State::Uninitialized;
  int boots = 0;
  File::user_path = (root / "User").generic_string() + "/";
  CHECK(fs::path(DataDir()) == root);
  const bool launch = order.starts_with("launch");
  const std::string target = "Launcher/Project+ Netplay Launcher.dol";
  if (launch)
  {
    // The two test drivers choose a fresh match ID on every run.
    const auto header = archive_packet.data() + 4;
    const std::string json(reinterpret_cast<const char*>(header), get32(archive_packet.data()));
    char match[33];
    CHECK(yg_json_string(json.c_str(), "manifest.match", match, sizeof match) == 32);
    SharedEnv(("shared:" + std::string(match)).c_str());
    char program[] = "dolphin", user[] = "-u", folder[] = "User", config[] = "-C";
    char disc[] = "Dolphin.Core.DefaultISO=My Disc", batch[] = "--batch", exec[] = "-e";
    auto path = target;
    char* argv[] = {program, user, folder, batch, config, disc, exec, path.data(), nullptr};
    int argc = 8;
    CHECK(ParseWatchArgs(argc, argv) && !Watching() && !Attached());
    CHECK(argc == 6 && argv[1] == user && argv[2] == folder && argv[3] == batch &&
          argv[4] == config && argv[5] == disc && !argv[6]);
    SharedEnv("");
    Poll();
    CHECK(!yg_connected() && !Watching() && !Find() && !Searching());
  }
  if (order == "qt" || order == "timeout")
  {
    char program[] = "dolphin";
    char* argv[] = {program, nullptr};
    int argc = 1;
    CHECK(ParseWatchArgs(argc, argv));
    GCPadStatus pad{};
    CHECK(!AppPad(0, &pad));
    Poll();
    CHECK(!yg_connected());
    if (order == "timeout")
      Until(yg_connected);  // No window hook: the next polls must eventually start stdio.
  }
  if (order == "late")
  {
    Poll();
    CHECK(yg_connected());
    Until(yg_ready);  // The app has already seen both startup lines.
  }
  const WatchBuild build{{}, {}, {}, "toy-net", "toy-1",
                         [](const char* profile, const char* mode, const uint8_t* p, size_t n) {
                           return std::string_view(profile) == TOY_PROFILE &&
                                  std::string_view(mode) == "1v1" && n == 8 && p[1] == 9;
                         }};
  const auto boot = [&] {
    CHECK(Watching() && !Attached() && WatchStatus().phase == WatchPhase::Loading);
    CHECK(OmcKit::detail::app_watch_launch == launch);
    if (launch)
      CHECK(bool(yg_ready()) == (order != "launchSlowHello") &&
            WatchTargets() == std::vector<std::string>{target});
    ++boots;
  };
  CHECK(EnableWatch(build, boot));
  if (launch)
  {
    int failures = 0;
    SetNotice([](void* ctx, const char* text, bool important) {
      CHECK(important && std::string_view(text) == "Couldn't verify this shared replay.");
      ++*static_cast<int*>(ctx);
    }, &failures);
    Until([&] { return boots || failures; });
    if (order == "launch" || order == "launchSlowHello")
    {
      CHECK(boots == 1 && !failures);
#ifdef QT_WIDGETS_LIB
      if (order == "launch")
      {
        Probe("autoFinish");
        qt_end = order;
      }
#endif
      const auto status = RunSelected(false, root.string().c_str());
      CHECK(status.phase == WatchPhase::Complete && status.checkpoints == 10 && runs == 300);
      if (!qt_end.empty())
      {
        CHECK(!yg_connected());
        return;
      }
    }
    else
      CHECK(!boots && failures == 1 && WatchStatus().phase == WatchPhase::Idle);
    CHECK(!Watching() && !Attached() && !Searching() && WatchTargets().empty());
    CHECK(Core::state == Core::State::Uninitialized);
    CHECK(EnableWatch(build, boot));
    Poll();
    Probe("finished");
    Until(QuitRequested);
    CHECK(boots + failures == 1);
    ShutdownClient();
    return;
  }
  Until(yg_ready);
  CHECK(!EnableWatch({}, {}));
  CHECK(EnableWatch(build, boot));  // Replacing a window must not repeat the announcement.
  Probe("incompatible");
  CHECK(Find() && Searching());
  Probe("searching");
  CHECK(Searching());
  Cancel();

  const auto data = root.string();
  CHECK(Attach({.build = "toy", .engine_release = "toy-1"}));
  CHECK(fs::path(DataDir()).parent_path() == root);
  PatchHooks(Core::System::GetInstance());
  CHECK(!offers);
  const std::string code = HostCode();
  CHECK(!code.empty() && InMatch() && offers == 1);
  Probe("inMatch");
  CHECK(InMatch());
  Detach();
  // A code typed here, and a code the launcher passed, offer the same features.
  CHECK(Attach({.build = "toy", .engine_release = "toy-1"}));
  PatchHooks(Core::System::GetInstance());
  CHECK(JoinCode(code, nullptr) && InMatch() && offers == 2);
  Detach();
#ifdef _WIN32
  _putenv_s("OMC_JOIN_CODE", code.c_str());
#else
  setenv("OMC_JOIN_CODE", code.c_str(), 1);
#endif
  CHECK(Attach({.build = "toy", .engine_release = "toy-2"}));  // another release: a new driver
  PatchHooks(Core::System::GetInstance());
  CHECK(InMatch() && offers == 3);
  Detach();
#ifdef _WIN32
  _putenv_s("OMC_JOIN_CODE", "");
#else
  unsetenv("OMC_JOIN_CODE");
#endif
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
  CHECK(PlayReplay(root / "shared.omr") == Launch::Error && !Watching());
  CHECK(WatchStatus().reason.find("verified") != std::string::npos);
  Detach();
  char id[40];
  CHECK(yg_json_string(yg_hello_json(), "sharedId", id, sizeof id) == 39);
  CHECK(!WatchShared("shared:bad") && !WatchShared("cup/match"));
  static int refused;
  SetNotice([](void*, const char* text, bool important) {
    CHECK(important && std::string_view(text) == "Couldn't verify this shared replay.");
    ++refused;
  }, nullptr);
  Probe("sharedOffer");  // app pushes use the same verification path as the list
  Until([&] { return refused == 1; });
  CHECK(boots == 1 && !Watching());
  for (const char* test : {"noEvidence", "signature", "receipt", "checkpoint", "match", "policy"})
  {
    const int previous = refused;
    Probe(test);
    CHECK(WatchShared(id) && !WatchShared(id));
    Until([&] { return refused != previous; });
    CHECK(refused == previous + 1 && boots == 1 && !Watching() && !Attached());
  }
  runs = starts = ends = 0;
  CHECK(WatchShared(id));
  Until([&] { return boots == 2; });
  const auto shared = RunSelected(false, data.c_str());
  CHECK(shared.phase == WatchPhase::Complete && shared.checkpoints == 10 && runs == 300);
  CHECK(starts == 1 && ends == 1 && refused == 7 && ListReplays(root) == files);
  Probe("finished");
  Until(QuitRequested);
  ShutdownClient();
}
#endif

int main([[maybe_unused]] int count, [[maybe_unused]] char** args)
{
#if OMC_KIT_YG_CLIENT
  if (count == 2 && std::string_view(args[1]) == "--no-client")
  {
    OmcKitFind::Poll();
    CHECK(yg_transport_kind() == YG_TRANSPORT_NONE);
    return 0;
  }
  if (count == 3)
  {
    const auto data = fs::absolute(args[1]);
    CHECK(!record_watch(data.string().c_str()));
    const auto save = [&](const char* name, const std::vector<uint8_t>& bytes) {
      CHECK(!bytes.empty());
      CHECK(std::ofstream(data / name, std::ios::binary)
                .write(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    };
    save("packet", archive_packet);
    save("receipt", archive_receipt);
    const auto recordings = ListReplays(data);
    CHECK(recordings.size() == 2);
    Push(data, recordings, args[2]);
    return 0;
  }
#endif
  LaunchArgs();
  char id[33];
  CHECK(!omc_random_id(id));
  const auto root = fs::absolute(std::string("watch match ") + id);
  CHECK(!record_watch(root.string().c_str()));
  const auto files = ListReplays(root);
  CHECK(files.size() == 2);
#ifdef QT_WIDGETS_LIB
  if (count == 2)
  {
    qt_end = args[1];
    Play(files[0], qt_end != "--qt-menu");
    fs::remove_all(root);
    return 0;
  }
#endif
  ForkArgs(files[0]);
  StarterSaves(root, files[0]);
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
