// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>

#include "Common/BlockingLoop.h"
#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/Event.h"
#include "Common/Flag.h"
#include "Common/Functional.h"

class PointerWrap;

namespace Core
{
class System;
}
namespace Orca
{
enum class ReadWaitMode : u8;
}
namespace CoreTiming
{
struct EventType;
}

namespace Fifo
{
// Used for diagnostics.
enum class SyncGPUReason
{
  Other,
  Wraparound,
  EFBPoke,
  PerfQuery,
  BBox,
  Swap,
  AuxSpace,
  // The game reset the FIFO (PI_FIFO_RESET). Like Other; told apart only by Orca/VideoWait.h.
  FifoReset,
};

class FifoManager final
{
public:
  explicit FifoManager(Core::System& system);
  FifoManager(const FifoManager& other) = delete;
  FifoManager(FifoManager&& other) = delete;
  FifoManager& operator=(const FifoManager& other) = delete;
  FifoManager& operator=(FifoManager&& other) = delete;
  ~FifoManager();

  void Init();
  void Shutdown();
  void Prepare();  // Must be called from the CPU thread.
  void DoState(PointerWrap& f);
  // Next-gen dual core, CPU thread, a rollback ring snapshot: the FIFO's CPU-thread side, which is
  // the partial command the preprocessor stopped at. A load needs the video thread drained first
  // (SyncGPU that may move the read pointer), and the restored command waits for it there.
  void DoStreamState(PointerWrap& p);
  void PauseAndLock();
  void RestoreState(bool was_running);
  void UpdateWantDeterminism(bool want);
#ifdef ORCA_BRAWL_ONLINE
  // Brawl Online's gameplay session (GameplaySession.cpp StartRunning/EndRunning), CPU thread with
  // emulation running: GPUDeterminismMode "auto" puts the deterministic GPU thread on for the
  // session and back to what the rest of the emulator wants after it, as her FifoManager does.
  void SetRollbackSessionDeterminism(bool active);
  bool WaitsForSyncPoints() const;
#endif
  bool UseDeterministicGPUThread() const { return m_use_deterministic_gpu_thread; }
  // Deterministic GPU thread in an Orca session with next-gen dual core on: the video thread never
  // changes emulated state, and the CPU thread never waits on video progress for anything the
  // game can see.
  bool DualCoreNG() const { return m_dualcore_ng; }
  // Tests: next-gen dual core without a session.
  void SetDualCoreNGForTest(bool on);
  void SetDualCoreNGForTest(bool on, Orca::ReadWaitMode mode);
  u64 ReadWaitTargetForTest() const { return m_read_wait_target; }
  bool UseSyncGPU() const { return m_config_sync_gpu; }

  // Next-gen dual core, CPU thread: runs `action` on the video thread when it has decoded every
  // command the CPU thread has preprocessed so far, before it decodes any later one. This is how
  // something the CPU thread decides at a point in emulated time (skipping rendering for re-run
  // frames) reaches the lagging video thread at the same point in the command stream.
  void QueueAtStreamPosition(Common::MoveOnlyFunction<void()> action);

  // Next-gen dual core, CPU thread: queues the present of a frame at this point in the command
  // stream and returns its number. The video thread presents it when it gets there.
  u64 QueueSwap(Common::MoveOnlyFunction<void()> present);
  // Next-gen dual core, CPU thread: waits until the video thread has presented frame `swap` (a
  // QueueSwap number), so the CPU thread runs at most a bounded distance ahead of the screen.
  void WaitForSwap(u64 swap);
  u64 SwapsPresented() const { return m_swaps_done.load(std::memory_order_acquire); }
  u64 SwapsQueued() const { return m_swaps_queued; }

  // Next-gen dual core, CPU thread, with Immediate XFB: the preprocessor passed a copy to the XFB,
  // which the video thread presents when it decodes it. The present counts as a swap, and gets the
  // time the throttle has for the next field now, as single core's does.
  void NotePreprocessedXFBCopy();
  // CPU thread: the emulated time of the next field.
  void SetNextFieldTicks(u64 ticks) { m_next_field_ticks = ticks; }

  // Next-gen dual core, CPU thread: the preprocessor passed a draw done or PE token. The game may
  // reuse the memory the commands before it read once it sees that. WaitForSyncPoints waits
  // through the last required token when the CPU thread signals the game.
  void NotePreprocessedSyncPoint();
  // CPU thread only. The preprocessor already visits the contents of copied display lists.
  void NotePreprocessedBP(u8 reg, u32 value);
  void NotePreprocessedDraw(bool indexed);
  void NoteGuestRead() { m_guest_read_pending = true; }
  void WaitForSyncPoints();

  // In deterministic GPU thread mode this waits for the GPU to be done with pending work.
  void SyncGPU(SyncGPUReason reason, bool may_move_read_ptr = true);

  // In single core mode, this runs the GPU for a single slice.
  // In dual core mode, this synchronizes with the GPU thread.
  void SyncGPUForRegisterAccess();

  // CPU thread, at a rollback match's frame boundary: what the CPU has sent goes to the GPU now and
  // not at the next sync slot, which moves when its interrupts come in emulated time
  // (Core/Omc/Match.cpp). Does nothing for a free-running GPU thread.
  void RunGpuAtFrameBoundary();

  void PushFifoAuxBuffer(const void* ptr, size_t size);
  void* PopFifoAuxBuffer(size_t size);

  void FlushGpu();
  void RunGpu();
  void GpuMaySleep();
  // Dual core: wakes the video thread so it runs queued requests now.
  void WakeGpuThread();
  void RunGpuLoop();
  void ExitGpuLoop();
  void EmulatorState(bool running);
  void ResetVideoBuffer();

private:
  void RefreshConfig();
  void ReadDataFromFifo(u32 read_ptr);
  void ReadDataFromFifoOnCPU(u32 read_ptr);
  int RunGpuOnCpu(int ticks);
  int WaitForGpuThread(int ticks);
  static void SyncGPUCallback(Core::System& system, u64 ticks, s64 cyclesLate);

  // Video thread: runs the stream actions at or before `reached` (the decoder's position when null)
  // and returns the position of the next one, or null when none is left.
  u8* RunReachedStreamActions(const u8* reached = nullptr);
  void QueueStreamAction(u8* position, Common::MoveOnlyFunction<void()> action);
  // Moves every queued stream action's position as the video buffer moves: positions at or after
  // `from` move down by `shift`, earlier ones go to `to`.
  void RebaseStreamActions(const u8* from, std::ptrdiff_t shift, u8* to);
  void DropStreamActions();

  static constexpr u32 FIFO_SIZE = 2 * 1024 * 1024;

  Common::BlockingLoop m_gpu_mainloop;

  Common::Flag m_emu_running_state;

  // Most of this array is unlikely to be faulted in...
  u8 m_fifo_aux_data[FIFO_SIZE]{};
  u8* m_fifo_aux_write_ptr = nullptr;
  u8* m_fifo_aux_read_ptr = nullptr;

  // This could be in SConfig, but it depends on multiple settings
  // and can change at runtime.
  bool m_use_deterministic_gpu_thread = false;
  // What Core last asked for, and whether a Brawl Online gameplay session adds to it.
  bool m_want_determinism = false;
  bool m_rollback_session_determinism = false;
  bool m_dualcore_ng = false;
  Orca::ReadWaitMode m_read_wait_mode{};
  bool m_dualcore_stall_give_up = false;
  bool m_gpu_idle_sleep = false;

  CoreTiming::EventType* m_event_sync_gpu = nullptr;

  // STATE_TO_SAVE
  u8* m_video_buffer = nullptr;
  u8* m_video_buffer_read_ptr = nullptr;
  std::atomic<u8*> m_video_buffer_write_ptr = nullptr;
  std::atomic<u8*> m_video_buffer_seen_ptr = nullptr;
  u8* m_video_buffer_pp_read_ptr = nullptr;
  // The read_ptr is always owned by the GPU thread.  In normal mode, so is the
  // write_ptr, despite it being atomic.  In deterministic GPU thread mode,
  // things get a bit more complicated:
  // - The seen_ptr is written by the GPU thread, and points to what it's already
  // processed as much of as possible - in the case of a partial command which
  // caused it to stop, not the same as the read ptr.  It's written by the GPU,
  // under the lock, and updating the cond.
  // - The write_ptr is written by the CPU thread after it copies data from the
  // FIFO.  Maybe someday it will be under the lock.  For now, because RunGpuLoop
  // polls, it's just atomic.
  // - The pp_read_ptr is the CPU preprocessing version of the read_ptr.

  struct StreamAction
  {
    u8* position;
    Common::MoveOnlyFunction<void()> action;
  };
  std::mutex m_stream_actions_lock;
  std::deque<StreamAction> m_stream_actions;
  std::atomic<size_t> m_stream_action_count = 0;

  // Next-gen dual core: frames presented and sync points reached, counted when the CPU thread
  // queues them and when the video thread gets to them.
  void PublishStreamCounter(std::atomic<u64>& counter, u64 value);
  void WaitForStreamCounter(const std::atomic<u64>& counter, u64 target, const char* what);
  void ReportStreamStall(const std::atomic<u64>& counter, u64 target, const char* what,
                         double waited_ms);
  void ResetStreamCounters();
  u64 m_swaps_queued = 0;
  std::atomic<u64> m_swaps_done = 0;
  u64 m_sync_points_queued = 0;
  std::atomic<u64> m_sync_points_done = 0;
  bool m_sync_point_pending = false;
  // CPU only. Multiple tokens in a gather chunk share a stream action. A read after the last
  // token in the chunk belongs to the next one, even if the current action also covers it.
  bool m_guest_read_pending = false;
  u64 m_read_wait_target = 0;
  // Enough BP state to prove a direct draw untextured without consulting the video thread.
  // Unknown state (including after a restore) assumes every stage might read.
  struct TextureReads
  {
    u16 enabled = 0xffff;
    u16 active = 0xffff;
    bool indirect = true;
    bool masked = true;
  };
  TextureReads m_texture_reads;
  bool m_xfb_copy_pending = false;
  u64 m_next_field_ticks = 0;
  std::mutex m_stream_counter_lock;
  std::condition_variable m_stream_counter_cv;
  // Video thread, for the stall report: what it is doing (VideoPhase), since when, and how far it
  // has decoded.
  enum class VideoPhase : int
  {
    Idle,
    Decoding,
    Action,
  };
  void SetVideoPhase(VideoPhase phase);
  std::atomic<VideoPhase> m_video_phase = VideoPhase::Idle;
  std::atomic<s64> m_video_phase_since_us = 0;
  std::atomic<u8*> m_video_decoded_ptr = nullptr;
  bool m_reported_split_action = false;
  bool m_reported_passed_action = false;
  u64 m_stream_stalls = 0;

  std::atomic<int> m_sync_ticks = 0;
  bool m_syncing_suspended = false;
  Common::Event m_sync_wakeup_event;

  std::optional<Config::ConfigChangedCallbackID> m_config_callback_id = std::nullopt;
  bool m_config_sync_gpu = false;
  int m_config_sync_gpu_max_distance = 0;
  int m_config_sync_gpu_min_distance = 0;
  float m_config_sync_gpu_overclock = 0.0f;

  Core::System& m_system;
};

bool AtBreakpoint(Core::System& system);
}  // namespace Fifo
