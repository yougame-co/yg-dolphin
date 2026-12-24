// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BrawlOnline/ProtoHooks.h"

#include <atomic>
#include <bit>
#include <memory>
#include <set>
#include <thread>
#include <utility>

#include "Common/FPURoundMode.h"
#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/CPU.h"
#include "Core/HW/Memmap.h"
#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/LoadWait.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Orca/BoProto/SetupHash.h"
#include "Core/Orca/BrawlOnline/ProtoBackend.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/System.h"
#include "InputCommon/GCAdapter.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/VideoState.h"

namespace Orca::BoProto::Hooks
{
namespace
{
static_assert(START_GAME_FRAME == OMC_BPP0_START_FRAME);
static_assert(LOOP_TOP == Omc::LoadWait::LOOP_TOP);

std::span<const u8> Read(void* context, u32 at, u32 size)
{
  const auto& memory = *static_cast<Memory::MemoryManager*>(context);
  if (at - 0x80000000u >= memory.GetRamSizeReal() &&
      at - 0x90000000u >= memory.GetExRamSizeReal())
    return {};
  const auto bytes = memory.GetSpanForAddress(at);
  return bytes.size() >= size ? bytes.first(size) : std::span<const u8>{};
}

int Winner(const Omc::Guest& guest, u32 ports, const Checksum& state)
{
  if (std::popcount(ports) != 2)
    return -1;
  const int a = std::countr_zero(ports);
  const int b = 31 - std::countl_zero(ports);
  const auto global = guest.Ptr(0x805a00e0);
  const auto mode = global ? guest.Ptr(*global + 8) : std::nullopt;
  const auto results = global ? guest.Ptr(*global + 0x18) : std::nullopt;
  if (mode && results && (guest.U8(*mode + 9) >> 5) != 1)
  {
    const auto place = [&](int port) {
      const u32 player = *results + 0x24 + port * 0x2ac;
      return guest.U8(player) == guest.U8(*mode + 0x98 + port * 0x5c) ?
                 guest.U8(player + 0x0e) : 255;
    };
    const int pa = place(a), pb = place(b);
    if (pa < 4 && pb < 4 && pa != pb)
      return pa < pb ? a : b;
  }
  const auto& fa = state.fighters[a];
  const auto& fb = state.fighters[b];
  const auto sa = static_cast<s32>(fa[2]), sb = static_cast<s32>(fb[2]);
  if (sa != sb)
    return sa > sb ? a : b;
  const auto da = std::bit_cast<float>(fa[1]), db = std::bit_cast<float>(fb[1]);
  return sa > 0 && da != db ? (da < db ? a : b) : -1;
}

struct PadDevice
{
  Omc::PadSource source = Omc::PadSource::None;
  int channel = 0;
};

Suggest::Source SourceFor(PadDevice device)
{
  return device.source == Omc::PadSource::Adapter ? Suggest::Source::Adapter :
                                                    Suggest::Source::Mapped;
}

class Machine final : public IMachine
{
  // Outlives scheduler, which joins its sampler before this is destroyed.
  std::atomic<PadDevice> m_device{PadDevice{}};

public:
  Machine(Core::System& system, Transport& transport, const GameStart& game,
          int local, PadRules rules, u32 session)
      : scheduler(*this, transport, game, local, rules), m_system(system), m_guest(system),
        m_ring(system, PREDICTION_WINDOW), m_local(local), m_ports(rules.ports), m_session(session)
  {
    m_system.GetFifo().SetRollbackSessionDeterminism(true);
    auto& timing = system.GetCoreTiming();
    timing.SetPresentPacing(true);
    timing.SetFrameEndPresent(true);
    timing.ResetThrottleToNow();
    scheduler.StartSuggestions([this]() -> std::optional<Suggest::Sample> {
      const auto device = m_device.load();
      if (const auto pad = Omc::SampleBoPad(device.source, device.channel))
        return Suggest::Sample{device.channel, SourceFor(device), *pad};
      return {};
    });
  }

  ~Machine() override
  {
    Resimulate(false);
    auto& timing = m_system.GetCoreTiming();
    timing.SetSpeedAdjustment(1);
    timing.SetPresentPacing(false);
    m_system.GetFifo().SetRollbackSessionDeterminism(false);
    m_ring.ResetPacing();
  }

  bool Save(int frame) override
  {
    auto& ppc = m_system.GetPPCState();
    ppc.pc = ppc.npc = LOOP_TOP;
    m_waits[frame % m_waits.size()] = Omc::LoadWait::WaitedTicks();
    return m_ring.Save(frame);
  }
  bool Load(int frame) override
  {
    m_waited_before_load = Omc::LoadWait::WaitedTicks();
    if (!m_ring.Load(frame))
      return false;
    Omc::LoadWait::SetWaitedTicks(m_waits[frame % m_waits.size()]);
    return true;
  }
  Observation Observe() override
  {
    Observation obs;
    obs.checksum = FrameChecksum(Read, &m_system.GetMemory());
    const auto scene = Omc::CurrentScene(m_guest, "scMelee");
    const auto rule = scene ? m_guest.Ptr(*scene + 0x54) : std::nullopt;
    obs.game_set = rule && m_guest.U8(*rule + 0x74);
    obs.quit = Omc::QuitRequested(m_guest);
    obs.tie = obs.game_set && Omc::SuddenDeathFollows(m_guest);
    obs.scene_set = scene && (m_guest.U8(*scene + 0xd8) & 0x80);
    if (obs.game_set && !obs.tie)
      obs.winner = Winner(m_guest, m_ports, obs.checksum);
    return obs;
  }
  Pad Sample() override
  {
    std::array<u8, 12> layout{};
    m_guest.Read(0x805b7480 + 12 * m_local, layout.data(), 12);
    PadDevice device;
    auto pad = Omc::ReadLocalPad(&device.source, &device.channel);
    if (pad.button & PAD_ERR_STATUS)
      pad.isConnected = false;
    m_start_held = (pad.button & PAD_BUTTON_START) ? m_start_held + 1 : 0;
    Suggest::PadContext context;
    context.channel = device.source == Omc::PadSource::None ? -1 : device.channel;
    context.source = SourceFor(device);
    if (context.source == Suggest::Source::Adapter)
    {
      if (const auto rest = GCAdapter::Origin(device.channel))
        context.origin = {rest->stickX, rest->stickY, rest->substickX, rest->substickY,
                          rest->triggerLeft, rest->triggerRight};
      else
        context.channel = -1;
    }
    constexpr u8 SHIELD = 3;
    context.light = (layout[0] != SHIELD ? PAD_TRIGGER_L : 0) |
                    (layout[1] != SHIELD ? PAD_TRIGGER_R : 0);
    context.holds_start = m_start_held < Omc::START_HOLD && Omc::StartNeedsHold(m_guest);
    if (context.holds_start)
      pad.button &= ~PAD_BUTTON_START;
    scheduler.SetPadContext(context);
    m_device.store(device);
    return Omc::GamePad(pad, layout);
  }
  void Resimulate(bool active) override
  {
    m_ring.SetResimulating(active);
    VideoCommon_SetSkipRender(active);
    if (!active && m_waited_before_load)
    {
      Omc::LoadWait::SkipOnSchedule(m_system, Omc::LoadWait::WaitedTicks() - *m_waited_before_load);
      m_waited_before_load.reset();
    }
  }
  bool Late() override
  {
    return m_system.GetCoreTiming().TakeMaxBehindSchedule() > std::chrono::milliseconds(2);
  }
  void Adjust(Pace pace) override
  {
    auto& timing = m_system.GetCoreTiming();
    timing.SetSpeedAdjustment(pace.speed);
    if (pace.advance)
      timing.AdvanceThrottle(std::chrono::duration_cast<DT>(DT_us(TimeSync::FRAME_US)));
  }
  void Apply(int frame, const AppliedPads& pads) override
  {
    m_ring.SetPads(frame, Orca::Net::Pads{});
    if (m_session && std::popcount(m_ports) >= 3)
      m_guest.Write(m_session + 0x20c, pads.gone.data(), 4);
    slots = pads.slots;
  }

  Scheduler scheduler;
  Pads slots{};

private:
  Core::System& m_system;
  Omc::Guest m_guest;
  Rollback::RingPort m_ring;
  std::array<s64, PREDICTION_WINDOW + 2> m_waits{};
  std::optional<s64> m_waited_before_load;
  int m_local;
  u32 m_ports;
  u32 m_session;
  u32 m_start_held = 0;
};

Driver s_driver = nullptr;
std::unique_ptr<Machine> s_machine;
std::optional<Pads> s_countdown;

constexpr std::array<u32, 3> RNG{0x805a00bc, 0x805a0424, 0x8059ff58};
constexpr u32 SERIAL = 0x8059c668;
constexpr u32 FRAME = 0x901812a0;

void Seed(const Omc::Guest& g, const std::array<u32, 3>& words)
{
  for (size_t i = 0; i < RNG.size(); ++i)
    g.Set32(RNG[i], words[i]);
}

// A still-live task (e.g. a stage manager surviving a rematch) must not alias
// an object that will receive its number after the serial counter is rewound.
void SetSerial(const Omc::Guest& g, u32 counter)
{
  g.Set32(SERIAL, counter);
  const auto scheduler = g.Ptr(0x805a0068);
  if (!scheduler)
    return;
  constexpr u32 kept_base = 0x7fff0000;
  std::set<u32> seen, kept;
  std::vector<u32> move;
  for (u32 i = 0; i <= 17; ++i)
  {
    auto task = g.Ptr(*scheduler + (i == 17 ? 0x130 : 0x14 + i * 4));
    for (int n = 0; n < 4096 && task && seen.insert(*task).second; ++n)
    {
      const u32 id = g.U32(*task + 0x28);
      if (id >= kept_base && id < 0x80000000)
        kept.insert(id);
      else if (id >= counter && id < kept_base)
        move.push_back(*task);
      task = g.Ptr(*task + 8);
    }
  }
  u32 next = kept_base;
  for (u32 task : move)
  {
    while (kept.contains(next))
      ++next;
    g.Set32(task + 0x28, next++);
  }
}

SyncBlock ReadSync(const Omc::Guest& g)
{
  SyncBlock result;
  g.Read(FRAME, result.game_frame.data(), static_cast<u32>(result.game_frame.size()));
  if (const auto app = g.Ptr(0x8059ffac))
    result.app = g.U32(*app + 0x100);
  for (size_t i = 0; i < RNG.size(); ++i)
    result.rng[i] = g.U32(RNG[i]);
  result.serial = g.U32(SERIAL);
  if (const auto stage = g.Ptr(0x80b8a428))
  {
    auto& positions = result.start_pos.emplace();
    for (u32 i = 0; i < 4; ++i)
      positions[i] = g.U32(*stage + 0x1b4 + i * 4);
  }
  return result;
}

bool ApplySync(const Omc::Guest& g, Control& control)
{
  const auto block = control.Sync().MergeInto(ReadSync(g));
  if (!control.Tasks().empty() && !Omc::ApplyTaskOrder(g, control.Tasks()))
    return false;
  if (!g.Write(FRAME, block.game_frame.data(), static_cast<u32>(block.game_frame.size())))
    return false;
  if (const auto app = g.Ptr(0x8059ffac))
    g.Set32(*app + 0x100, block.app);
  Seed(g, block.rng);
  SetSerial(g, block.serial);
  if (const auto stage = g.Ptr(0x80b8a428); stage && block.start_pos)
    for (u32 i = 0; i < 4; ++i)
      g.Set32(*stage + 0x1b4 + i * 4, (*block.start_pos)[i]);
  control.SyncApplied();
  return true;
}

// The online training room is also scMelee. Its stage load can coincide
// with the ticket arriving and must never supply the match's init block.
bool WaitingRoom(const Omc::Guest& g)
{
  const auto global = g.Ptr(0x805a00e0);
  const auto mode = global ? g.Ptr(*global + 8) : std::nullopt;
  if (!mode || g.U16(*mode + 0x1a) != 0x37)
    return false;
  int players = 0;
  for (u32 slot = 0; slot < 4; ++slot)
    players += g.U8(*mode + 0x99 + 0x5c * slot) <= 1;
  return players < 2;
}

struct Barrier
{
  Transport& transport;
  int local;
  u8 ports = 0;
  u32 session = 0;
  bool initialized = false;
  bool ready = false;
  bool countdown = false;

  u16 ButtonsHeld(const Omc::Guest& g) const
  {
    std::array<u8, 12> layout{};
    g.Read(0x805b7480 + 12 * local, layout.data(), 12);
    const auto pad = Omc::GamePad(Omc::ReadLocalPad(), layout);
    return pad[0x38] ? 0 : static_cast<u16>(((pad[2] << 8) | pad[3]) & 0x0f7f);
  }

  bool Init(const Omc::Guest& g, u32 mode)
  {
    auto& control = transport.Session();
    const auto& words = control.CurrentGame().rng_words;
    Omc::PinNetworkSubstage(g, words[0], false);
    InitBlock mine{};
    if (!g.Read(mode + 8, mine.data(), static_cast<u32>(mine.size())))
      return false;
    const auto init = control.Init(mine);
    if (!init || !g.Write(mode + 8, init->data(), static_cast<u32>(init->size())))
      return false;
    Omc::PinNetworkSubstage(g, words[0], false);
    Seed(g, words);
    SetSerial(g, 0x10000);
    initialized = true;
    return true;
  }

  Step Pump(Core::System& system, const Omc::Guest& g)
  {
    if (!transport.Poll(TimeSync::Clock::now()))
      return Step::Error;
    auto& control = transport.Session();
    for (const auto& event : transport.TakeEvents())
    {
      using Kind = ControlEvent::Kind;
      if (event.kind == Kind::SyncReady && !ApplySync(g, control))
        return Step::Error;
      if (event.kind == Kind::BarrierPassed)
      {
        countdown = true;
        transport.BeginGame();
      }
      if (event.kind == Kind::GameStart)
      {
        if (!Scheduler::AtStart(Omc::GameFrame(g)) || !transport.Synced() ||
            Rollback::RingPort::Active())
          return Step::Error;
        s_countdown.reset();
        s_machine = std::make_unique<Machine>(system, transport, control.CurrentGame(), local,
                                              RulesForGame(control, ports), session);
        return Step::Run;
      }
    }
    if (WaitingRoom(g) || (!Omc::InMatchScene(g) && !Omc::MatchScenePending(g)))
      return ready ? Step::Error : Step::Run;
    const auto global = g.Ptr(0x805a00e0);
    const auto mode = global ? g.Ptr(*global + 8) : std::nullopt;
    if (!mode)
      return Step::Error;
    if (!initialized && !Init(g, *mode))
      return Step::Wait;
    if (!ready)
    {
      if (!Omc::InMatchScene(g) || !Omc::AtBarrier(g))
        return Step::Run;
      for (int slot = 0; slot < 4; ++slot)
        if (g.U8(*mode + 0x99 + 0x5c * slot) == 0)
          ports |= static_cast<u8>(1 << slot);
      const SetupRead read = [&](u32 at, u32 size) { return Read(&system.GetMemory(), at, size); };
      session = FindSession(read);
      const auto key = BuildSetupKey(read, session);
      if (!(ports & (1 << local)) || std::popcount(ports) < 2 ||
          (std::popcount(ports) > 2 && !session) ||
          !control.SetupReady(key, ButtonsHeld(g), ports, ReadSync(g), Omc::ReadTaskOrder(g)))
        return Step::Error;
      ready = true;
    }
    if (!countdown)
      return Step::Wait;
    const auto fc = Omc::GameFrame(g);
    if (Scheduler::AtStart(fc))
    {
      control.AtStart(transport.Synced());
      return Step::Wait;
    }
    if (fc >= START_GAME_FRAME)
      return Step::Error;
    const auto buttons = control.Countdown(fc, ButtonsHeld(g));
    if (!buttons)
      return Step::Wait;
    s_countdown = NormalizePads({}, PadRules{ports, *buttons}, 0).slots;
    return Step::Run;
  }
};
std::optional<Barrier> s_barrier;
std::optional<Outcome> s_result;

void Write(const Omc::Guest& guest)
{
  if (s_machine || s_countdown)
  {
    Omc::WritePads(guest, s_machine ? s_machine->slots : *s_countdown);
    Omc::StopPadQueue(guest);
  }
}
}  // namespace

bool Selected()
{
  static const bool selected = Orca::GetEnv("ORCA_BO_BACKEND") == "bo";
  return selected;
}

bool Running()
{
  return s_machine != nullptr;
}

bool InMatch()
{
  return Running() || (s_barrier && s_barrier->ready);
}

void SetDriver(Driver driver)
{
  s_driver = driver;
}

bool Arm(Transport& transport, int local_slot)
{
  if (!Selected() || Running() || s_barrier || local_slot < 0 || local_slot >= 4)
    return false;
  s_result.reset();
  s_barrier.emplace(Barrier{transport, local_slot});
  return true;
}

std::optional<Outcome> TakeResult()
{
  return std::exchange(s_result, {});
}

void StageCreate(const Core::CPUThreadGuard& guard)
{
  if (!s_barrier)
    return;
  const Omc::Guest g(guard.GetSystem());
  if (WaitingRoom(g))
    return;
  const auto& words = s_barrier->transport.Session().CurrentGame().rng_words;
  if (s_barrier->initialized)
    Seed(g, words);
  else if (const auto global = g.Ptr(0x805a00e0))
    if (const auto mode = g.Ptr(*global + 8))
      s_barrier->Init(g, *mode);
  Omc::PinNetworkSubstage(g, words[0], false);
}

void StageFile(const Core::CPUThreadGuard& guard)
{
  const Omc::Guest g(guard.GetSystem());
  if (s_barrier && !WaitingRoom(g))
    Omc::PinNetworkSubstage(g,
                             s_barrier->transport.Session().CurrentGame().rng_words[0], true);
}

void Stop()
{
  s_barrier.reset();
  s_machine.reset();
  s_countdown.reset();
}

void LoopTop(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  auto& ppc = system.GetPPCState();
  const u32 word = PowerPC::MMU::HostRead<u32>(guard, LOOP_TOP);
  if (word != 0x3b200001)  // launcher still occupying the address
  {
    ppc.npc = LOOP_TOP + 4;
    Interpreter::RunInterpreterOp(system.GetInterpreter(), UGeckoInstruction{word});
    return;
  }
  const Omc::Guest guest(system);
  if (!s_machine && !s_barrier && s_driver)
    s_driver(guard);
  if (s_barrier)
  {
    const Step step = s_barrier->Pump(system, guest);
    if (s_machine)
      s_barrier.reset();
    else if (step == Step::Wait)
    {
      ppc.npc = LOOP_TOP;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      return;
    }
    else if (step == Step::Error)
    {
      if (Omc::InMatchScene(guest))
        Omc::RequestQuit(guest);
      Stop();
      Backend::Leave("match setup failed");
    }
  }
  if (s_machine)
  {
    if (Omc::LoadWait::Wait(system, guest))
      return;
    Common::FPU::LoadDefaultSIMDState();
    system.GetFifo().RunGpuAtFrameBoundary();
    if (!Rollback::IsResimulating())
      system.GetCoreTiming().PaceLoopTop();
    for (;;)
    {
      const Step step = s_machine->scheduler.Update(TimeSync::Clock::now());
      if (step == Step::Error)
        ERROR_LOG_FMT(ROLLBACK, "BO rollback failed at {}", s_machine->scheduler.Current());
      if (step == Step::Ended || step == Step::Error)
      {
        s_result = s_machine->scheduler.Result();
        if (s_result)
          NOTICE_LOG_FMT(ROLLBACK,
                         "BO protocol end current={} guest={} set={} desync={} left={} quit={}",
                         s_result->end.end_frame, s_result->guest_frame, s_result->set_frame,
                         s_result->end.desync, s_result->end.peer_left, s_result->quit);
        if (!s_result || s_result->end.desync || s_result->end.peer_left)
          Omc::RequestQuit(guest);
        Stop();
        if (step == Step::Error)
          Backend::Leave("rollback failed");
      }
      if (step != Step::Wait)
        break;
      if (Core::GetState(system) == Core::State::Stopping ||
          system.GetCPU().GetState() != CPU::State::Running)
      {
        ppc.npc = LOOP_TOP;
        PowerPC::RoundingModeUpdated(ppc);
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    PowerPC::RoundingModeUpdated(ppc);
  }
  Write(guest);
  ppc.gpr[25] = 1;
  ppc.npc = LOOP_TOP + 4;
}

void PadThread(const Core::CPUThreadGuard& guard)
{
  Write(Omc::Guest(guard.GetSystem()));
}

void PacingElapsed(const Core::CPUThreadGuard& guard)
{
  if (s_machine || s_countdown)
    guard.GetSystem().GetPPCState().gpr[20] = 1;
}

void PacingSteps(const Core::CPUThreadGuard& guard)
{
  if (!s_machine && !s_countdown)
    return;
  auto& system = guard.GetSystem();
  auto& ppc = system.GetPPCState();
  ppc.gpr[20] = 1;
  const Omc::Guest guest(system);
  guest.Set32(ppc.gpr[23] + 0xfc, guest.U16(ppc.gpr[23] + 0xf8));
}
}  // namespace Orca::BoProto::Hooks
