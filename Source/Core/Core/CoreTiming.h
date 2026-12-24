// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// This is a system to schedule events into the emulated machine's future. Time is measured
// in main CPU clock cycles.

// To schedule an event, you first have to register its type. This is where you pass in the
// callback. You then schedule events using the type id you get back.

// See HW/SystemTimers.cpp for the main part of Dolphin's usage of this scheduler.

// The int cyclesLate that the callbacks get is how many cycles late it was.
// So to schedule a new event on a regular basis:
// inside callback:
//   ScheduleEvent(periodInCycles - cyclesLate, callback, "whatever")

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/Functional.h"
#include "Common/HookableEvent.h"
#include "Common/SPSCQueue.h"
#include "Common/Timer.h"
#include "Core/CPUThreadConfigCallback.h"
#include "Core/Rollback/AudioPause.h"

class PointerWrap;

namespace Core
{
class System;
}

namespace CoreTiming
{
// Rollback harness diagnostics: when set, every executed event is appended.
extern std::vector<std::string>* g_rollback_event_trace;

// These really shouldn't be global, but jit64 accesses them directly
struct Globals
{
  s64 global_timer = 0;
  int slice_length = 0;
  u64 fake_TB_start_value = 0;
  u64 fake_TB_start_ticks = 0;
  float last_OC_factor_inverted = 0.0f;
};

using TimedCallback =
    Common::MoveOnlyFunction<void(Core::System& system, u64 userdata, s64 cyclesLate)>;

struct EventType
{
  TimedCallback callback;
  const std::string* name;
};

struct Event
{
  s64 time;
  u64 fifo_order;
  u64 userdata;
  EventType* type;

  // Sort by time, unless the times are the same, in which case sort by the order added to the queue
  constexpr auto operator<=>(const Event& other) const
  {
    return std::tie(time, fifo_order) <=> std::tie(other.time, other.fifo_order);
  }
  constexpr bool operator==(const Event& other) const
  {
    return std::tie(time, fifo_order) == std::tie(other.time, other.fifo_order);
  }
};

enum class FromThread
{
  CPU,
  NON_CPU,
  // Don't use ANY unless you're sure you need to call from
  // both the CPU thread and at least one other thread
  ANY
};

// helpers until the JIT is updated to use the instance
void GlobalAdvance();
void GlobalIdle();

class CoreTimingManager
{
public:
  explicit CoreTimingManager(Core::System& system);

  // CoreTiming begins at the boundary of timing slice -1. An initial call to Advance() is
  // required to end slice -1 and start slice 0 before the first cycle of code is executed.
  void Init();
  void Shutdown();

  // This should only be called from the CPU thread, if you are calling it any other thread, you are
  // doing something evil
  u64 GetTicks() const;
  u64 GetIdleTicks() const;
  TimePoint GetTargetHostTime(s64 target_cycle);

  // Orca rollback pacing (CPU thread). The throttle maps an emulated cycle to a host time. A
  // rollback restores that reference once the re-run catches up, so the rollback's cost is made up
  // instead of delaying every later frame. ResetThrottleToNow drops any lead or lag.
  std::pair<s64, TimePoint> GetThrottleReference() const;
  void SetThrottleReference(const std::pair<s64, TimePoint>& reference);
  void ResetThrottleToNow();
  // A time sync's factor on the emulation speed (1.0 = none), on top of the configured speed
  // (Brawl Online's gameplay session, Engine::SetRollbackSpeedAdjustment). CPU thread.
  void SetSpeedAdjustment(double factor);

#ifdef ORCA_BRAWL_ONLINE
  // Brawl Online gameplay session. The CPU owns the schedule, including the lead callback.
  // The video thread only needs the session's presentation switches.
  void SetPresentPacing(bool on);
  bool InPacedSession() const { return m_pacing.load(std::memory_order_acquire).session; }
  bool PresentPacingActive() const { return m_pacing.load(std::memory_order_relaxed).active; }
  static bool SessionImmediateXFB();
  bool SessionRush() const { return m_pacing.load(std::memory_order_relaxed).rush; }
  void OnPresentedXFBCopy();
  using PacedSleepLead = DT (*)();
  void SetPacedSleepLead(PacedSleepLead lead)
  {
    m_paced_sleep_lead = InPacedSession() ? lead : nullptr;
  }
  // A rollback's load and re-runs: the shown frame after them keeps the time it was due before.
  void BeginRollbackBurst();
  void EndRollbackResimulation(bool was_resimulating);

  // Region loads leave the sound system running. The session charges each re-run's fields
  // in ticks, since its passes need not start or end at a field boundary.
  void SetRollbackLoadWait(bool waiting);
  bool IsRollbackLoadWait() const { return m_rollback_load_wait; }
#endif

  void SetRollbackAudioWaits(bool wait)
  {
    m_rollback_audio_waits.store(wait, std::memory_order_relaxed);
    if (!wait)
    {
      m_rollback_audio_pause = 0;
      m_region_audio.reset();
    }
  }
  bool RollbackAudioWaits() const { return m_rollback_audio_waits.load(std::memory_order_relaxed); }
  void AddRollbackAudioPause(s64 ticks)
  {
    if (RollbackAudioWaits())
      m_rollback_audio_pause += ticks;
  }
  // RingPort bills actual ticks. The BO core supplies its own pause budget instead.
  void BeginRegionAudio()
  {
    m_region_audio.emplace();
    SetRollbackAudioWaits(true);
  }
  void SetRegionAudioRerun(bool active)
  {
    if (m_region_audio)
      m_region_audio->SetRerun(active, static_cast<s64>(GetTicks()));
  }
  const std::optional<Rollback::AudioPause>& RegionAudio() const { return m_region_audio; }
  bool TakeRollbackAudioPause(s64 ticks)
  {
    if (m_region_audio)
      return m_region_audio->Hold(static_cast<s64>(GetTicks()), ticks);
#ifdef ORCA_BRAWL_ONLINE
    // A BO load holds the DMA without spending the re-run's pause.
    if (IsRollbackLoadWait() && RollbackAudioWaits())
      return true;
#endif
    if (m_rollback_audio_pause <= 0)
      return false;
    // Keep the signed remainder for the next pause, including a partial DMA period.
    m_rollback_audio_pause -= ticks;
    return true;
  }

#ifdef ORCA_BRAWL_ONLINE
  // Moves the schedule earlier (a time sync's catch-up).
  void AdvanceThrottle(DT amount);
  DT TakeMaxBehindSchedule() { return std::exchange(m_max_behind_schedule, DT{}); }
  std::optional<TimePoint> ScheduledHostTime();
  DT TakeThrottleSleep() { return std::exchange(m_throttle_sleep, DT{}); }

  // A frame-end game waits before reading the controllers. Its picture is due at that same
  // instant, even if the wait ended early to leave room for a rollback.
  void SetFrameEndPresent(bool on);
  bool PaceLoopTop();
  bool LoopTopPacing(TimePoint now) const;
  TimePoint LoopTopDue() const { return m_loop_top_due; }
#endif

  // Orca: rollback in a frame's spare time. Until `owner` is gone, `poll` is called about every
  // millisecond the throttle sleeps on the CPU thread. Once it returns true the throttle stops
  // sleeping, and EarlyDue() is the time the sleeps would have lasted to, until ClearEarlyDue().
  void SetEarlyPoll(std::function<bool()> poll, std::weak_ptr<void> owner)
  {
    m_early_sample = {};
    m_early_poll = std::move(poll);
    m_early_owner = std::move(owner);
  }
  // Sleeps until `time`, or for about a millisecond if that is sooner.
  void SleepSlice(TimePoint time);
  std::optional<TimePoint> EarlyDue() const { return m_early_due; }
  // One host input read during the re-run, owned by the same session as the poll. The next
  // boundary replaces the poll and cancels the read if the whole burst finished in time.
  void SetEarlySample(std::function<void()> sample) { m_early_sample = std::move(sample); }
  // Wait for the read now if the next operation could block past its deadline.
  void CheckEarlySample(DT lead);
  void ClearEarlyDue()
  {
    m_early_sample = {};
    m_early_due.reset();
  }

  void RefreshConfig();

  void DoState(PointerWrap& p);

  // Returns the event_type identifier. if name is not unique, an existing event_type will be
  // discarded.
  bool HasEvent(const std::string& name) const { return m_event_types.contains(name); }
  EventType* RegisterEvent(const std::string& name, TimedCallback callback);
  void UnregisterAllEvents();

  // userdata MAY NOT CONTAIN POINTERS. userdata might get written and reloaded from savestates.
  // After the first Advance, the slice lengths and the downcount will be reduced whenever an event
  // is scheduled earlier than the current values (when scheduled from the CPU Thread only).
  // Scheduling from a callback will not update the downcount until the Advance() completes.
  void ScheduleEvent(s64 cycles_into_future, EventType* event_type, u64 userdata = 0,
                     FromThread from = FromThread::CPU);

  // We only permit one event of each type in the queue at a time.
  void RemoveEvent(EventType* event_type);
  void RemoveAllEvents(EventType* event_type);

  // Advance must be called at the beginning of dispatcher loops, not the end. Advance() ends
  // the previous timing slice and begins the next one, you must Advance from the previous
  // slice to the current one before executing any cycles. CoreTiming starts in slice -1 so an
  // Advance() is required to initialize the slice length before the first cycle of emulated
  // instructions is executed.
  // NOTE: Advance updates the PowerPC downcount and performs a PPC external exception check.
  void Advance();
  void MoveEvents();

  // Pretend that the main CPU has executed enough cycles to reach the next event.
  void Idle();

  // Clear all pending events. This should ONLY be done on exit or state load.
  void ClearPendingEvents();

  void LogPendingEvents() const;

  std::string GetScheduledEventsSummary() const;

  void AdjustEventQueueTimes(u32 new_ppc_clock, u32 old_ppc_clock);

  u32 GetFakeDecStartValue() const;
  void SetFakeDecStartValue(u32 val);
  u64 GetFakeDecStartTicks() const;
  void SetFakeDecStartTicks(u64 val);
  u64 GetFakeTBStartValue() const;
  void SetFakeTBStartValue(u64 val);
  u64 GetFakeTBStartTicks() const;
  void SetFakeTBStartTicks(u64 val);

  void ForceExceptionCheck(s64 cycles);

  // Directly accessed by the JIT.
  Globals& GetGlobals() { return m_globals; }

  // Throttle the CPU to the specified target cycle.
  void Throttle(const s64 target_cycle);

  // May be used from CPU or GPU thread.
  void SleepUntil(TimePoint time_point);

  // Used by VideoInterface
  bool UseImmediateXFB() const;
  bool GetVISkip() const;

  float GetOverclock() const;

  bool UseSyncOnSkipIdle() const;

private:
  Globals m_globals;

  Core::System& m_system;

  // unordered_map stores each element separately as a linked list node so pointers to elements
  // remain stable regardless of rehashes/resizing.
  std::unordered_map<std::string, EventType> m_event_types;

  // STATE_TO_SAVE
  // The queue is a min-heap using std::ranges::make_heap/push_heap/pop_heap.
  // We don't use std::priority_queue because we need to be able to serialize, unserialize and
  // erase arbitrary events (RemoveEvent()) regardless of the queue order. These aren't accommodated
  // by the standard adaptor class.
  std::vector<Event> m_event_queue;
  u64 m_event_fifo_id = 0;
  std::mutex m_ts_write_lock;

  // Event objects created from other threads.
  // The time value of each Event here is a cycles_into_future value.
  Common::SPSCQueue<Event> m_ts_queue;

  float m_last_oc_factor = 0.0f;

  s64 m_idled_cycles = 0;
  u32 m_fake_dec_start_value = 0;
  u64 m_fake_dec_start_ticks = 0;

  // Are we in a function that has been called from Advance()
  bool m_is_global_timer_sane = false;

  EventType* m_ev_lost = nullptr;

  CPUThreadConfigCallback::ConfigChangedCallbackID m_registered_config_callback_id;
  float m_config_oc_factor = 1.0f;
  float m_config_oc_inv_factor = 1.0f;
  bool m_config_sync_on_skip_idle = false;
  bool m_config_rush_frame_presentation = false;

#ifdef ORCA_BRAWL_ONLINE
  struct PresentationSettings
  {
    bool session;
    bool rush;
    bool immediate;
    bool active;
  };
  std::atomic<PresentationSettings> m_pacing{PresentationSettings{}};
  PacedSleepLead m_paced_sleep_lead = nullptr;
  std::optional<TimePoint> m_rollback_burst_due;
  // Session state outside DoState. Only the mode is also read by the mixer thread.
  bool m_rollback_load_wait = false;
#endif
  std::optional<Rollback::AudioPause> m_region_audio;
  std::atomic_bool m_rollback_audio_waits{false};
  s64 m_rollback_audio_pause = 0;
#ifdef ORCA_BRAWL_ONLINE
  DT m_max_behind_schedule{};
  DT m_throttle_sleep{};
  bool m_frame_end_present = false;
  TimePoint m_last_loop_top_pace{};
  TimePoint m_loop_top_due{};

  void RefreshPresentPacing();
  void NoteBehindSchedule(s64 cycle, TimePoint time);
  TimePoint ThrottleSleep(s64 cycle, TimePoint time, bool paced_lead);
  TimePoint PacedSleepUntil(TimePoint target);
#endif

  std::function<bool()> m_early_poll;
  std::function<void()> m_early_sample;
  std::weak_ptr<void> m_early_owner;
  std::optional<TimePoint> m_early_due;

  s64 m_throttle_reference_cycle = 0;
  TimePoint m_throttle_reference_time = Clock::now();
  u32 m_throttle_adj_clock_per_sec = 0;
  bool m_throttle_disable_vi_int = false;

  DT m_max_fallback = {};
  DT m_max_variance = {};
  bool m_correct_time_drift = false;
  double m_emulation_speed = 1.0;
  double m_speed_adjustment = 1.0;

  bool IsSpeedUnlimited() const;
  void UpdateSpeedLimit(s64 cycle, double new_speed);
  void ResetThrottle(s64 cycle);
  TimePoint CalculateTargetHostTimeInternal(s64 target_cycle);
  TimePoint ThrottleTarget(s64 target_cycle, TimePoint time);
  void UpdateVISkip(TimePoint current_time, TimePoint target_time);

  int DowncountToCycles(int downcount) const;
  int CyclesToDowncount(int cycles) const;

  std::atomic_bool m_use_precision_timer = false;
  Common::PrecisionTimer m_precision_cpu_timer;
  Common::PrecisionTimer m_precision_gpu_timer;

  Common::EventHook m_core_state_changed_hook;
  Common::EventHook m_frame_hook;

  // Used to optionally minimize throttling for improving input latency.
  std::atomic_bool m_throttled_after_presentation = false;
  DT m_max_throttle_skip_time{};
};

}  // namespace CoreTiming
