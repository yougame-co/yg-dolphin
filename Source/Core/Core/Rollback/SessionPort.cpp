// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/SessionPort.h"

#include <algorithm>
#include <chrono>
#include <optional>
#include <thread>

#include <fmt/format.h>

#include "Common/CPUDetect.h"
#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/Orca/Audio/Nw4rHooks.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/PadCodec.h"
#include "Core/Orca/Session/Replay.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/EarlySplit.h"
#include "Core/Rollback/OnlineMatch.h"
#include "Core/Rollback/RegionFile.h"
#include "Core/Rollback/RegionRing.h"
#include "Core/Rollback/RerunHide.h"
#include "Core/System.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/Present.h"

namespace Rollback
{
namespace
{
RingPort* s_active = nullptr;

// How long a time-sync wait holds this machine: one NTSC (60 Hz) frame.
constexpr std::chrono::microseconds FRAME_PERIOD{16'667};

// ORCA_EARLY_ROLLBACK=0 rolls back only at frame boundaries, as before.
bool EarlyRollbacksOn()
{
  static const bool s_on = Orca::GetEnv("ORCA_EARLY_ROLLBACK") != "0";
  return s_on;
}

// What an early rollback costs per frame it goes back, load included (running average), and when
// the one under way started. Emulation thread only.
double s_early_frame_ms = EARLY_FRAME_MS;
std::optional<TimePoint> s_early_start;
int s_early_depth = 0;

}  // namespace

bool CanRollBackEarly(Core::System& system)
{
  if (!EarlyRollbacksOn() || !system.GetFifo().DualCoreNG())
    return false;
  if (g_presenter)
    g_presenter->SetDefersPresents(true);
  return true;
}

bool EarlyRollbackDue(Core::System& system, const std::function<int()>& wrong_frames,
                      const std::function<void()>& sample, EarlyDecision* decision)
{
  auto& timing = system.GetCoreTiming();
  const auto due = timing.EarlyDue();
  if (!due)
    return false;
  if (s_early_start)
  {
    const double ms =
        std::chrono::duration<double, std::milli>(Clock::now() - *s_early_start).count();
    s_early_frame_ms += (std::min(ms / s_early_depth, 12.0) - s_early_frame_ms) / 8;
    s_early_start.reset();
  }
  const bool split2 = sample && Orca::EarlySplit2();
  while (Clock::now() < *due)
  {
    const int depth = wrong_frames();
    const double left_ms = DT_ms(*due - Clock::now()).count();
    const auto admission =
        FitsBefore(left_ms, depth, s_early_frame_ms, static_cast<bool>(sample), split2);
    if (decision && depth > 0)
      *decision = {admission, depth};
    if (admission != EarlyAdmission::Wait)
    {
      // Only split bursts need a mid-replay read. Their input wait must not train
      // the average for uninterrupted bursts.
      if (admission == EarlyAdmission::Split)
        timing.SetEarlySample(sample);
      else
      {
        s_early_start = Clock::now();
        s_early_depth = depth;
      }
      return true;
    }
    timing.SleepSlice(*due);
  }
  timing.ClearEarlyDue();
  return false;
}

RingPort::RingPort(Core::System& system, int max_rollback, bool unthrottled,
                   std::optional<SessionClock> clock)
    : m_system(system), m_ring(static_cast<std::size_t>(max_rollback) + 2),
      m_unthrottled(unthrottled || clock.has_value()), m_clock(clock)
{
  // Until the session sets them, every port reads as connected with nothing pressed.
  m_pads.fill(Orca::Net::DecodePad(Orca::Net::Pad{}));
  s_active = this;
  if (m_unthrottled)
    Core::SetIsThrottlerTempDisabled(true);
}

RingPort::RingPort(Core::System& system, std::unique_ptr<RegionRing> replay_ring,
                   const Orca::Audio::Nw4rTable* nw4r)
    : m_system(system), m_ring(2), m_region(std::move(replay_ring)), m_unthrottled(false)
{
  BeginRegionAudio(nw4r);
}

void RingPort::BeginSoundPass(int frame)
{
  if (m_dedupe)
    Orca::Audio::Nw4rHooks::BeginPass(frame);
}

void RingPort::BeginRegionAudio(const Orca::Audio::Nw4rTable* nw4r)
{
  if (m_region && nw4r && Orca::GetEnv("YG_REGION_SOUND_DEDUPE") != "0")
    m_dedupe = Orca::Audio::Nw4rHooks::Install(m_system, *nw4r);
  if (m_region && Orca::GetEnv("YG_REGION_AUDIO_PAUSE") != "0")
  {
    m_pause_audio = true;
    m_system.GetCoreTiming().BeginRegionAudio();
  }
}

void RingPort::FinishRegionAudio()
{
  if (std::exchange(m_dedupe, false))
    Orca::Audio::Nw4rHooks::Uninstall(m_system);
  if (!std::exchange(m_pause_audio, false))
    return;
  auto& timing = m_system.GetCoreTiming();
  timing.SetRegionAudioRerun(false);
  if (const auto& audio = timing.RegionAudio())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Region audio: paused {} ticks, re-run {} ticks, delta {}, DMA period {}",
                   audio->paused, audio->rerun, audio->paused - audio->rerun, audio->period);
    timing.SetRollbackAudioWaits(false);
  }
}

void RingPort::TryBeginRegionMode(const Orca::Profile& profile, std::string_view region_id,
                                  const RegionRing::Ranges& extra_excludes)
{
  std::string error;
  if (auto regions = RegionFile::ResolveProfile(m_system, profile, region_id, &error))
  {
    auto& exclude = regions->exclude;
    exclude.insert(exclude.end(), extra_excludes.begin(), extra_excludes.end());
    auto ring = std::make_unique<RegionRing>();
    if (ring->Begin(m_system, regions->set, exclude, true))
    {
      m_region = std::move(ring);
      BeginRegionAudio(regions->nw4r ? &*regions->nw4r : nullptr);
      NOTICE_LOG_FMT(ROLLBACK, "Using region snapshots for this session");
      return;
    }
    error = "could not arm region copy-on-write tracking";
  }
  WARN_LOG_FMT(ROLLBACK, "Using whole snapshots for this session: {}", error);
}

std::optional<std::size_t> RingPort::SaveRecoveryPoint(bool fail_state_for_test)
{
  if (m_system.IsDualCoreMode() && !m_system.GetFifo().DualCoreNG())
    m_system.GetFifo().SyncGPU(Fifo::SyncGPUReason::Other, true);
  SnapshotRing::RecoveryCopy recovery{*m_region, 0, fail_state_for_test};
  if (m_ring.Save(m_system, 0, &recovery) == SnapshotRing::SaveResult::Failed)
    return std::nullopt;
  return recovery.bytes;
}

void RingPort::EndRegionMode()
{
  SetResimulating(false);
  FinishRegionAudio();
  m_region.reset();
  m_saved_since_run = -1;
}

bool RingPort::RecoverWhole()
{
  EndRegionMode();
  const bool restored = Load(0);
  m_ring.Reset(m_system);
  ResetPacing();
  return restored;
}

void RingPort::DropRegionTrackingForTest()
{
  if (m_region)
    Cow::Disarm(m_region.get());
}

bool RingPort::HasRegionFrame(int frame) const
{
  return m_region && m_region->SlotsBackForTag(frame) >= 0;
}

RingPort::~RingPort()
{
  FinishRegionAudio();
  if (m_region && s_active != this)  // Offline probe.
  {
    Rollback::SetResimulating(false);
    return;
  }
  m_system.GetCoreTiming().SetEarlyPoll({}, {});
  m_system.GetCoreTiming().ClearEarlyDue();
  if (g_presenter)
    g_presenter->SetDefersPresents(false);
  if (s_active == this)
    s_active = nullptr;
  m_ring.Reset(m_system);
  Rollback::SetResimulating(false);
  if (m_unthrottled)
    Core::SetIsThrottlerTempDisabled(false);
}

RingPort* RingPort::Active()
{
  return s_active;
}

bool RingPort::Save(int frame)
{
  // A stalled boundary asks for the same frame again; nothing has run since.
  if (m_saved_since_run == frame)
    return !m_region || Cow::IsArmedFor(m_region.get());
  const auto start = std::chrono::steady_clock::now();
  // In dual core the video thread must finish the FIFO before the machine is copied. Next-gen dual
  // core captures the video thread's side in the command stream instead.
  if (m_system.IsDualCoreMode() && !m_system.GetFifo().DualCoreNG())
    m_system.GetFifo().SyncGPU(Fifo::SyncGPUReason::Other, true);
  bool allocated = false;
  if (m_region)
  {
    m_region->Save(m_system, frame);
  }
  else
  {
    const auto result = m_ring.Save(m_system, frame, nullptr, frame == m_portable_frame);
    if (result == SnapshotRing::SaveResult::Failed)
      return false;
    allocated = result == SnapshotRing::SaveResult::Allocated;
  }
  if (m_region && !m_region->Count())
    return false;
  double ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  if (Diag::SnapTime())
    Diag::AddPortSave(ms);
  // A slot's first use allocates ~100 MB, so it is not a representative sample. Otherwise blend in
  // 1/8 of each sample, capped at 4x the estimate so one slow save barely moves it.
  if (!allocated)
  {
    if (m_save_ms > 0)
      ms = std::min(ms, 4 * m_save_ms);
    m_save_ms = m_save_ms == 0 ? ms : m_save_ms + (ms - m_save_ms) / 8;
  }
  m_saved_since_run = frame;
  return true;
}

bool RingPort::Load(int frame)
{
  // Loading re-anchors the throttle. Keep the current reference so the time the rollback takes is
  // made up afterwards.
  auto& timing = m_system.GetCoreTiming();
  if (!m_resimulating && !m_reference_before_load)
  {
    m_reference_before_load = timing.GetThrottleReference();
    if (m_region)
      m_ticks_at_load = static_cast<s64>(timing.GetTicks());
  }
  m_saved_since_run = -1;
  const auto start = std::chrono::steady_clock::now();
  if (m_system.IsDualCoreMode() && !m_system.GetFifo().DualCoreNG())
    m_system.GetFifo().SyncGPU(Fifo::SyncGPUReason::Other, true);
  bool loaded;
  if (m_region)
  {
    const u64 ticks = timing.GetTicks();
    const s32 downcount = m_system.GetPPCState().downcount;
    loaded = m_region->Load(m_system, m_region->SlotsBackForTag(frame));
    if (!loaded)
      m_reference_before_load.reset();
    Diag::CheckRegionLoad(m_system, ticks, downcount);
  }
  else
  {
    loaded = m_ring.Load(m_system, frame);
  }
  if (Diag::SnapTime())
  {
    Diag::AddPortLoad(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
  }
  return loaded;
}

void RingPort::SetPads(int frame, const Orca::Net::Pads& pads)
{
  Orca::Net::ReplayRecordingScope::RecordPads(frame, pads);
  // Called once for every frame about to run.
  for (std::size_t port = 0; port < pads.size(); ++port)
    m_pads[port] = Orca::Net::DecodePad(pads[port]);
  m_saved_since_run = -1;
  // StretchPacing: a frame's first run starts per_frame later (earlier when negative) on the
  // throttle's schedule. Not in a re-run, which is unthrottled and ends by restoring the reference
  // saved before its load. A re-run's lateness is taken back the same way (CatchUp.h).
  const bool first_run = !m_resimulating && !m_catching_up && !m_reference_before_load;
  if (!first_run || (!m_clock && m_stretch_frames <= 0 && m_catch_up.Owed() <= 0 && !m_skip_pending))
    return;
  auto& timing = m_system.GetCoreTiming();
  // Shortening only while on schedule: a frame already late (after a hitch, a pause or a load)
  // would turn the earlier reference into a burst of fast frames on top of the throttle's own
  // catch-up. A late frame's time-sync share is dropped, not carried; what a re-run owes stays owed.
  // Stretching always applies. A frame starts just after the throttle's target on schedule, so
  // "late" means more than LATE_SLACK.
  constexpr std::chrono::milliseconds LATE_SLACK{4};
  const double now_us = m_clock ? static_cast<double>(m_clock->NowUs()) : 0;
  const double due_us = m_virtual_due_us.value_or(now_us);
  const bool late = m_clock ? DT_us(now_us - due_us) > LATE_SLACK :
                              Clock::now() - timing.GetTargetHostTime(
                                                 static_cast<s64>(timing.GetTicks())) > LATE_SLACK;
  DT adjustment{};
  if (m_stretch_frames > 0)
  {
    --m_stretch_frames;
    if (m_stretch_per_frame.count() >= 0 || !late || m_stretch_always)
      adjustment += std::chrono::duration_cast<DT>(m_stretch_per_frame);
  }
  if (m_skip_pending)
  {
    m_skip_pending = false;
    if (late)
    {
      ++m_skips_dropped;
    }
    else
    {
      ++m_skips_applied;
      adjustment -= m_clock ? std::chrono::duration_cast<DT>(DT_us(m_clock->frame_us)) :
                              std::chrono::duration_cast<DT>(FRAME_PERIOD);
    }
  }
  if (!late && m_catch_up.Owed() > 0)
    adjustment -= std::chrono::duration_cast<DT>(DT_ms(m_catch_up.Take()));

  if (m_clock)
  {
    // Apply the same corrections to a virtual deadline. The barrier, never a host sleep,
    // controls when the next tick arrives.
    m_virtual_due_us = due_us + m_clock->frame_us + DT_us(adjustment).count();
  }
  else if (adjustment != DT::zero())
  {
    auto reference = timing.GetThrottleReference();
    reference.second += adjustment;
    timing.SetThrottleReference(reference);
  }
}

void RingPort::SetCatchingUp(bool catching_up)
{
  if (catching_up == m_catching_up)
    return;
  m_catching_up = catching_up;
  Rollback::SetResimulating(m_catching_up || m_resimulating);
  if (!catching_up)
  {
    m_reference_before_load.reset();
    ResetPacing();
  }
}

bool RingPort::LoadImage(MachineImage image, int frame)
{
  m_saved_since_run = -1;
  return m_ring.LoadMachineImage(m_system, std::move(image), frame);
}

void RingPort::SetRerunFollows(bool follows)
{
  // Orca::Net's checksums cover all of RAM, and a hidden re-run leaves its drawing heaps and the
  // emulated clock unlike the other side's (the sync test: every frame after a hidden pass differs
  // in RAM, ~1,400 ticks early). Keep the measurement override outside classic sessions.
  // OMC drives its own drawing policy directly from Live.
  RerunHide::SetRerunFollows(follows && !Orca::SessionActive() && RerunHide::ForcedOn());
}

void RingPort::SetResimulating(bool resimulating)
{
  if (m_pause_audio && resimulating != m_resimulating)
    m_system.GetCoreTiming().SetRegionAudioRerun(resimulating);
  m_resimulating = resimulating;
  Rollback::SetResimulating(resimulating || m_catching_up);
  if (!resimulating && m_reference_before_load)
  {
    if (m_clock)
    {
      m_reference_before_load.reset();
      if (m_virtual_due_us && !m_external_pacing)
      {
        const double late_us = static_cast<double>(m_clock->NowUs()) - *m_virtual_due_us;
        *m_virtual_due_us += 1000 * m_catch_up.AfterRerun(late_us / 1000);
      }
      return;
    }
    auto& timing = m_system.GetCoreTiming();
    if (m_region)
    {
      // A region load leaves devices and time live. Remove the entire burst, including any
      // LoadWait ticks, exactly once before CatchUp computes host lateness.
      auto reference = *m_reference_before_load;
      reference.first += static_cast<s64>(timing.GetTicks()) - m_ticks_at_load;
      timing.SetThrottleReference(reference);
      Diag::CheckRegionBurst(m_system, m_ticks_at_load, m_reference_before_load->first);
    }
    else
    {
      timing.SetThrottleReference(*m_reference_before_load);
    }
    m_reference_before_load.reset();
    if (m_external_pacing)
      return;
    // How late the next frame is on that schedule: a small lateness is made up at once, as before;
    // a bigger one moves the schedule to now and is taken back over the next frames (CatchUp.h).
    const double late_ms = std::chrono::duration<double, std::milli>(
                               Clock::now() -
                               timing.GetTargetHostTime(static_cast<s64>(timing.GetTicks())))
                               .count();
    if (const double shift_ms = m_catch_up.AfterRerun(late_ms); shift_ms > 0)
    {
      auto reference = timing.GetThrottleReference();
      reference.second +=
          std::chrono::duration_cast<DT>(std::chrono::duration<double, std::milli>(shift_ms));
      timing.SetThrottleReference(reference);
    }
  }
}

std::optional<u64> RingPort::SnapshotChecksum(int frame)
{
  // A desync is found a round trip or so after the checksum; this keeps several seconds of maps.
  constexpr std::size_t KEPT_BLOCK_MAPS = 16;
  // Hashed on a worker so the frame that asks doesn't pay for all of RAM: nullopt until it is
  // done, and the session asks again at the next boundary. YG_COW_SYNC_CHECKSUM=1 hashes in the
  // frame instead, as before.
  static const bool sync = Orca::GetEnv("YG_COW_SYNC_CHECKSUM") == "1";
  std::vector<u16> blocks;
  const std::optional<u64> hash =
      sync ? m_ring.RamChecksum(frame, &blocks) : m_ring.RamChecksumAsync(frame, &blocks);
  if (hash)
  {
    m_block_maps[frame] = std::move(blocks);
    while (m_block_maps.size() > KEPT_BLOCK_MAPS)
      m_block_maps.erase(m_block_maps.begin());
  }
  return hash;
}

std::vector<u16> RingPort::BlockMap(int frame) const
{
  const auto it = m_block_maps.find(frame);
  return it == m_block_maps.end() ? std::vector<u16>{} : it->second;
}

std::string RingPort::HostCpu() const
{
  return fmt::format("cpu {}, avx512 {}", cpu_info.model_name, cpu_info.bAVX512F ? 1 : 0);
}

void RingPort::ResetPacing()
{
  m_reference_before_load.reset();
  // The stall or wait just gave time back; the next time-sync window measures again, and nothing a
  // re-run left owed is taken back.
  m_stretch_frames = 0;
  m_catch_up.Clear();
  if (m_clock)
    m_virtual_due_us = static_cast<double>(m_clock->NowUs()) + m_clock->frame_us;
  else
    m_system.GetCoreTiming().ResetThrottleToNow();
}

void RingPort::SetTimeSync2(bool on, double keep_ms)
{
  m_stretch_always = on;
  m_catch_up.SetKeep(on ? keep_ms : 0);
}

void RingPort::StretchPacing(std::chrono::microseconds per_frame, int frames)
{
  // Negative shortens: the side behind catches up rather than the side ahead only slowing down.
  m_stretch_per_frame = per_frame;
  m_stretch_frames = std::max(frames, 0);
}

Orca::Net::Step StepSession(Orca::Net::Session& session, Orca::Net::Game& game, int completed_frame,
                            const std::function<Orca::Net::Pad()>& sample_local,
                            const std::function<bool()>& stopping,
                            std::chrono::microseconds stall_wait,
                            std::chrono::milliseconds give_up_after, bool* gave_up,
                            std::chrono::nanoseconds* waited_time,
                            const std::function<bool(std::chrono::steady_clock::time_point)>&
                                hold_silence,
                            OnlineMatch::StallBudget* stall_budget,
                            const std::function<bool(std::chrono::steady_clock::time_point)>&
                                room_recovering)
{
  return StepSession(session, game, completed_frame,
      std::function<Orca::Net::Pad(int)>([&](int seat) {
        return seat == session.LocalSeat() ? sample_local() : Orca::Net::Pad{};
      }), stopping, stall_wait, give_up_after, gave_up, waited_time, hold_silence,
      stall_budget, room_recovering);
}

Orca::Net::Step StepSession(Orca::Net::Session& session, Orca::Net::Game& game, int completed_frame,
                            const std::function<Orca::Net::Pad(int)>& sample_local,
                            const std::function<bool()>& stopping,
                            std::chrono::microseconds stall_wait,
                            std::chrono::milliseconds give_up_after, bool* gave_up,
                            std::chrono::nanoseconds* waited_time,
                            const std::function<bool(std::chrono::steady_clock::time_point)>&
                                hold_silence,
                            OnlineMatch::StallBudget* stall_budget,
                            const std::function<bool(std::chrono::steady_clock::time_point)>&
                                room_recovering)
{
  if (auto& system = Core::System::GetInstance();
      RingPort::Active() == &game && CanRollBackEarly(system))
  {
    system.GetCoreTiming().SetEarlyPoll(
        [&session] { return !session.Resimulating() && session.PollEarly(); }, session.Alive());
    if (session.CaughtUp(completed_frame) && EarlyRollbackDue(system, [&session] {
          return session.PollEarly() ? session.WrongFrames() : 0;
        }))
    {
      return session.EarlyRollback();
    }
  }
  const auto step_start = std::chrono::steady_clock::now();
  Orca::Net::Pads local_pads{};
  const auto sample = [&] {
    const int lead = session.LocalSeat();
    local_pads[lead] = sample_local(lead);
    for (int seat = 0; seat < Orca::Net::MAX_SEATS; ++seat)
      if (seat != lead && session.IsLocal(seat))
        local_pads[seat] = sample_local(seat);
  };
  sample();
  bool waited = false;
  // From the end of the first call that said wait or stall to the start of the last call.
  std::optional<std::chrono::steady_clock::time_point> wait_from;
  const auto end_wait = [&](std::chrono::steady_clock::time_point until) {
    if (waited_time && wait_from && until > *wait_from)
      *waited_time += until - *wait_from;
  };
  std::optional<std::chrono::steady_clock::time_point> held_since;
  std::optional<std::chrono::steady_clock::time_point> stall_start;
  const auto finish = [&](Orca::Net::Step result) {
    if (stall_budget && result.kind == Orca::Net::StepKind::Run)
      stall_budget->Progress(std::chrono::steady_clock::now(), result.frame);
    if (stall_budget)
      stall_budget->FinishStep(stall_start, std::chrono::steady_clock::now(), session.InputStalled(),
                               result.kind != Orca::Net::StepKind::Ended);
    return result;
  };
  std::chrono::steady_clock::time_point last_poll;
  // Whether this call has held the emulator longer than give_up_after. A gap of over a second
  // between polls means this process was suspended (e.g. the computer slept), not that the other
  // side went away, so the timer restarts.
  const auto held_too_long = [&] {
    const auto now = std::chrono::steady_clock::now();
    if (!held_since || now - last_poll > std::chrono::seconds(1))
      held_since = now;
    last_poll = now;
    if (give_up_after.count() <= 0 || now - *held_since <= give_up_after)
      return false;
    if (hold_silence && hold_silence(now))
    {
      if (stall_budget)
        stall_budget->ObserveRecovery(true);
      return false;
    }
    if (gave_up)
      *gave_up = true;
    return true;
  };
  const auto budget_too_long = [&](std::chrono::steady_clock::time_point now,
                                   std::chrono::steady_clock::time_point since) {
    if (!stall_budget || !stall_budget->Poll(now, since, room_recovering && room_recovering(now)))
      return false;
    WARN_LOG_FMT(ROLLBACK,
                 "Online: held on the other players for {} s of the last {} s: they count "
                 "as silent",
                 OnlineMatch::StallBudget::STALL_BUDGET.count(),
                 OnlineMatch::StallBudget::STALL_WINDOW.count());
    if (gave_up)
      *gave_up = true;
    return true;
  };
  while (true)
  {
    const auto call_start = std::chrono::steady_clock::now();
    const Orca::Net::Step step = session.OnBoundary(completed_frame, local_pads[session.LocalSeat()], &local_pads);
    if (step.kind == Orca::Net::StepKind::Wait || step.kind == Orca::Net::StepKind::Stall)
    {
      if (!wait_from)
        wait_from = std::chrono::steady_clock::now();
    }
    if (step.kind == Orca::Net::StepKind::Wait)
    {
      // Time sync: this machine is ahead. Hold one frame, then pace from now so the throttle
      // doesn't race to make up the held frame.
      if (stopping() || budget_too_long(std::chrono::steady_clock::now(), step_start) ||
          held_too_long())
      {
        end_wait(std::chrono::steady_clock::now());
        return finish({Orca::Net::StepKind::Ended, step.frame});
      }
      std::this_thread::sleep_for(FRAME_PERIOD);
      waited = true;
      // The session decides a wait before sampling, so the frame uses the pad read now.
      sample();
      continue;
    }
    if (step.kind != Orca::Net::StepKind::Stall)
    {
      end_wait(call_start);
      if (waited)
        game.ResetPacing();
      return finish(step);
    }
    const auto poll_time = std::chrono::steady_clock::now();
    if (!stall_start)
      stall_start = step_start;
    if (stopping() || budget_too_long(poll_time, *stall_start) || held_too_long())
    {
      end_wait(std::chrono::steady_clock::now());
      return finish({Orca::Net::StepKind::Ended, step.frame});
    }
    if (stall_wait.count() > 0)
      std::this_thread::sleep_for(stall_wait);
  }
}
}  // namespace Rollback
