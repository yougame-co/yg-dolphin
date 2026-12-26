// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/CoreTiming.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/Assert.h"
#include "Common/ChunkFile.h"
#include "Common/Logging/Log.h"
#include "Common/PictureGap.h"
#include "Common/SPSCQueue.h"
#include "Common/ScopeGuard.h"

#include "Core/AchievementManager.h"
#include "Core/CPUThreadConfigCallback.h"
#ifdef ORCA_BRAWL_ONLINE
#include "Core/Config/GraphicsSettings.h"
#endif
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/HW/SystemTimers.h"
#include "Core/Orca/Perf.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

#include "VideoCommon/Fifo.h"
#include "VideoCommon/OnScreenDisplay.h"
#include "VideoCommon/PerformanceMetrics.h"
#include "VideoCommon/VideoBackendBase.h"
#include "VideoCommon/VideoConfig.h"
#include "VideoCommon/VideoEvents.h"

namespace CoreTiming
{
std::vector<std::string>* g_rollback_event_trace = nullptr;

static constexpr int MAX_SLICE_LENGTH = 20000;

static void EmptyTimedCallback(Core::System& system, u64 userdata, s64 cyclesLate)
{
}

CoreTimingManager::CoreTimingManager(Core::System& system) : m_system(system)
{
}

// Changing the CPU speed in Dolphin isn't actually done by changing the physical clock rate,
// but by changing the amount of work done in a particular amount of time. This tends to be more
// compatible because it stops the games from actually knowing directly that the clock rate has
// changed, and ensures that anything based on waiting a specific number of cycles still works.
//
// Technically it might be more accurate to call this changing the IPC instead of the CPU speed,
// but the effect is largely the same.
int CoreTimingManager::DowncountToCycles(int downcount) const
{
  return static_cast<int>(downcount * m_globals.last_OC_factor_inverted);
}

int CoreTimingManager::CyclesToDowncount(int cycles) const
{
  return static_cast<int>(cycles * m_last_oc_factor);
}

EventType* CoreTimingManager::RegisterEvent(const std::string& name, TimedCallback callback)
{
  // check for existing type with same name.
  // we want event type names to remain unique so that we can use them for serialization.
  ASSERT_MSG(POWERPC, !m_event_types.contains(name),
             "CoreTiming Event \"{}\" is already registered. Events should only be registered "
             "during Init to avoid breaking save states.",
             name);

  auto info = m_event_types.emplace(name, EventType{std::move(callback), nullptr});
  EventType* event_type = &info.first->second;
  event_type->name = &info.first->first;
  return event_type;
}

void CoreTimingManager::UnregisterAllEvents()
{
  ASSERT_MSG(POWERPC, m_event_queue.empty(), "Cannot unregister events with events pending");
  m_event_types.clear();
}

void CoreTimingManager::Init()
{
  m_system.GetPPCState().downcount = CyclesToDowncount(MAX_SLICE_LENGTH);
  m_globals.slice_length = MAX_SLICE_LENGTH;
  m_globals.global_timer = 0;
  m_idled_cycles = 0;

  // The time between CoreTiming being initialized and the first call to Advance() is considered
  // the slice boundary between slice -1 and slice 0. Dispatcher loops must call Advance() before
  // executing the first PPC cycle of each slice to prepare the slice length and downcount for
  // that slice.
  m_is_global_timer_sane = true;

  // Reset data used by the throttling system
  ResetThrottle(0);

  m_event_fifo_id = 0;
  m_ev_lost = RegisterEvent("_lost_event", &EmptyTimedCallback);

  m_registered_config_callback_id =
      CPUThreadConfigCallback::AddConfigChangedCallback([this]() { RefreshConfig(); });
  RefreshConfig();

  m_last_oc_factor = m_config_oc_factor;
  m_globals.last_OC_factor_inverted = m_config_oc_inv_factor;

  m_core_state_changed_hook = Core::AddOnStateChangedCallback([this](Core::State state) {
    if (state == Core::State::Running)
    {
      // We don't want Throttle to attempt catch-up for all the time lost while paused.
      ResetThrottle(GetTicks());
    }
  });

  m_throttled_after_presentation = false;
  m_frame_hook = m_system.GetVideoEvents().after_present_event.Register([this](const PresentInfo&) {
#ifdef ORCA_BRAWL_ONLINE
    // The CPU has already re-armed Rush at the copy. A late GPU swap must not do it again.
    if (PresentPacingActive())
      return;
#endif
    m_throttled_after_presentation.store(false, std::memory_order_relaxed);
  });
}

void CoreTimingManager::Shutdown()
{
  m_core_state_changed_hook.reset();

  std::lock_guard lk(m_ts_write_lock);
  MoveEvents();
  ClearPendingEvents();
  UnregisterAllEvents();
  CPUThreadConfigCallback::RemoveConfigChangedCallback(m_registered_config_callback_id);
  m_frame_hook.reset();
  SetRollbackAudioWaits(false);
#ifdef ORCA_BRAWL_ONLINE
  // Stopping emulation can bypass the session's last loop top, even in a countdown load.
  m_rollback_load_wait = false;
  if (InPacedSession())
  {
    SetPresentPacing(false);
    m_speed_adjustment = 1.0;
    Rollback::SetResimulating(false);
  }
#endif
  m_early_poll = {};
  ClearEarlyDue();
}

void CoreTimingManager::RefreshConfig()
{
  m_config_oc_factor =
      (Config::Get(Config::MAIN_OVERCLOCK_ENABLE) ? Config::Get(Config::MAIN_OVERCLOCK) : 1.0f) *
      (Config::Get(Config::MAIN_VI_OVERCLOCK_ENABLE) ? Config::Get(Config::MAIN_VI_OVERCLOCK) :
                                                       1.0f);
  m_config_oc_inv_factor = 1.0f / m_config_oc_factor;
  m_config_sync_on_skip_idle = Config::Get(Config::MAIN_SYNC_ON_SKIP_IDLE);
  m_config_rush_frame_presentation = Config::Get(Config::MAIN_RUSH_FRAME_PRESENTATION);
#ifdef ORCA_BRAWL_ONLINE
  if (InPacedSession())
    RefreshPresentPacing();
#endif

  // We don't want to skip so much throttling that the audio buffer overfills.
  m_max_throttle_skip_time =
      std::chrono::milliseconds{Config::Get(Config::MAIN_AUDIO_BUFFER_SIZE)} / 2;

  // A maximum fallback is used to prevent the system from sleeping for
  // too long or going full speed in an attempt to catch up to timings.
  m_max_fallback = std::chrono::duration_cast<DT>(DT_ms(Config::Get(Config::MAIN_MAX_FALLBACK)));

  m_max_variance = std::chrono::duration_cast<DT>(DT_ms(Config::Get(Config::MAIN_TIMING_VARIANCE)));

  m_correct_time_drift = Config::Get(Config::MAIN_CORRECT_TIME_DRIFT);

  if (AchievementManager::GetInstance().IsHardcoreModeActive() &&
      Config::Get(Config::MAIN_EMULATION_SPEED) < 1.0f &&
      Config::Get(Config::MAIN_EMULATION_SPEED) > 0.0f)
  {
    Config::SetCurrent(Config::MAIN_EMULATION_SPEED, 1.0f);
    OSD::AddMessage("Minimum speed is 100% in Hardcore Mode");
  }

  UpdateSpeedLimit(GetTicks(), Config::Get(Config::MAIN_EMULATION_SPEED));

  m_use_precision_timer = Config::Get(Config::MAIN_PRECISION_FRAME_TIMING);
}

void CoreTimingManager::DoState(PointerWrap& p)
{
  std::lock_guard lk(m_ts_write_lock);
  p.Do(m_globals.slice_length);
  p.Do(m_globals.global_timer);
  p.Do(m_idled_cycles);
  p.Do(m_fake_dec_start_value);
  p.Do(m_fake_dec_start_ticks);
  p.Do(m_globals.fake_TB_start_value);
  p.Do(m_globals.fake_TB_start_ticks);
  p.Do(m_last_oc_factor);
  m_globals.last_OC_factor_inverted = 1.0f / m_last_oc_factor;
  p.Do(m_event_fifo_id);

  p.DoMarker("CoreTimingData");

  MoveEvents();
  const auto events = p.Position();
  std::vector<Event> candidate;
  p.DoEachElement(p.Network() ? candidate : m_event_queue, [this](PointerWrap& pw, Event& ev) {
    pw.Do(ev.time);
    pw.Do(ev.fifo_order);

    // this is why we can't have (nice things) pointers as userdata
    pw.Do(ev.userdata);

    // we can't savestate ev.type directly because events might not get registered in the same
    // order (or at all) every time.
    // so, we savestate the event's type's name, and derive ev.type from that when loading.
    std::string name;
    if (pw.Network())
    {
      u32 length = 0;
      pw.Do(length);
      if (!pw.IsReadMode() || !length || length > 64)
        return pw.SetMeasureMode();
      name.resize(length);
      pw.DoArray(name.data(), length);
    }
    else
    {
      if (!pw.IsReadMode())
        name = *ev.type->name;
      pw.Do(name);
    }
    if (pw.Network() && (!pw.IsReadMode() || !m_event_types.contains(name)))
      return pw.SetMeasureMode();
    if (pw.IsReadMode())
    {
      auto itr = m_event_types.find(name);
      if (itr != m_event_types.end())
      {
        ev.type = &itr->second;
      }
      else
      {
        WARN_LOG_FMT(POWERPC,
                     "Lost event from savestate because its type, \"{}\", has not been registered.",
                     name);
        ev.type = m_ev_lost;
      }
    }
  }, 256);
  p.JoinRange(Common::JoinField::Events, events);
  if (p.Network() && !p.IsReadMode())
    return;
  p.DoMarker("CoreTimingEvents");

  if (p.IsReadMode())
  {
    if (p.Network())
      m_event_queue = std::move(candidate);
    // When loading from a save state, we must assume the Event order is random and meaningless.
    // The exact layout of the heap in memory is implementation defined, therefore it is platform
    // and library version specific.
    std::ranges::make_heap(m_event_queue, std::ranges::greater{});

    // The stave state has changed the time, so our previous Throttle targets are invalid.
    // Especially when global_time goes down; So we create a fake throttle update.
    ResetThrottle(m_globals.global_timer);
  }
}

// This should only be called from the CPU thread. If you are calling
// it from any other thread, you are doing something evil
u64 CoreTimingManager::GetTicks() const
{
  u64 ticks = static_cast<u64>(m_globals.global_timer);
  if (!m_is_global_timer_sane)
  {
    int downcount = DowncountToCycles(m_system.GetPPCState().downcount);
    ticks += m_globals.slice_length - downcount;
  }
  return ticks;
}

u64 CoreTimingManager::GetIdleTicks() const
{
  return static_cast<u64>(m_idled_cycles);
}

void CoreTimingManager::ClearPendingEvents()
{
  m_event_queue.clear();
}

void CoreTimingManager::ScheduleEvent(s64 cycles_into_future, EventType* event_type, u64 userdata,
                                      FromThread from)
{
  ASSERT_MSG(POWERPC, event_type, "Event type is nullptr, will crash now.");

  bool from_cpu_thread;
  if (from == FromThread::ANY)
  {
    from_cpu_thread = Core::IsCPUThread();
  }
  else
  {
    from_cpu_thread = from == FromThread::CPU;
    ASSERT_MSG(POWERPC, from_cpu_thread == Core::IsCPUThread(),
               "A \"{}\" event was scheduled from the wrong thread ({})", *event_type->name,
               from_cpu_thread ? "CPU" : "non-CPU");
  }

  if (from_cpu_thread)
  {
    s64 timeout = GetTicks() + cycles_into_future;

    // If this event needs to be scheduled before the next advance(), force one early
    if (!m_is_global_timer_sane)
      ForceExceptionCheck(cycles_into_future);

    m_event_queue.emplace_back(Event{timeout, m_event_fifo_id++, userdata, event_type});
    std::ranges::push_heap(m_event_queue, std::ranges::greater{});
  }
  else
  {
    if (Core::WantsDeterminism())
    {
      ERROR_LOG_FMT(POWERPC,
                    "Someone scheduled an off-thread \"{}\" event while netplay or "
                    "movie play/record was active.  This is likely to cause a desync.",
                    *event_type->name);
    }

    std::lock_guard lk(m_ts_write_lock);
    m_ts_queue.Push(Event{cycles_into_future, 0, userdata, event_type});
  }
}

void CoreTimingManager::RemoveEvent(EventType* event_type)
{
  const size_t erased =
      std::erase_if(m_event_queue, [&](const Event& e) { return e.type == event_type; });

  // Removing random items breaks the invariant so we have to re-establish it.
  if (erased != 0)
  {
    std::ranges::make_heap(m_event_queue, std::ranges::greater{});
  }
}

void CoreTimingManager::RemoveAllEvents(EventType* event_type)
{
  MoveEvents();
  RemoveEvent(event_type);
}

void CoreTimingManager::ForceExceptionCheck(s64 cycles)
{
  cycles = std::max<s64>(0, cycles);
  auto& ppc_state = m_system.GetPPCState();
  if (DowncountToCycles(ppc_state.downcount) > cycles)
  {
    // downcount is always (much) smaller than MAX_INT so we can safely cast cycles to an int here.
    // Account for cycles already executed by adjusting the m_globals.slice_length
    m_globals.slice_length -= DowncountToCycles(ppc_state.downcount) - static_cast<int>(cycles);
    ppc_state.downcount = CyclesToDowncount(static_cast<int>(cycles));
  }
}

void CoreTimingManager::MoveEvents()
{
  while (!m_ts_queue.Empty())
  {
    auto& ev = m_event_queue.emplace_back(m_ts_queue.Front());
    m_ts_queue.Pop();

    ev.fifo_order = m_event_fifo_id++;
    ev.time += m_globals.global_timer;

    std::ranges::push_heap(m_event_queue, std::ranges::greater{});
  }
}

void CoreTimingManager::Advance()
{
  CPUThreadConfigCallback::CheckForConfigChanges();

  // A re-run can span the next pad read. Check between CPU slices without putting
  // a host deadline on the guest event queue.
  if (m_early_sample)
    CheckEarlySample(std::chrono::microseconds{1250});

  MoveEvents();

  auto& power_pc = m_system.GetPowerPC();
  auto& ppc_state = power_pc.GetPPCState();

  int cyclesExecuted = m_globals.slice_length - DowncountToCycles(ppc_state.downcount);
  m_globals.global_timer += cyclesExecuted;
  m_last_oc_factor = m_config_oc_factor;
  m_globals.last_OC_factor_inverted = m_config_oc_inv_factor;
  m_globals.slice_length = MAX_SLICE_LENGTH;

  m_is_global_timer_sane = true;

  while (!m_event_queue.empty() && m_event_queue.front().time <= m_globals.global_timer)
  {
    Event evt = m_event_queue.front();
    std::ranges::pop_heap(m_event_queue, std::ranges::greater{});
    m_event_queue.pop_back();
    if (g_rollback_event_trace)
    {
      g_rollback_event_trace->push_back(fmt::format("{} t={} late={} ud={}", *evt.type->name,
                                                    evt.time, m_globals.global_timer - evt.time,
                                                    evt.userdata));
    }
    if (Rollback::Diag::PassTimed()) [[unlikely]]
    {
      // A timed pass (Rollback::Diag, YG_SNAPTIME=1 or ORCA_TEST_PERF): the event's own time,
      // without the waits and sleeps timed inside it.
      const u64 nested = Rollback::Diag::PassNestedNs();
      const u64 start = Rollback::Diag::PassScope::NowNs();
      evt.type->callback(m_system, evt.userdata, m_globals.global_timer - evt.time);
      const u64 took = Rollback::Diag::PassScope::NowNs() - start;
      const u64 inner = Rollback::Diag::PassNestedNs() - nested;
      Rollback::Diag::PassAdd(Rollback::Diag::EventWork(evt.type->name),
                              took > inner ? took - inner : 0);
      continue;
    }
    evt.type->callback(m_system, evt.userdata, m_globals.global_timer - evt.time);
  }

  m_is_global_timer_sane = false;

  // Still events left (scheduled in the future)
  if (!m_event_queue.empty())
  {
    m_globals.slice_length = static_cast<int>(
        std::min<s64>(m_event_queue.front().time - m_globals.global_timer, MAX_SLICE_LENGTH));
  }

  ppc_state.downcount = CyclesToDowncount(m_globals.slice_length);

  // Check for any external exceptions.
  // It's important to do this after processing events otherwise any exceptions will be delayed
  // until the next slice:
  //        Pokemon Box refuses to boot if the first exception from the audio DMA is received late
  power_pc.CheckExternalExceptions();
}

TimePoint CoreTimingManager::CalculateTargetHostTimeInternal(s64 target_cycle)
{
  const s64 elapsed_cycles = target_cycle - m_throttle_reference_cycle;
  return m_throttle_reference_time +
         Clock::duration{std::chrono::seconds{elapsed_cycles}} / m_throttle_adj_clock_per_sec;
}

bool CoreTimingManager::IsSpeedUnlimited() const
{
#ifdef ORCA_BRAWL_ONLINE
  if (IsRollbackLoadWait())
    return true;
#endif
  // Orca: frames re-run after a rollback load catch up to the present as fast as possible.
  return m_throttle_adj_clock_per_sec == 0 || Core::GetIsThrottlerTempDisabled() ||
         Rollback::IsResimulating();
}

std::pair<s64, TimePoint> CoreTimingManager::GetThrottleReference() const
{
  return {m_throttle_reference_cycle, m_throttle_reference_time};
}

void CoreTimingManager::SetThrottleReference(const std::pair<s64, TimePoint>& reference)
{
  m_throttle_reference_cycle = reference.first;
  m_throttle_reference_time = reference.second;
}

void CoreTimingManager::ResetThrottleToNow()
{
#ifdef ORCA_BRAWL_ONLINE
  m_rollback_burst_due.reset();
#endif
  ResetThrottle(static_cast<s64>(GetTicks()));
}

TimePoint CoreTimingManager::GetTargetHostTime(s64 target_cycle)
{
  if (IsSpeedUnlimited())
    return Clock::now();

  return CalculateTargetHostTimeInternal(target_cycle);
}

void CoreTimingManager::CheckEarlySample(DT lead)
{
  if (!m_early_sample || !m_early_due || *m_early_due - Clock::now() > lead)
    return;
  auto sample = std::exchange(m_early_sample, {});
  if (m_early_owner.expired())
    return;

  // Even a 1 ms timer sleep can overshoot the remaining fraction of the frame.
  while (Clock::now() < *m_early_due)
    std::this_thread::yield();
  sample();
}

void CoreTimingManager::SleepSlice(TimePoint time)
{
  // The precision timer spins at the end of every sleep, so only the last one uses it.
  constexpr std::chrono::milliseconds PRECISE{2};
  const TimePoint now = Clock::now();
  if (time - now <= PRECISE)
  {
    SleepUntil(time);
    return;
  }
  {
    const Common::PictureGap::Scope gap(Common::PictureGap::Work::Sleep);
    const Rollback::Diag::PassScope pass(Rollback::Diag::PassWork::Sleep);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const DT slept = Clock::now() - now;
  m_system.GetPerfMetrics().CountThrottleSleep(slept);
  Orca::Perf::AddSleep(slept);
}

void CoreTimingManager::SleepUntil(TimePoint time_point)
{
  const bool use_precision_timer = m_use_precision_timer.load(std::memory_order_relaxed);

  if (Core::IsCPUThread())
  {
    const Common::PictureGap::Scope gap(Common::PictureGap::Work::Sleep);
    const Rollback::Diag::PassScope pass(Rollback::Diag::PassWork::Sleep);
    const TimePoint time = Clock::now();

    if (use_precision_timer)
      m_precision_cpu_timer.SleepUntil(time_point);
    else
      std::this_thread::sleep_until(time_point);

    // Count amount of time sleeping for analytics
    const TimePoint time_after_sleep = Clock::now();
    m_system.GetPerfMetrics().CountThrottleSleep(time_after_sleep - time);
    // Orca: and for this machine's own speed, which leaves waits out (Orca/Perf.h).
    Orca::Perf::AddSleep(time_after_sleep - time);
  }
  else
  {
    if (use_precision_timer)
      m_precision_gpu_timer.SleepUntil(time_point);
    else
      std::this_thread::sleep_until(time_point);
  }
}

void CoreTimingManager::Throttle(const s64 target_cycle)
{
  const TimePoint time = Clock::now();

#ifdef ORCA_BRAWL_ONLINE
  const auto pacing = m_pacing.load(std::memory_order_relaxed);
  if (pacing.session)
    NoteBehindSchedule(target_cycle, time);
#endif

  const bool already_throttled =
      m_throttled_after_presentation.exchange(true, std::memory_order_relaxed);

  // If RushFramePresentation is enabled, try to Throttle just once after each presentation.
  //  This lowers input latency by speeding through to presentation after grabbing input.
  // Make sure we don't get too far ahead of proper timing though,
  //  otherwise the emulator unreasonably speeds through loading screens that don't have XFB copies,
  //  making audio sound terrible.
  bool skip = already_throttled && m_config_rush_frame_presentation;
#ifdef ORCA_BRAWL_ONLINE
  if (pacing.session)
    skip = LoopTopPacing(time) || (already_throttled && pacing.rush);
#endif
  if (skip && GetTargetHostTime(target_cycle) - time < m_max_throttle_skip_time)
    return;

  // Measure current performance after throttling.
  Common::ScopeGuard perf_marker{[&] {
    m_system.GetPerfMetrics().CountPerformanceMarker(
        target_cycle, m_system.GetSystemTimers().GetTicksPerSecond());
  }};

  // Orca: a frame the game holds (a scene load) runs unthrottled past its first three video frames.
  if (IsSpeedUnlimited() || Rollback::FrameHeld(target_cycle))
  {
    ResetThrottle(target_cycle);
    m_throttle_disable_vi_int = false;
    return;
  }

#ifdef ORCA_BRAWL_ONLINE
  if (pacing.session)
  {
    ThrottleSleep(target_cycle, time, !already_throttled && !LoopTopPacing(time));
    return;
  }
#endif

  const TimePoint target_time = ThrottleTarget(target_cycle, time);
  UpdateVISkip(time, target_time);

  if (m_early_poll && m_early_owner.expired())
  {
    m_early_poll = {};
    ClearEarlyDue();
  }
  if (m_early_due)
  {
    m_early_due = std::max(*m_early_due, target_time);
    return;
  }
  if (m_early_poll)
  {
    while (Clock::now() < target_time)
    {
      if (m_early_poll())
      {
        m_early_due = target_time;
        return;
      }
      SleepSlice(target_time);
    }
    return;
  }

  SleepUntil(target_time);
}

TimePoint CoreTimingManager::ThrottleTarget(s64 target_cycle, TimePoint time)
{
  // Push throttle reference values forward by exact seconds.
  // This avoids drifting from cumulative rounding errors.
  const s64 sec_adj = (target_cycle - m_throttle_reference_cycle) / m_throttle_adj_clock_per_sec;
  m_throttle_reference_cycle += sec_adj * m_throttle_adj_clock_per_sec;
  m_throttle_reference_time += std::chrono::seconds{sec_adj};

  TimePoint target_time = CalculateTargetHostTimeInternal(target_cycle);
  const TimePoint min_target = time - m_max_fallback;
  // "Correct Time Drift" prevents relaxing the schedule when the CPU falls behind.
  if (!m_correct_time_drift && target_time < min_target)
  {
    const DT adjustment = min_target - target_time;
    DEBUG_LOG_FMT(CORE, "Core can not keep up with timings! [relaxing timings by {} us]",
                  DT_us(adjustment).count());
    m_throttle_reference_time += adjustment;
    target_time += adjustment;
  }
  return target_time;
}

#ifdef ORCA_BRAWL_ONLINE
// Read the same config keys with the stock client's defaults, without setting a layer or
// changing Orca's own defaults. The gameplay core also asks about XFB before picking delay.
bool CoreTimingManager::SessionImmediateXFB()
{
  static const Config::Info<bool> immediate{Config::GFX_HACK_IMMEDIATE_XFB.GetLocation(), true};
  return Config::Get(immediate);
}

void CoreTimingManager::RefreshPresentPacing()
{
  // Publish the result so the after-present callback never reads CPU-owned config or FIFO state.
  static const Config::Info<bool> rush_setting{Config::MAIN_RUSH_FRAME_PRESENTATION.GetLocation(),
                                                true};
  const bool rush = Config::Get(rush_setting);
  const bool immediate = SessionImmediateXFB();
  const bool cpu_sees_copies =
      !m_system.IsDualCoreMode() || m_system.GetFifo().UseDeterministicGPUThread();
  const bool active =
      Config::Get(Config::MAIN_ROLLBACK_PRESENT_PACING) && rush && immediate && cpu_sees_copies;
  m_pacing.store({true, rush, immediate, active}, std::memory_order_release);
}

void CoreTimingManager::SetPresentPacing(bool on)
{
  if (on == InPacedSession())
    return;
  m_paced_sleep_lead = nullptr;
  m_rollback_burst_due.reset();
  m_max_behind_schedule = {};
  m_throttle_sleep = {};
  m_frame_end_present = false;
  m_last_loop_top_pace = {};
  m_loop_top_due = {};
  m_throttled_after_presentation.store(false, std::memory_order_relaxed);
  if (on)
  {
    // A lagging menu frame must not leave a VI skip latched through the session.
    m_throttle_disable_vi_int = false;
    RefreshPresentPacing();
  }
  else
  {
    m_pacing.store({}, std::memory_order_release);
  }
}

void CoreTimingManager::OnPresentedXFBCopy()
{
  if (PresentPacingActive())
    m_throttled_after_presentation.store(false, std::memory_order_relaxed);
}

void CoreTimingManager::BeginRollbackBurst()
{
  if (!InPacedSession() || m_rollback_burst_due || m_throttle_adj_clock_per_sec == 0 ||
      Core::GetIsThrottlerTempDisabled())
  {
    return;
  }
  // At the loop top, before the load: these ticks are the end of the frame just shown.
  m_rollback_burst_due = Rollback::IsResimulating() ?
                             Clock::now() :
                             CalculateTargetHostTimeInternal(static_cast<s64>(GetTicks()));
}

void CoreTimingManager::EndRollbackResimulation(bool was_resimulating)
{
  if (m_rollback_burst_due)
  {
    // The re-run's ticks are skipped, and its host time comes out of this frame's slack.
    m_throttle_reference_cycle = static_cast<s64>(GetTicks());
    m_throttle_reference_time = *std::exchange(m_rollback_burst_due, std::nullopt);
  }
  else if (was_resimulating)
  {
    ResetThrottleToNow();
  }
}

void CoreTimingManager::SetRollbackLoadWait(bool waiting)
{
  if (m_rollback_load_wait == waiting)
    return;
  m_rollback_load_wait = waiting;
  // Resume from now after an unthrottled load. A re-run has its own deadline to restore.
  if (!waiting && !Rollback::IsResimulating())
    ResetThrottle(static_cast<s64>(GetTicks()));
}

void CoreTimingManager::AdvanceThrottle(DT amount)
{
  const auto shift = std::chrono::duration_cast<Clock::duration>(amount);
  m_throttle_reference_time -= shift;
  // A rollback under way resumes at its due time, so that moves as well.
  if (m_rollback_burst_due)
    *m_rollback_burst_due -= shift;
}

void CoreTimingManager::NoteBehindSchedule(s64 cycle, TimePoint time)
{
  if (!IsSpeedUnlimited())
    m_max_behind_schedule = std::max(m_max_behind_schedule,
                                     time - CalculateTargetHostTimeInternal(cycle));
}

std::optional<TimePoint> CoreTimingManager::ScheduledHostTime()
{
  if (!InPacedSession() || IsSpeedUnlimited())
    return std::nullopt;
  return CalculateTargetHostTimeInternal(static_cast<s64>(GetTicks()));
}

TimePoint CoreTimingManager::PacedSleepUntil(TimePoint target)
{
  // Reconsider incoming inputs every millisecond. Only the final sleep uses the precision
  // timer, whose spin would otherwise consume the whole slice.
  for (;;)
  {
    const TimePoint wake = target - m_paced_sleep_lead();
    const TimePoint now = Clock::now();
    if (now >= wake)
      return now;
    if (wake - now <= std::chrono::milliseconds(3))
      SleepUntil(wake);
    else
      SleepSlice(wake);
  }
}

TimePoint CoreTimingManager::ThrottleSleep(s64 cycle, TimePoint time, bool paced_lead)
{
  // Host time only. In particular, the loop-top wait must never cause a VI interrupt skip.
  const TimePoint target = ThrottleTarget(cycle, time);
  TimePoint end = target;
  if (paced_lead && m_paced_sleep_lead && PresentPacingActive())
    end = std::min(PacedSleepUntil(target), target);
  else
    SleepUntil(target);
  if (end > time)
    m_throttle_sleep += end - time;
  return target;
}

void CoreTimingManager::SetFrameEndPresent(bool on)
{
  m_frame_end_present = on && InPacedSession();
  m_last_loop_top_pace = {};
}

bool CoreTimingManager::LoopTopPacing(TimePoint now) const
{
  // Give pacing back to the regular throttle during long loads.
  return m_frame_end_present && m_last_loop_top_pace != TimePoint{} &&
         now - m_last_loop_top_pace < std::chrono::milliseconds(100);
}

bool CoreTimingManager::PaceLoopTop()
{
  if (!m_frame_end_present)
    return false;
  const TimePoint time = Clock::now();
  m_last_loop_top_pace = time;
  const s64 ticks = static_cast<s64>(GetTicks());
  NoteBehindSchedule(ticks, time);
  m_throttled_after_presentation.store(true, std::memory_order_relaxed);
  if (IsSpeedUnlimited())
  {
    ResetThrottle(ticks);
    m_loop_top_due = time;
  }
  else
  {
    m_loop_top_due = ThrottleSleep(ticks, time, true);
  }
  m_system.GetPerfMetrics().CountPerformanceMarker(ticks,
                                                   m_system.GetSystemTimers().GetTicksPerSecond());
  return true;
}
#endif

void CoreTimingManager::UpdateSpeedLimit(s64 cycle, double new_speed)
{
  m_emulation_speed = new_speed;

  const u32 new_clock_per_sec = std::lround(m_system.GetSystemTimers().GetTicksPerSecond() *
                                            new_speed * m_speed_adjustment);

  const bool was_limited = m_throttle_adj_clock_per_sec != 0;
  if (was_limited)
  {
    // Adjust throttle reference for graceful clock speed transition.
    const s64 ticks = cycle - m_throttle_reference_cycle;
    const s64 new_ticks = ticks * new_clock_per_sec / m_throttle_adj_clock_per_sec;
    m_throttle_reference_cycle = cycle - new_ticks;
  }

  m_throttle_adj_clock_per_sec = new_clock_per_sec;
}

void CoreTimingManager::SetSpeedAdjustment(double factor)
{
  if (!(factor > 0) || factor == m_speed_adjustment)
    return;
  m_speed_adjustment = factor;
  UpdateSpeedLimit(GetTicks(), m_emulation_speed);
}

void CoreTimingManager::ResetThrottle(s64 cycle)
{
  m_throttle_reference_cycle = cycle;
  m_throttle_reference_time = Clock::now();
}

void CoreTimingManager::UpdateVISkip(TimePoint current_time, TimePoint target_time)
{
  const DT vi_fallback = std::min(m_max_variance, m_max_fallback);

  // Skip the VI interrupt if the CPU is lagging by a certain amount.
  // It doesn't matter what amount of lag we skip VI at, as long as it's constant.
  const TimePoint vi_target = current_time - vi_fallback / 2;
  m_throttle_disable_vi_int = target_time < vi_target;
}

bool CoreTimingManager::UseImmediateXFB() const
{
#ifdef ORCA_BRAWL_ONLINE
  const auto pacing = m_pacing.load(std::memory_order_acquire);
  if (pacing.session)
    return pacing.immediate;
#endif
  return g_ActiveConfig.bImmediateXFB;
}

bool CoreTimingManager::GetVISkip() const
{
  return m_throttle_disable_vi_int && g_ActiveConfig.bVISkip && !Core::WantsDeterminism();
}

float CoreTimingManager::GetOverclock() const
{
  return m_config_oc_factor;
}

bool CoreTimingManager::UseSyncOnSkipIdle() const
{
  return m_config_sync_on_skip_idle;
}

void CoreTimingManager::LogPendingEvents() const
{
  auto clone = m_event_queue;
  std::ranges::sort(clone);
  for (const Event& ev : clone)
  {
    INFO_LOG_FMT(POWERPC, "PENDING: Now: {} Pending: {} Type: {}", m_globals.global_timer, ev.time,
                 *ev.type->name);
  }
}

// Should only be called from the CPU thread after the PPC clock has changed
void CoreTimingManager::AdjustEventQueueTimes(u32 new_ppc_clock, u32 old_ppc_clock)
{
  const s64 ticks = m_globals.global_timer;

  UpdateSpeedLimit(ticks, m_emulation_speed);

  m_system.GetPerfMetrics().AdjustClockSpeed(ticks, new_ppc_clock, old_ppc_clock);

  for (Event& ev : m_event_queue)
  {
    const s64 ev_ticks = (ev.time - ticks) * new_ppc_clock / old_ppc_clock;
    ev.time = ticks + ev_ticks;
  }
}

void CoreTimingManager::Idle()
{
  if (m_config_sync_on_skip_idle)
  {
    // When the FIFO is processing data we must not advance because in this way
    // the VI will be desynchronized. So, We are waiting until the FIFO finish and
    // while we process only the events required by the FIFO.
    m_system.GetFifo().FlushGpu();
  }

  auto& ppc_state = m_system.GetPPCState();
  PowerPC::UpdatePerformanceMonitor(ppc_state.downcount, 0, 0, ppc_state);
  m_idled_cycles += DowncountToCycles(ppc_state.downcount);
  ppc_state.downcount = 0;
}

std::string CoreTimingManager::GetScheduledEventsSummary() const
{
  std::string text = "Scheduled events\n";
  text.reserve(1000);

  auto clone = m_event_queue;
  std::ranges::sort(clone);
  for (const Event& ev : clone)
  {
    text += fmt::format("{} : {} {:016x}\n", *ev.type->name, ev.time, ev.userdata);
  }
  return text;
}

u32 CoreTimingManager::GetFakeDecStartValue() const
{
  return m_fake_dec_start_value;
}

void CoreTimingManager::SetFakeDecStartValue(u32 val)
{
  m_fake_dec_start_value = val;
}

u64 CoreTimingManager::GetFakeDecStartTicks() const
{
  return m_fake_dec_start_ticks;
}

void CoreTimingManager::SetFakeDecStartTicks(u64 val)
{
  m_fake_dec_start_ticks = val;
}

u64 CoreTimingManager::GetFakeTBStartValue() const
{
  return m_globals.fake_TB_start_value;
}

void CoreTimingManager::SetFakeTBStartValue(u64 val)
{
  m_globals.fake_TB_start_value = val;
}

u64 CoreTimingManager::GetFakeTBStartTicks() const
{
  return m_globals.fake_TB_start_ticks;
}

void CoreTimingManager::SetFakeTBStartTicks(u64 val)
{
  m_globals.fake_TB_start_ticks = val;
}

void GlobalAdvance()
{
  Core::System::GetInstance().GetCoreTiming().Advance();
}

void GlobalIdle()
{
  Core::System::GetInstance().GetCoreTiming().Idle();
}

}  // namespace CoreTiming
