// Exercise each adoption verbatim through the kit's actual frame boundary.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "OmcKitBoot.h"
#include "OmcKitSeat.h"
#include "OmcProfile.h"
#include "../../../kits/dolphin-qt/OmcKitKeyboard.h"
#include "BrawlOnline/Engine.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/RollbackManager.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/State.h"
#include "InputCommon/GCPadStatus.h"
#include "check.h"
#include <cstring>
#include <deque>
#include <map>

using namespace OmcKit;
namespace Rollback::Omc { void Install(); }
namespace Rollback { Boot InstallOmc(bool); }
namespace OmcKitPort { void Install(); }

static Core::System& machine = Core::System::GetInstance();
static auto& game = machine.game;
static bool searching, saving, muted;
static int batches, restores, runs, latches, resets;
static std::map<s64, Core::Machine> snapshots;
static std::deque<std::pair<s64, Core::Machine>> slots;
static omc_drv_plan plan;
static Kit* kit;
static uint8_t owned;
static const char* agreed;
static std::string tested_mode;
static std::vector<uint8_t> expected_pads;
static const char* state = "playing";
static int driver_depth = -1, begin_depth = -1, saves;
static std::deque<omc_drv_plan> corrections;

namespace State
{
static bool fail_save;
static int checks;
std::size_t SaveToBuffer(Core::System& s, Common::UniqueBuffer<u8>& buffer)
{
  if (fail_save)
    return 0;
  buffer.resize(sizeof(s.game) + 16);  // capacity exceeds the valid payload
  std::memcpy(buffer.data(), &s.game, sizeof(s.game));
  return sizeof(s.game);
}
bool CheckIfStateLoadIsAllowed(Core::System&)
{
  ++checks;
  return true;
}
bool LoadFromBuffer(Core::System& s, std::span<u8> buffer, bool from_hle)
{
  CHECK(from_hle && IsOmcResimulating() && buffer.size() == sizeof(s.game));
  std::memcpy(&s.game, buffer.data(), sizeof(s.game));
  return true;
}
}

// Observe the actual driver config, then let libomc create the driver as usual.
#undef omc_drv_new
extern "C" omc_drv* omc_drv_new(const omc_drv_config*, const omc_drv_host*, const char**);
extern "C" omc_drv* mock_new(const omc_drv_config* c, const omc_drv_host* h, const char** why)
{
  driver_depth = c->max_prediction;
  return omc_drv_new(c, h, why);
}

namespace OmcKitFind
{
bool Available() { return true; }
bool AppPad(int, GCPadStatus*) { return false; }
bool Searching() { return searching; }
void Receipt(void*, const uint8_t*, size_t) {}
}

namespace Rollback
{
RingPort::RingPort(Core::System&, int depth) { CHECK(depth == 7); }
void RingPort::Save(int f) { snapshots[f] = game; }
bool RingPort::Load(int f) { game = snapshots.at(f); return true; }
void RingPort::SetResimulating(bool on) { muted = on; }
void RingPort::SetPads(int f, const Orca::Net::Pads&) { CHECK(f == int(game.frame)); ++latches; }
void RingPort::ResetPacing() { ++resets; }

RollbackManager& RollbackManager::Get() { static RollbackManager m; return m; }
void RollbackManager::EndRegionMode() { CHECK(!saving); }
void RollbackManager::ToggleFrameSave() { saving = !saving; slots.clear(); }
void RollbackManager::SaveFrame(Core::System&, s64 tag)
{
  CHECK(saving && !machine.determinism.empty() && machine.determinism.back());
  slots.emplace_front(tag, game);
  if (slots.size() > NUM_SAVE_SLOTS)
    slots.pop_back();
}
int RollbackManager::SlotsBackForTag(s64 tag)
{
  CHECK(slots.front().first == NO_TAG);
  for (int i = 0; i < int(slots.size()); ++i)
    if (slots[i].first == tag)
      return i;
  return -1;
}
bool RollbackManager::LoadFrame(Core::System&, int back)
{
  CHECK(back == 3);
  game = slots.at(back).second;
  return true;
}

SnapshotRing::SnapshotRing(std::size_t n) { CHECK(n == 9); }
void SnapshotRing::Save(Core::System&, s64 f) { snapshots[f] = game; }
bool SnapshotRing::Has(s64 f) const { return snapshots.contains(f); }
bool SnapshotRing::Load(Core::System&, s64 f)
{
  CHECK(muted);
  game = snapshots.at(f);
  return true;
}
void SnapshotRing::Reset(Core::System&) { CHECK(!muted); snapshots.clear(); }
void BeginResimulationBatch(Core::System&) { ++batches; muted = true; }
void SetResimulating(bool on) { muted = on; }
}

namespace BrawlOnline
{
Engine& GetEngine() { static Engine e; return e; }
void Engine::SetRollbackResimulating(bool on) { muted = on; }
void Engine::ResetThrottleToNow() { ++resets; }
}

// WaitFor can fetch several plans before the boundary consumes a single row.
extern "C" const omc_drv_plan* mock_plan(omc_drv*, const void* pads)
{
  if (!std::strcmp(state, "over"))
    return nullptr;  // the kit still polls in the menus
  if (owned)
    CHECK(pads && !std::memcmp(pads, expected_pads.data(), expected_pads.size()));
  if (!corrections.empty())
  {
    plan = corrections.front();
    corrections.pop_front();
  }
  CHECK(plan.n > 0);
  return &plan;
}
extern "C" void mock_status(const omc_drv*, omc_drv_status* st)
{
  *st = {};
  st->state = state;
  st->ports = owned;
  st->peer.mode = agreed;
}

// The same scripted frame plan on the group driver. Exercise MatchedV4 and
// the kit's real terminal callback without opening a network session.
struct omc_drv_v4
{
  omc_drv_host_v4 host;
  omc_roster_v4 roster;
  int frames;
};
static omc_drv_v4 group;
extern "C" omc_drv_v4* mock_group(const omc_config_v4* c, const omc_callbacks_v4*,
                                  const omc_drv_host_v4* h)
{
  CHECK(c->max_prediction == driver_depth);
  group = {*h, c->roster, 0};
  return &group;
}
extern "C" void mock_free(omc_drv_v4*) {}
extern "C" void mock_poll(omc_drv_v4*, uint64_t) {}
extern "C" void mock_after(omc_drv_v4*, uint32_t) {}
extern "C" omc_session_v4* mock_session(omc_drv_v4*) { return nullptr; }
extern "C" int mock_group_status(const omc_drv_v4* d, omc_status_v4* st)
{
  st->state = state;
  st->roster = d->roster;
  return 0;
}
extern "C" const omc_drv_plan* mock_group_plan(omc_drv_v4* d, uint64_t, const void*, size_t)
{
  const auto* next = mock_plan(nullptr, nullptr);
  if (next)
    ++d->frames;
  return next;
}

struct Game final : Profile
{
  const char* Name() const override { return "toy@0"; }
  bool Plays(const std::string&, const Guest&) const override { return true; }
  void Configure(omc_drv_config* c) override
  {
    c->pad_bytes = owned ? 64 : 1;
    if (owned)
      c->code_modes = "arena,pairs";
    ::kit = kit;
  }
  std::vector<HookSpec> Hooks() const override { return {}; }
  uint32_t BoundaryAddress() const override { return 0x80017504; }
  bool Loaded(const Guest&) const override { return true; }
  void OnHook(int, const Guest&, Cpu&) override {}
  At Boundary(const Guest&) override
  {
    return !std::strcmp(state, "playing") ? At::Frame : At::Outside;
  }
  uint32_t NextFrame(const Guest&) const override { return game.frame; }
  void SetInputs(const Guest&, uint32_t f, const uint8_t* in, bool replay) override
  {
    CHECK(f == game.frame && replay == (muted || ::State::IsOmcResimulating()));
    game.value = game.value * 31 + in[0] + in[1];
    ++game.frame;
    ++runs;
  }
  bool LocalPads(const Guest&, uint8_t* out, size_t cap) override
  {
    if (!owned)
      return false;
    CHECK(cap == expected_pads.size());
    return kit->PackLocalPads(kit->LocalPorts(), 64, out, cap, [](int port, PadState pad, uint8_t* dest) {
      std::memset(dest, pad.button, 64);
      dest[63] = uint8_t(port);
    }, 2);
  }
  void Saved(uint32_t f) override
  {
    CHECK(f == game.frame && machine.ppc.pc == BoundaryAddress() && machine.ppc.npc == machine.ppc.pc);
  }
  void Restored(uint32_t f) override { CHECK(f == game.frame); ++restores; }
  size_t Picks(uint8_t*, size_t) override { return 0; }
  size_t Setup(const uint8_t*, size_t, const uint8_t*, size_t, uint8_t*, size_t) override { return 0; }
  int Load(const uint8_t*, size_t) override { return 0; }
  int Barrier(uint8_t*, size_t, size_t*) override { return 0; }
  int Start(const uint8_t*, size_t) override { return 0; }
  uint64_t Hash() override { return game.value; }
  int Over(uint32_t, omc_result*) override { return 0; }
  void Ended(const char*) override { CHECK(machine.determinism.empty() || !machine.determinism.back()); }
  std::vector<std::string> SelfTest(const Guest&, const char* mode) override
  {
    tested_mode = mode;
    return {};
  }
};
namespace OmcKit
{
const ProfileEntry omc_kit_profiles[] = {{"mock", []() -> Profile* { return new Game; }}};
const int omc_kit_profile_count = 1;
}

// An old caller supplies exactly the original table. Poison the following word
// so that reading a step callback past the end fails even without a sanitizer.
static void Corrections(bool version2)
{
  static_assert(sizeof(void*) != 8 || sizeof(RollbackPort) == 64);
  struct
  {
    RollbackPort port;
    void (*poison)(void*, uint32_t);
  } legacy{{.save = [](void*, uint32_t f) { snapshots[f] = game; },
            .load = [](void*, uint32_t f) { game = snapshots.at(f); return true; },
            .resimulating = [](void*, bool on) { muted = on; }},
           [](void*, uint32_t) { CHECK(false); }};
  if (version2)
  {
    RollbackPort2 port{legacy.port};
    port.step = [](void*, uint32_t f) { CHECK(f == game.frame); ++latches; };
    CHECK(UseRollbackPort2(port));
  }
  else
    UseRollbackPort(legacy.port);
  CHECK(Attach({}));
  PatchHooks(machine);
  uint8_t predicted[8] = {9}, first[8] = {1}, second[8] = {2};
  for (uint32_t f = 0; f < 4; ++f)
  {
    omc_drv_run run{f, predicted, 0, 1};
    plan = {1, -1, 1, &run};
    FrameBoundary();
  }

  // The second plan supersedes only frame 3. Both arrive before a CPU boundary.
  omc_drv_run a[] = {{2, first, 1, 0}, {3, predicted, 1, 1}};
  omc_drv_run b[] = {{3, second, 1, 0}};
  if (version2)
  {
    // Reverse arrival order with a split replay. Keep the queued suffix.
    b[0].save = 1;
    corrections = {{1, 3, 1, b}, {1, 2, 1, a}};
  }
  else
    corrections = {{1, 2, 2, a}, {1, 3, 1, b}};
  CHECK(kit->WaitFor([] { return corrections.empty(); }));
  CHECK(restores == 0 && runs == 4);
  plan = {};
  FrameBoundary();
  CHECK(game.frame == 3 && restores == 1);
  FrameBoundary();
  CHECK(game.frame == 4 && game.value == 276801 && runs == 6 && restores == 1);
  CHECK(latches == (version2 ? runs : 0));
  CHECK(snapshots.at(3).value == 9 * 31 * 31 + 9 * 31 + 1);
  Detach();
}

static void Lifecycle()
{
  state = "idle";
  {
    const auto skipped = Rollback::InstallOmc(false);
    CHECK(!skipped.installed && !Attached());
    const auto boot = Rollback::InstallOmc(true);
    CHECK(boot.installed && Attached());
    { PatchOnExit hooks{machine}; }
    CHECK(HasDriver());
  }
  CHECK(!Attached());
  StateRing ring{.begin = [](int depth) { begin_depth = depth; },
                 .save = [](int64_t) { ++saves; },
                 .load = [](uint32_t) { return true; }};
  CHECK(Install({}, ring));
  PatchHooks(machine);
  CHECK(HasDriver() && driver_depth == 7);
  ring.max_states = 4;
  CHECK(Install({}, ring));
  PatchHooks(machine);
  CHECK(HasDriver() && driver_depth == 2);
  ring.max_states = 9;
  for (auto phase : {"meeting", "choosing", "loading", "playing"})
  {
    state = phase;
    CHECK(!Install({}, ring) && !UseRollbackPort2({}));
  }
  uint8_t inputs[8]{};
  omc_drv_run row{0, inputs, 0, 1};
  plan = {1, -1, 1, &row};
  FrameBoundary();
  CHECK(begin_depth == 2 && saves == 1 && runs == 1 && !Install({}, ring));
  Detach();

  game = {};
  begin_depth = -1;
  CHECK(Attach({}));
  PatchHooks(machine);
  CHECK(HasDriver() && driver_depth == 0);
  FrameBoundary();
  CHECK(begin_depth == -1 && saves == 1 && runs == 2);
  CHECK(machine.determinism == std::vector<bool>({true, false}));  // delay-only boot left it alone
  Detach();
}

static void GpuSessions()
{
  state = "idle";
  std::vector<bool> expected;
  {
    const auto boot = Rollback::InstallOmc(true);
    CHECK(boot.installed);
    PatchHooks(machine);
    uint8_t inputs[OMC_MAX_PORTS]{};
    omc_drv_run row{0, inputs, 0, 1};
    plan = {1, -1, 1, &row};
    auto play = [&] {
      CHECK(!saving && machine.determinism == expected);
      state = "playing";
      game = {};
      FrameBoundary();
      expected.push_back(true);
      CHECK(game.frame == 1 && saving && machine.determinism == expected);
    };
    omc_config_v4 c{};
    c.struct_size = sizeof c;
    c.roster.struct_size = sizeof c.roster;
    c.roster.n_peers = c.roster.n_ports = 4;
    for (uint8_t i = 0; i < 4; ++i)
    {
      c.roster.ports[i] = {i, i, 0, uint8_t(i / 2)};
      c.roster.port_mask[i] = 1u << i;
    }
    c.input_bytes = 1;
    c.frame_us = 16683;
    c.max_prediction = driver_depth;
    c.profile = "toy@0";
    c.mode = "2v2";
    omc_callbacks_v4 io{};
    io.struct_size = sizeof io;
    constexpr uint32_t outcomes[] = {OMC_RESULT, OMC_VOID_ALL_V4, OMC_LEFT};
    for (uint32_t outcome : outcomes)
    {
      CHECK(MatchedV4(c, io));
      play();
      CHECK(group.frames == 1);
      state = "over";
      const omc_event_v4 event{.struct_size = sizeof event, .type = outcome};
      group.host.event(group.host.ctx, &event);
      CHECK(machine.determinism == expected);  // the poller must not touch the FIFO
      if (outcome == OMC_LEFT)
        QueueAdmission();  // release the old group even before the CPU observes LEAVE
      FrameBoundary();
      FrameBoundary();
      expected.push_back(false);
      CHECK(!saving && machine.determinism == expected);
      QueueAdmission();
    }
    play();  // singles after the last group, then Stop with no more CPU frames
  }
  expected.push_back(false);
  CHECK(!saving && machine.determinism == expected);
  Detach();
  CHECK(machine.determinism == expected);
}

static void HeldArrows()
{
  CHECK(Attach({}));
  PatchHooks(machine);
  OmcKitQt::detail::Keyboard keys;
  // Stand in for Dolphin's GCPad1 Main Stick/Up and Right bindings.
  auto sample = [&](int x, int y) {
    GCPadStatus pad{};
    pad.stickX = keys.Key(0xcd) ? 255 : 128;  // DIK_RIGHT
    pad.stickY = keys.Key(0xc8) ? 255 : 128;  // DIK_UP
    CHECK(!Pad(0, &pad));
    CHECK(kit->HostPad(0).stick_x == x && kit->HostPad(0).stick_y == y);
  };
  keys.SetKey(0xe048, true, false);
  sample(128, 255);
  keys.SetKey(0xe04d, true, false);
  for (int frame = 0; frame < 18; ++frame)
  {
    if (frame == 8)
    {
      keys.SetKey(0xe048, false, true);  // Qt auto-repeat pair
      sample(255, 255);
      keys.SetKey(0xe048, true, true);
    }
    sample(255, 255);
    CHECK(!keys.Key(0x48) && !keys.Key(0x4d));
  }
  keys.SetKey(0xe048, false, false);
  sample(255, 128);
  keys.Release();
  keys.SetKey(0x48, true, false);  // keypad 8
  sample(128, 128);
  keys.SetKey(0x14d, true, false);
  sample(255, 128);
  Detach();
}

static void LocalPads()
{
  owned = 2;
  CHECK(Attach({}));
  PatchHooks(machine);
  SelfTest();
  CHECK(tested_mode == "arena");
  agreed = "pairs";
  SelfTest("");
  CHECK(tested_mode == "pairs");
  SelfTest("explicit");
  CHECK(tested_mode == "explicit");
  for (int i = 0; i < 4; ++i)
  {
    GCPadStatus pad{};
    pad.button = 10 + i;
    Pad(i, &pad);
  }
  uint8_t inputs[8 * 64]{};
  auto feed = [&](uint8_t mask) {
    owned = mask;
    omc_drv_run row{game.frame, inputs, 0, 0};
    plan = {1, -1, 1, &row};
    FrameBoundary();
  };
  // Old 64-byte singles layout, including the controller the player chose.
  expected_pads.assign(64, 12);
  expected_pads[63] = 1;
  feed(0b0010);
  // Physical pads 0 and 1 drive the first and second owned ports, even across a gap.
  expected_pads.assign(64, 10);
  expected_pads.insert(expected_pads.end(), 64, 11);
  expected_pads[63] = 0;
  expected_pads[127] = 2;
  feed(0b0101);
  expected_pads[63] = 1;
  expected_pads[127] = 3;
  feed(0b1010);
  CHECK(runs == 3);
  Detach();
}

static void Seats()
{
  using namespace SerialInterface;
  using namespace std::chrono_literals;
  const auto now = std::chrono::steady_clock::now();
  searching = GCAdapter::plugged = true;
  SeatPorts(now);
  CHECK(!Config::current);
  for (auto device : {SIDEVICE_GBA, SIDEVICE_GC_KEYBOARD, SIDEVICE_GC_CONTROLLER})
  {
    Config::current = device;
    SeatPorts(now);
    CHECK(Config::current == device);
  }
  Config::current.reset();
  GCAdapter::plugged = false;
  SeatPorts(now);
  CHECK(Config::current == SIDEVICE_GC_CONTROLLER);
  searching = false;
  SeatPorts(now + 3s);
  CHECK(!Config::current);
  Config::current = SIDEVICE_NONE;
  searching = true;
  SeatPorts(now + 4s);
  searching = false;
  SeatPorts(now + 6s);
  CHECK(Config::current == SIDEVICE_GC_CONTROLLER);
  SeatPorts(now + 7s);
  CHECK(Config::current == SIDEVICE_NONE);
  LeasePorts(0x0d, now + 8s);
  CHECK(Config::current == SIDEVICE_NONE);
  for (int i : {0, 2, 3})
    CHECK(Config::devices[i] == SIDEVICE_GC_CONTROLLER);
  LeasePorts(0x0a, now + 9s);  // 0 and 2 are local in the next roster
  CHECK(!Config::devices[0] && !Config::devices[2]);
  CHECK(Config::current == SIDEVICE_GC_CONTROLLER);
  LeasePorts(0, now + 12s);
  CHECK(!Config::devices[3] && Config::current == SIDEVICE_NONE);
}

int main(int argc, char** argv)
{
  CHECK(argc == 2);
  const std::string fork = argv[1];
  if (fork == "corrections" || fork == "port2")
    return Corrections(fork == "port2"), 0;
  if (fork == "pads")
    return LocalPads(), 0;
  if (fork == "arrows")
    return HeldArrows(), 0;
  if (fork == "lifecycle")
    return Lifecycle(), 0;
  if (fork == "gpu")
    return GpuSessions(), 0;
  if (fork == "seat0" || fork == "seat1")
  {
    CHECK(Attach({}));
    PatchHooks(machine);
    game.frame = 120;
    uint8_t inputs[8]{};
    omc_drv_run rows[] = {{120, inputs, 0, 0}, {121, inputs, 0, 0}};
    plan = {1, -1, 2, rows};
    FrameBoundary();
    FrameBoundary();
    GCPadStatus local{};
    Pad(0, &local);
    CHECK(kit->HostPad(0).stick_x == (fork == "seat0" ? 213 : 43));
    Detach();
    return 0;
  }
  Seats();
  CHECK(!Install({}, {}));
  CHECK(!Install({}, {.save = [](int64_t) {}, .load_back = [](int) { return true; }}));
  const auto boot = Rollback::InstallOmc(fork == "bo");
  if (fork == "orca")
    Rollback::Omc::Install();
  else if (fork == "bo")
    CHECK(boot.installed);
  else if (fork == "bb")
    OmcKitPort::Install();
  else
    CHECK(fork == "stock" && ::State::InstallOmc({}));
  CHECK(Attached());
  PatchHooks(machine);
  CHECK(HasDriver() && kit);
  GCPadStatus local{}, remote{};
  local.button = 3;
  remote.button = 4;
  PadState other{.button = 9, .connected = true};
  kit->OverridePad(1, &other);
  CHECK(!Pad(0, &local) && Pad(1, &remote));
  CHECK(kit->HostPad(0).button == 3 && kit->HostPad(1).button == 4);
  CHECK(remote.button == 9 && remote.isConnected);
  SeatPorts();
  CHECK(Config::current == SerialInterface::SIDEVICE_GC_CONTROLLER);

  uint8_t inputs[5][8] = {{1}, {2, 3}, {3, 4}, {4, 5}, {5, 6}};
  uint8_t wrong[8] = {99};
  uint32_t clean = 0;
  for (uint32_t f = 0; f < 5; ++f)
  {
    clean = clean * 31 + inputs[f][0] + inputs[f][1];
    if (f < 4)
    {
      omc_drv_run row{f, f ? wrong : inputs[f], 0, 1};
      plan = {1, -1, 1, &row};
      OnStartSlot(0);
    }
  }
  omc_drv_run corrected[] = {{1, inputs[1], 1, 1}, {2, inputs[2], 1, 1},
                             {3, inputs[3], 1, 1}, {4, inputs[4], 0, 0}};
  plan = {1, 1, 4, corrected};
  FrameBoundary();
  plan = {};
  for (int i = 0; i < 3; ++i)
    OnStartSlot(0);
  CHECK(game.frame == 5 && game.value == clean && !muted && restores == 1 && runs == 8);
  CHECK(latches == (fork == "orca" ? 8 : 0));
  CHECK(batches == (fork == "bb" ? 1 : 0));
  CHECK(resets == (fork == "bo" || fork == "orca" ? 1 : 0));
  if (fork == "stock")
  {
    CHECK(driver_depth == 6 && ::State::checks == 1 && !::State::IsOmcResimulating());
    // Replacing frame 1 with a failed save must invalidate the old bytes.
    ::State::fail_save = true;
    plan = {1, 1, 1, corrected};
    OnStartSlot(0);
    CHECK(restores == 2 && ::State::IsOmcResimulating());
    OnStartSlot(0);
    CHECK(restores == 2 && ::State::checks == 2 && !::State::IsOmcResimulating());
  }
  Detach();
  CHECK(!Attached() && !saving && !muted);
  CHECK(machine.determinism == std::vector<bool>({true, false}));
}
