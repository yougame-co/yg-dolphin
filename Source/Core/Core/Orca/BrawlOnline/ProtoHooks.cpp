// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BrawlOnline/ProtoHooks.h"

#include <atomic>
#include <bit>
#include <chrono>
#include <memory>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/Config/Config.h"
#include "Common/FPURoundMode.h"
#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/CPU.h"
#include "Core/HW/Memmap.h"
#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/LoadWait.h"
#include "Core/Rollback/Diag.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Orca/Audio/Nw4rHooks.h"
#include "Core/Orca/BoProto/InputDelay.h"
#include "Core/Orca/BoProto/SetupHash.h"
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/Engine.h"
#include "BrawlOnline/Rollback/GameplayRollback.h"
#include "BrawlOnline/Online/GameBridge.h"
#include "BrawlOnline/Online/GameBuild.h"
#include "Core/Orca/BrawlOnline/ProtoBackend.h"
#include "Core/Orca/BrawlOnline/ProtoPads.h"
#include "Core/Orca/BrawlOnline/ProtoResult.h"
#include "Core/Orca/Games/Brawl/BrawlGame.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Harness.h"
#include "Core/Rollback/RegionRing.h"
#include "Core/Rollback/RerunHide.h"
#include "Core/Rollback/SessionPort.h"
#include "Core/Rollback/WriteMarks.h"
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

int DuelWinner(const Omc::Guest& guest, u32 ports, const Checksum& state, const LedgeGrabs& ledge = {})
{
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
  return StockWinner(ports, state, ledge);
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

// The throttle's paced sleep before a first run ends early for a rollback (her PacedSleepLead).
DT PacedSleepLead();

class Machine final : public IMachine
{
  // Outlives scheduler, which joins its sampler before this is destroyed.
  Omc::PadBinding m_binding;
  std::atomic<PadDevice> m_device{PadDevice{}};
  // A test seat's scripted pad (YG_INPUT) never reaches a controller the sampler can read: the
  // CPU thread's read of it is the suggestion, as stock's harness pads are emulated controllers
  // its sampler reads.
  std::atomic<bool> m_scripted{false};
  std::atomic<GCPadStatus> m_scripted_pad{GCPadStatus{}};

public:
  Machine(Core::System& system, Transport& transport, const GameStart& game,
          int local, PadRules rules, u32 session, Omc::PadBinding binding)
      : m_binding(binding), scheduler(*this, transport, game, local, rules), m_system(system),
        m_guest(system), m_ring(system, PREDICTION_WINDOW), m_local(local), m_ports(rules.ports),
        m_session(session)
  {
    m_system.GetFifo().SetRollbackSessionDeterminism(true);
    auto& timing = system.GetCoreTiming();
    timing.SetPresentPacing(true);
    timing.SetFrameEndPresent(true);
    timing.SetPacedSleepLead(&PacedSleepLead);
    timing.ResetThrottleToNow();
    static_assert(PREDICTION_WINDOW < Rollback::RegionRing::SLOTS);
    m_ring.SetSpreadRerunLateness(false);
    // Orca's own session is off here, so the ring would copy all of MEM1 and MEM2 every save.
    m_ring.AllowCopyOnWrite();
    Rollback::RerunHide::SetBoSession(true);
    // ORCA_BO_SUGGEST=0: no local sampler (A/B); the peer's suggestions are still used.
    if (Orca::GetEnv("ORCA_BO_SUGGEST") != "0")
    {
      scheduler.StartSuggestions([this]() -> std::optional<Suggest::Sample> {
        if (m_scripted.load(std::memory_order_acquire))
          return Suggest::Sample{0, Suggest::Source::Mapped, m_scripted_pad.load()};
        const auto device = m_device.load();
        if (const auto pad = Omc::SampleBoPad(device.source, device.channel))
          return Suggest::Sample{device.channel, SourceFor(device), *pad};
        return {};
      });
    }
  }

  ~Machine() override
  {
    Resimulate(false);
    Rollback::RerunHide::SetBoSession(false);
    auto& timing = m_system.GetCoreTiming();
    timing.SetPacedSleepLead(nullptr);
    timing.SetSpeedAdjustment(1);
    timing.SetPresentPacing(false);
    m_system.GetFifo().SetRollbackSessionDeterminism(false);
    m_ring.ResetPacing();
  }

  bool Save(int frame) override
  {
    auto& ppc = m_system.GetPPCState();
    ppc.pc = ppc.npc = LOOP_TOP;
    // GameStart constructs Machine before LoadWait. Resolve once at the first settled boundary.
    if (std::exchange(m_try_region, false))
      TryRegionMode();
    if (!m_ring.Save(frame))
      return false;
    if (!m_ring.RegionMode())
      m_waits[frame % m_waits.size()] = Omc::LoadWait::WaitedTicks();
    return true;
  }
  bool Load(int frame) override
  {
    // Region time stays live. RingPort skips the entire burst, including waits, once.
    const auto waited = Omc::LoadWait::WaitedTicks();
    if (!m_ring.Load(frame))
      return false;
    if (m_ring.LoadedRegion())
    {
      // A recovered tag is now a Whole save at the live clock.
      if (!m_ring.RegionMode())
        m_waits[frame % m_waits.size()] = waited;
      return true;
    }
    m_waited_before_load = waited;
    Omc::LoadWait::SetWaitedTicks(m_waits[frame % m_waits.size()]);
    return true;
  }
  Observation Observe() override
  {
    Observation obs;
    obs.checksum = FrameChecksum(Read, &m_system.GetMemory());
    const auto scene = Omc::CurrentScene(m_guest, "scMelee");
    const auto rule = scene ? m_guest.Ptr(*scene + 0x54) : std::nullopt;
    if (rule)
    {
      const auto global = m_guest.Ptr(0x805a00e0);
      const auto mode = global ? m_guest.Ptr(*global + 8) : std::nullopt;
      if (mode && static_cast<s32>(m_guest.U32(*mode + 0x20)) > 0)
        obs.remaining = std::max(1u, m_guest.U32(*rule + 0xe0));
    }
    obs.game_set = rule && m_guest.U8(*rule + 0x74);
    obs.quit = Omc::QuitRequested(m_guest);
    obs.local_quit = LocalPauseQuit(m_guest, m_session, m_ports, m_local);
    obs.tie = obs.game_set && Omc::SuddenDeathFollows(m_guest);
    obs.scene_set = scene && (m_guest.U8(*scene + 0xd8) & 0x80);
    // Larger rooms are placed from the confirmed guest image in FinishGame.
    if (obs.game_set && !obs.tie && std::popcount(m_ports) == 2)
      obs.winner = DuelWinner(m_guest, m_ports, obs.checksum);
    return obs;
  }
  u8 SessionByte(u32 offset) const
  {
    return m_session ? m_guest.U8(m_session + offset) : 0;
  }

  PortFinish ReadFinish() const
  {
    PortFinish finish;
    namespace GB = ::Online::GameBridge;
    finish.gone = GonePorts(m_guest, m_session, m_ports);
    finish.quit_ports = SessionByte(GB::SESSION_QUIT_PORTS);
    finish.left_with_stocks = SessionByte(GB::SESSION_LEFT_WITH_STOCKS);
    const auto global = m_guest.Ptr(0x805a00e0);
    const auto mode = global ? m_guest.Ptr(*global + 8) : std::nullopt;
    const auto results = global ? m_guest.Ptr(*global + 0x18) : std::nullopt;
    for (u32 port = 0; port < 4; ++port)
    {
      if (!(m_ports & (1u << port)))
        continue;
      finish.out[port] = SessionByte(GB::SESSION_PLAYERS_OFF + port * GB::SESSION_PLAYER_SIZE +
                                      GB::SESSION_PLAYER_OUT);
      if (!mode || !results || (m_guest.U8(*mode + 9) >> 5) == 1)
        continue;
      const u32 entry = *results + 0x24 + port * 0x2ac;
      const u8 place = m_guest.U8(entry + 0xe);
      if (place < 4 && m_guest.U8(entry) == m_guest.U8(*mode + 0x98 + port * 0x5c))
        finish.score_place[port] = place + 1;
    }
    return finish;
  }

  void ResolveTimeout(Observation& obs) override
  {
    const Gprb::Guest guest(m_system.GetMemory());
    if (!Gprb::StockTimeOut(guest))
      return;
    const u8 limit = SessionByte(::Online::GameBridge::SESSION_LEDGE_GRAB_LIMIT);
    if (limit)
      obs.ledge = CheckLimit(static_cast<u8>(m_ports), limit, Gprb::ReadLedgeGrabs(guest));
    if (std::popcount(m_ports) == 2)
      obs.winner = StockWinner(m_ports, obs.checksum, obs.ledge);
    else if (obs.tie)
    {
      const auto placed = PlacePorts(Backend::GetLobby(), obs.checksum, ReadFinish(), obs.ledge);
      obs.winner = placed.winner < 4 ? placed.winner : -1;
    }
    if (obs.tie && obs.winner >= 0)
    {
      // Brawl reads the number ranked first after game set. The write must
      // happen during resimulation too, before the guest can enter sudden death.
      const u8 one = 1;
      if (const auto at = Gprb::RankedFirstAddr(guest); at && m_guest.Write(*at, &one, 1))
        obs.tie = false;
    }
  }

  void FinishGame(const Outcome& outcome)
  {
    const auto final = FrameChecksum(Read, &m_system.GetMemory());
    const bool duel = std::popcount(m_ports) == 2;
    const PortFinish finish = duel ? PortFinish{} : ReadFinish();
    const int winner = duel ? DuelWinner(m_guest, m_ports, final, outcome.ledge) : -1;
    Backend::FinishGame(outcome, final, winner,
                        SessionByte(::Online::GameBridge::SESSION_QUIT_BY),
                        SessionByte(::Online::GameBridge::SESSION_QUIT_RUNBACK) != 0,
                        duel ? nullptr : &finish);
  }
  std::optional<TimePoint> DeferSample() override
  {
    const auto due = m_system.GetCoreTiming().LoopTopDue();
    if (Clock::now() >= due)
      return {};
    // A replay rewinds both the guest and the harness. Only the physical pad is read later.
    m_guest.Read(0x805b7480 + 12 * m_local, m_layout.data(), 12);
    m_hold_start = Omc::StartNeedsHold(m_guest);
    m_script = Rollback::Harness::InputOverride(0);
    if (m_script)
      m_next_script = Rollback::Harness::InputOverrideAhead(0, 1).value_or(*m_script);
    m_deferred = true;
    return due;
  }
  TimePoint SampleTime(TimePoint earliest) override
  {
    auto now = Clock::now();
    while (now < earliest)
    {
      m_system.GetCoreTiming().SleepSlice(earliest);
      now = Clock::now();
    }
    return now;
  }
  Pad Sample() override
  {
    const bool deferred = std::exchange(m_deferred, false);
    std::array<u8, 12> layout{};
    if (deferred)
      layout = m_layout;
    else
      m_guest.Read(0x805b7480 + 12 * m_local, layout.data(), 12);
    PadDevice device;
    auto pad = deferred && m_script ? *m_script :
                                      Omc::ReadLocalPad(&device.source, &device.channel, &m_binding);
    // ReadLocalPad's source is None only for the harness's scripted pad (YG_INPUT, stdin scripts).
    // Its next value is known now: the sampler sees the next frame's, so its suggestion goes out
    // before the frame that reads it, as a real pad's or stock's harness pads' do.
    const bool scripted = device.source == Omc::PadSource::None;
    if (scripted)
      m_scripted_pad.store(deferred && m_script ?
                               m_next_script :
                               Rollback::Harness::InputOverrideAhead(0, 1).value_or(pad));
    m_scripted.store(scripted, std::memory_order_release);
    if (pad.button & PAD_ERR_STATUS)
      pad.isConnected = false;
    m_start_held = (pad.button & PAD_BUTTON_START) ? m_start_held + 1 : 0;
    Suggest::PadContext context;
    // A scripted pad is channel 0, as the sampler reports it.
    context.channel = scripted ? 0 : device.channel;
    context.source = SourceFor(device);
    if (context.source == Suggest::Source::Adapter)
    {
      if (const auto rest = device.channel >= 0 ? GCAdapter::Origin(device.channel) : std::nullopt)
        context.origin = {rest->stickX, rest->stickY, rest->substickX, rest->substickY,
                          rest->triggerLeft, rest->triggerRight};
      else
        context.channel = -1;
    }
    constexpr u8 SHIELD = 3;
    context.light = (layout[0] != SHIELD ? PAD_TRIGGER_L : 0) |
                    (layout[1] != SHIELD ? PAD_TRIGGER_R : 0);
    context.holds_start = m_start_held < Omc::START_HOLD &&
                          (deferred ? m_hold_start : Omc::StartNeedsHold(m_guest));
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
    ApplyGuestPads(m_guest, m_ring, m_session, m_ports, frame, pads);
    slots = pads.slots;
  }

  void ResetThrottle() override { m_ring.ResetPacing(); }
  double CatchUpOwedMs() const { return m_ring.CatchUpLog().Owed(); }
  double AppliedSpeed() const { return m_system.GetCoreTiming().GetSpeedAdjustment(); }

  Scheduler scheduler;
  Pads slots{};

private:
  void TryRegionMode()
  {
    // BO clears the active Orca profile. Read only the build's manifest and boundary metadata.
    std::string error;
    if (Omc::LoadWait::TimedOut())
      error = "initial I/O timed out";
    else if (!::Online::GameBuild::Key().starts_with("Project+:"))
      error = "no rollback manifest for this BO build";
    else if (const auto profile = Orca::LoadProfile("PPLUS321", std::nullopt, &error))
    {
      const auto manifest = Orca::UX::BrawlGame::Identify(&*profile);
      // GameBridge owns the mailbox and LOCAL inside the plugin's otherwise saved REL data.
      Rollback::RegionRing::Ranges exclude;
      if (const auto mb = ::BrawlOnline::GetEngine().MailboxRegion())
        exclude.emplace_back(mb->phys_start | 0x80000000u, mb->phys_end - mb->phys_start);
      m_ring.TryBeginRegionMode(*profile, manifest.rollback_regions, exclude);
      return;
    }
    WARN_LOG_FMT(ROLLBACK, "Using whole snapshots for this session: {}", error);
  }

  Core::System& m_system;
  Omc::Guest m_guest;
  Rollback::RingPort m_ring;
  bool m_try_region = Orca::GetEnv("YG_REGION_MODE") == "1";
  std::array<s64, PREDICTION_WINDOW + 2> m_waits{};
  std::optional<s64> m_waited_before_load;
  int m_local;
  u32 m_ports;
  u32 m_session;
  u32 m_start_held = 0;
  std::array<u8, 12> m_layout{};
  bool m_deferred = false, m_hold_start = false;
  std::optional<GCPadStatus> m_script;
  GCPadStatus m_next_script{};
};

Driver s_driver = nullptr;
std::unique_ptr<Machine> s_machine;
std::optional<Pads> s_countdown;

DT PacedSleepLead()
{
  if (!s_machine)
    return {};
  const int frames = s_machine->scheduler.RollbackFramesPending(TimeSync::Clock::now());
  if (frames <= 0)
    return {};
  // Her estimate: the frames re-run times the measured cost per frame back, plus 1 ms.
  constexpr double MARGIN_MS = 1.0;
  return std::chrono::duration_cast<DT>(DT_ms(frames * s_machine->scheduler.BurstMsPerFrame() +
                                              MARGIN_MS));
}
// InMatch for other threads (the core's Rooms thread): set from the barrier on, cleared by Stop.
std::atomic<bool> s_in_match_shared{false};

// The match's numbers in the log, as her client writes them: a start line, one every 600 frames
// and an end line. CPU thread.
constexpr int STATS_EVERY = 600;
struct StatsWindow
{
  int frame = 0;
  SchedulerStats at{};
  std::chrono::steady_clock::time_point time{};
};
StatsWindow s_window;

void LogLinks(const SchedulerStats& stats)
{
  for (int port = 0; port < 4; ++port)
  {
    const auto& link = stats.peer_health[port];
    if (link.remote)
      NOTICE_LOG_FMT(ROLLBACK, "BO P{} state CRCs equal {}/{} input {} ACK {} sg {} gb {} sp {} "
                               "suggestions received {}{}",
                     port + 1, link.equal, link.compared, link.input, link.ack, link.suggestions,
                     link.bundles, link.small_pieces, link.received_suggestions,
                     link.departed ? " departed" : "");
  }
}

void LogStart(const Scheduler& scheduler, int local, u32 ports, int game)
{
  const auto st = scheduler.Stats();
  NOTICE_LOG_FMT(ROLLBACK,
                 "BO protocol start: game {}, local slot {}, ports {:#x}, input delay {}, window {}, "
                 "suggestions: we send {} (remote sg mask {:#x})",
                 game, local, ports, st.delay, PREDICTION_WINDOW,
                 st.suggest_local ? "yes" : "no", st.suggestion_ports);
  s_window = {0, st, std::chrono::steady_clock::now()};
}

void LogWindow(const Scheduler& scheduler)
{
  const int frame = scheduler.Current();
  if (frame <= s_window.frame || frame % STATS_EVERY != 0)
    return;
  const auto st = scheduler.Stats();
  const auto now = std::chrono::steady_clock::now();
  const double seconds = std::chrono::duration<double>(now - s_window.time).count();
  const int frames = st.frames - s_window.at.frames;
  const int rollbacks = st.rollbacks - s_window.at.rollbacks;
  const int resimulated = st.resimulated - s_window.at.resimulated;
  NOTICE_LOG_FMT(ROLLBACK,
                 "BO net: frames {}-{}: {} frames in {:.1f} s ({:.1f}/s), rollbacks {} ({:.1f}%), "
                 "resimulated {} (avg depth {:.2f}, max so far {}), waits {}, late frames {}, "
                 "catch-ups {}, {:.2f} frames ahead, speed {:.4f}{}, suggestions total sent {} received {} "
                 "helped {} hurt {}, rollback cost avg {:.1f} ms max so far {:.1f} ({:.1f} ms per "
                 "frame back)",
                 s_window.frame, frame - 1, frames, seconds, seconds > 0 ? frames / seconds : 0.0,
                 rollbacks, frames ? 100.0 * rollbacks / frames : 0.0, resimulated,
                 rollbacks ? static_cast<double>(resimulated) / rollbacks : 0.0, st.max_depth,
                 st.waited_frames - s_window.at.waited_frames,
                 st.late_frames - s_window.at.late_frames, st.advances - s_window.at.advances,
                 st.frames_ahead, st.speed,
                 st.following ? fmt::format(" (following at {:.1f}/s)", st.peer_fps) : "",
                 st.sent.sent, st.received.received, st.received.helped, st.received.hurt,
                 rollbacks ? (st.rollback_ms - s_window.at.rollback_ms) / rollbacks : 0.0,
                 st.rollback_ms_max, st.burst_ms_per_frame);
  LogLinks(st);
  s_window = {frame, st, now};
}

// Time sync every 60 frames (as in libomc): the lead in frames and ms, the
// two averaged advantages behind it, the speed asked for and the one the throttle applies, catch-up
// frames left, re-run time still owed, and the measured frame period against the asked one.
constexpr int SYNC_EVERY = 60;
struct SyncMark
{
  int frame = -1;
  std::chrono::steady_clock::time_point time{};
};
SyncMark s_sync;

std::string DescribeSends()
{
  const auto sends = Backend::GetSendStats();
  return fmt::format("sent {} packets to {}, {} send errors (last error {})", sends.sent,
                     sends.targets.empty() ? "?" : sends.targets, sends.errors, sends.last_error);
}

template <typename M>
void LogSync(const M& machine)
{
  const auto& scheduler = machine.scheduler;
  const int frame = scheduler.Current();
  if (frame <= s_sync.frame || frame % SYNC_EVERY != 0)
    return;
  const auto now = std::chrono::steady_clock::now();
  const auto st = scheduler.Stats();
  constexpr double FRAME_MS = TimeSync::FRAME_US / 1000;
  const double period =
      s_sync.frame >= 0 ?
          std::chrono::duration<double, std::milli>(now - s_sync.time).count() /
              (frame - s_sync.frame) :
          0.0;
  NOTICE_LOG_FMT(ROLLBACK,
                 "BO sync: frame {}: {:.2f} frames ahead ({:.1f} ms; local {:.2f} remote {:.2f}), "
                 "speed asked {:.4f} applied {:.4f}, catch-up left {}, owed {:.1f} ms, period "
                 "{:.3f} ms asked {:.3f}{}; total {} inputs (first after {:.0f} ms), {} acks "
                 "(first after {:.0f} ms, minimum ACK frame {}); {}",
                 frame, st.frames_ahead, st.frames_ahead * FRAME_MS, st.avg_local, st.avg_remote,
                 st.speed, machine.AppliedSpeed(), st.catch_up_left, machine.CatchUpOwedMs(), period,
                 FRAME_MS / std::max(st.speed, 0.25), st.following ? ", following" : "",
                 st.peer_inputs, st.first_input_ms, st.peer_acks, st.first_ack_ms, st.min_ack,
                 DescribeSends());
  s_sync = {frame, now};
}

void LogEnd(const Scheduler& scheduler, const std::optional<Outcome>& result)
{
  const auto st = scheduler.Stats();
  NOTICE_LOG_FMT(ROLLBACK,
                 "BO protocol stats: end frame {}, frames {}, rollbacks {} (max depth {}), "
                 "resimulated {}, waits {}, late frames {}, catch-ups {}, input delay {}, "
                 "suggestions sg local {} remote mask {:#x}: total sent {} (samples {}, held back {}, too late {}), "
                 "received {} (stale {}, helped {}, hurt {}, wrong {}, ignored {}), desyncs {}, "
                 "rollback cost avg {:.1f} ms max {:.1f}; total {} inputs, {} acks (minimum ACK frame "
                 "{}); state CRCs equal {}/{} (last frame {}); start hard syncs {} ({:.0f} ms); "
                 "{}; ended by: {}",
                 result ? result->end.end_frame : scheduler.Current(), st.frames, st.rollbacks,
                 st.max_depth, st.resimulated, st.waited_frames, st.late_frames, st.advances,
                 st.delay, st.suggest_local ? 1 : 0, st.suggestion_ports, st.sent.sent,
                 st.sent.samples, st.sent.held_back, st.sent.too_late, st.received.received,
                 st.received.stale, st.received.helped, st.received.hurt, st.received.wrong,
                 st.received.ignored, result && result->end.desync ? 1 : 0,
                 st.rollbacks ? st.rollback_ms / st.rollbacks : 0.0, st.rollback_ms_max,
                 st.peer_inputs, st.peer_acks, st.min_ack, st.health_equal, st.health_compared,
                 st.last_health_frame, st.hard_syncs, st.hard_sync_ms, DescribeSends(),
                 scheduler.EndReason().empty() ? "the game (set, quit or desync)" :
                                                 scheduler.EndReason());
  LogLinks(st);
  // YG_SNAPTIME=1: where the time of frames over 33 ms went, and save/load/re-run timings.
  if (Rollback::Diag::SnapTime())
    Rollback::Diag::LogSummary();
}

constexpr std::array<u32, 3> RNG{0x805a00bc, 0x805a0424, 0x8059ff58};
constexpr u32 SERIAL = 0x8059c668;
constexpr u32 FRAME = 0x901812a0;

void Seed(const Omc::Guest& g, const std::array<u32, 3>& words)
{
  for (size_t i = 0; i < RNG.size(); ++i)
    g.Set32(RNG[i], words[i]);
}

constexpr u32 TASK_ID = 0x28;

// Every task the game's scheduler holds, the ones not linked yet included.
std::vector<u32> LiveTasks(const Omc::Guest& g)
{
  std::vector<u32> tasks;
  const auto scheduler = g.Ptr(0x805a0068);
  if (!scheduler)
    return tasks;
  std::set<u32> seen;
  for (u32 i = 0; i <= 17; ++i)
  {
    auto task = g.Ptr(*scheduler + (i == 17 ? 0x130 : 0x14 + i * 4));
    for (int n = 0; n < 4096 && task && seen.insert(*task).second; ++n)
    {
      tasks.push_back(*task);
      task = g.Ptr(*task + 8);
    }
  }
  return tasks;
}

// The match's start: a still-live task of an earlier match (e.g. a stage manager surviving a
// rematch) must not alias an object that will receive its number after the serial counter is
// rewound. Never at the barrier: this match's objects keep their ids there (ContinueSerial).
void RewindSerial(const Omc::Guest& g, u32 counter)
{
  g.Set32(SERIAL, counter);
  std::set<u32> kept;
  std::vector<u32> move;
  for (const u32 task : LiveTasks(g))
  {
    const u32 id = g.U32(task + TASK_ID);
    if (id >= Gprb::KEPT_TASK_ID_BASE && id < 0x80000000)
      kept.insert(id);
    else if (id >= counter && id < Gprb::KEPT_TASK_ID_BASE)
      move.push_back(task);
  }
  u32 next = Gprb::KEPT_TASK_ID_BASE;
  for (u32 task : move)
  {
    while (kept.contains(next))
      ++next;
    g.Set32(task + TASK_ID, next++);
  }
}

// The barrier, on the joining side: the host's counter, or above the ids this match's objects
// already have here. An object that can hit keeps a copy of its id in its attack, so a renamed one
// hits nobody (Brawl Online 0.2.76, WriteSyncBlock).
void ContinueSerial(const Omc::Guest& g, u32 host)
{
  std::vector<u32> ids;
  for (const u32 task : LiveTasks(g))
    ids.push_back(g.U32(task + TASK_ID));
  const u32 counter = Gprb::TaskIdCounterFrom(host, ids);
  if (counter != host)
  {
    INFO_LOG_FMT(BRAWLBACK, "BO protocol: the task id counter goes on from {:#x}, not from the "
                            "host's {:#x}: this match's objects have the ids up to there",
                 counter, host);
  }
  g.Set32(SERIAL, counter);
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
  ContinueSerial(g, block.serial);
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

  Omc::PadBinding binding{};

  u16 ButtonsHeld(const Omc::Guest& g)
  {
    std::array<u8, 12> layout{};
    g.Read(0x805b7480 + 12 * local, layout.data(), 12);
    const auto pad = Omc::GamePad(Omc::ReadLocalPad(nullptr, nullptr, &binding), layout);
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
    RewindSerial(g, 0x10000);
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
        // Her setting, re-read at each game's start: a change applies from the next game.
        const int setting = Config::Get(Config::ONLINE_INPUT_DELAY);
        control.SetDelaySetting(setting, Orca::GetEnv("ORCA_BO_DELAY"));
        double delay_rtt = -1;
        const int delay = control.PickInputDelay(&delay_rtt, 0);
        const auto& opts = control.Options();
        std::string how = "fixed frames";
        if (opts.auto_delay)
        {
          how = fmt::format("{} profile, her base rule, ", Delay::DelayLevelName(opts.delay_level));
          how += delay_rtt >= 0 ? fmt::format("from a {:.0f} ms round trip", delay_rtt) :
                                  std::string("no round trip measured yet");
        }
        NOTICE_LOG_FMT(ROLLBACK, "BO protocol: input delay {} frames: setting {} ({})", delay,
                       setting, how);
        s_machine = std::make_unique<Machine>(system, transport, control.CurrentGame(), local,
                                              RulesForGame(control, ports), session, binding);
        LogStart(s_machine->scheduler, local, ports, control.CurrentGame().match_index + 1);
        s_sync = {};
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
      // Use the block GameBridge populated for this roster. The standalone
      // locator also supports a guest booted without the menu bridge.
      session = ::Online::GameBridge::SessionAddress();
      if (!session)
        session = FindSession(read);
      const auto key = BuildSetupKey(read, session);
      if (!(ports & (1 << local)) || std::popcount(ports) < 2 ||
          (UsesDepartureClaims(ports) && !session) ||
          !control.SetupReady(key, ButtonsHeld(g), ports, ReadSync(g), Omc::ReadTaskOrder(g)))
        return Step::Error;
      if (!Backend::EnterBarrier())
        return Step::Error;
      ready = true;
      s_in_match_shared.store(true, std::memory_order_release);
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

void ApplyGuestPads(const Omc::Guest& guest, Rollback::RingPort& ring, u32 session, u8 ports,
                    int frame, const AppliedPads& pads)
{
  ring.BeginSoundPass(frame);
  // Duels keep their legacy SI path. A claim can change which inputs
  // are neutral on replay, so update the SI ring and SESSION together.
  const bool claims = UsesDepartureClaims(ports);
  ring.SetPads(frame, claims ? RingPads(pads) : Net::Pads{});
  if (claims && session)
    guest.Write(session + ::Online::GameBridge::SESSION_GONE, pads.gone.data(),
                static_cast<u32>(pads.gone.size()));
}

u8 GonePorts(const Omc::Guest& guest, u32 session, u8 ports)
{
  u8 gone = 0;
  if (session)
    for (u32 port = 0; port < 4; ++port)
      if ((ports & (1u << port)) && guest.U8(session + ::Online::GameBridge::SESSION_GONE + port))
        gone |= 1u << port;
  return gone;
}

bool LocalPauseQuit(const Omc::Guest& guest, u32 session, u8 ports, int local)
{
  if (!session || !UsesDepartureClaims(ports) || local < 0 || local >= 4 || !(ports & (1u << local)))
    return false;
  namespace GB = ::Online::GameBridge;
  const u8 quit = guest.U8(session + GB::SESSION_QUIT_PORTS);
  const u8 stays = guest.U8(session + GB::SESSION_QUIT_STAYS);
  return (quit & ~stays & (1u << local)) != 0;
}

bool SelectedFor(std::string_view backend, bool own_engine_bo)
{
  if (backend.empty())
    return own_engine_bo;
  return backend == "bo";
}

namespace
{
// -1 unread, 0 off, 1 on. Read once: hooks and menus must agree for the whole process.
std::atomic<int> s_selected{-1};
}  // namespace

bool Selected()
{
  int selected = s_selected.load(std::memory_order_relaxed);
  if (selected < 0)
  {
    const bool own_engine_bo =
        BoMode::OwnEngine() && BoMode::EnabledFor(Orca::GetEnv("ORCA_BO_MODE"), true);
    selected = SelectedFor(Orca::GetEnv("ORCA_BO_BACKEND"), own_engine_bo) ? 1 : 0;
    s_selected.store(selected, std::memory_order_relaxed);
  }
  return selected == 1;
}

void SetSelectedForTests(std::optional<bool> selected)
{
  s_selected.store(selected ? (*selected ? 1 : 0) : -1, std::memory_order_relaxed);
}

void SetInMatchForTests()
{
  s_in_match_shared.store(true, std::memory_order_release);
}

bool Running()
{
  return s_machine != nullptr;
}

bool InMatch()
{
  return Running() || (s_barrier && s_barrier->ready);
}

bool InMatchAnyThread()
{
  return s_in_match_shared.load(std::memory_order_acquire);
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
  // The match's heaps are made by now and its objects are not: their free memory gets the same
  // bytes on every machine before anything is seeded (Brawl Online 0.2.76, OnStageCreate).
  const auto since = TimeSync::Clock::now();
  const auto fill = Gprb::FillFreeMatchMemory(guard.GetSystem().GetMemory());
  INFO_LOG_FMT(BRAWLBACK, "BO protocol: match memory cleared: {} heaps, {} KB free, {} KB of it left "
                          "over from before, {} bytes of fighter variables ({:.1f} ms)",
               fill.heaps, fill.bytes / 1024, fill.stale / 1024, fill.fighter_variables,
               std::chrono::duration<double, std::milli>(TimeSync::Clock::now() - since).count());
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
  s_in_match_shared.store(false, std::memory_order_release);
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
  {
    s_driver(guard);
    // Rollback write marks (Rollback/WriteMarks.h): compiled in once the match is armed, before its
    // first frame, so the session's first saves recompile nothing (as Omc::Match's setup does).
    if (s_barrier)
      Rollback::WriteMarks::EnableForSystem(system);
  }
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
    Orca::Audio::Nw4rHooks::EndPass();
    if (Orca::Audio::Nw4rHooks::RunStops(system, LOOP_TOP))
      return;
    if (Omc::LoadWait::Wait(system, guest))
      return;
    Common::FPU::LoadDefaultSIMDState();
    system.GetFifo().RunGpuAtFrameBoundary();
    if (!Rollback::IsResimulating())
      system.GetCoreTiming().PaceLoopTop();
    // A hidden re-run's drawing goes back on before this boundary saves or loads (RerunHide.h).
    Rollback::RerunHide::BoBoundaryStart(system);
    Step last = Step::Wait;
    for (;;)
    {
      const Step step = s_machine->scheduler.Update(TimeSync::Clock::now());
      last = step;
      if (step == Step::Error)
        ERROR_LOG_FMT(ROLLBACK, "BO rollback failed at {}", s_machine->scheduler.Current());
      if (step == Step::Ended || step == Step::Error)
      {
        s_result = s_machine->scheduler.Result();
        LogEnd(s_machine->scheduler, s_result);
        if (s_result)
          NOTICE_LOG_FMT(ROLLBACK,
                         "BO protocol end current={} guest={} set={} desync={} left={} quit={}",
                         s_result->end.end_frame, s_result->guest_frame, s_result->set_frame,
                         s_result->end.desync, s_result->end.peer_left, s_result->quit);
        if (s_result)
          s_machine->FinishGame(*s_result);
        if (!s_result || s_result->end.desync || s_result->end.peer_left)
          Omc::RequestQuit(guest);
        Stop();
        if (step == Step::Error)
          Backend::Leave("rollback failed");
      }
      // YG_SNAPTIME=1 (Rollback/Diag.h): each first run starts a frame; a re-run frame and the
      // waits below are put against it.
      if (step == Step::Resimulate)
        Rollback::Diag::AddLiveRerunFrame();
      if (step == Step::Run)
      {
        Rollback::Diag::OnLiveFrame(s_machine->scheduler.Current());
        LogWindow(s_machine->scheduler);
        LogSync(*s_machine);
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
      const auto wait_start = std::chrono::steady_clock::now();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      if (Rollback::Diag::SnapTime())
      {
        Rollback::Diag::AddLiveWait(std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - wait_start)
                                        .count());
      }
    }
    // Her ResimHide: a re-run that another re-run follows is never shown, so it skips the game's
    // drawing; the last re-run draws (RerunHide.h).
    if (s_machine && last == Step::Resimulate)
      Rollback::RerunHide::BoBoundaryEnd(system, true, s_machine->scheduler.RerunFollows());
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
