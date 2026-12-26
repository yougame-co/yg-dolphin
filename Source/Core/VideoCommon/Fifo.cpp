// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/Fifo.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <iterator>
#include <string>

#include <fmt/format.h>

#include "Common/Assert.h"
#include "Common/BlockingLoop.h"
#include "Common/ChunkFile.h"
#include "Common/Event.h"
#include "Common/FPURoundMode.h"
#include "Common/Logging/Log.h"
#include "Common/MemoryUtil.h"
#include "Common/MsgHandler.h"
#include "Common/PictureGap.h"

#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/CoreTiming.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/Host.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/VideoWait.h"
#include "Core/Rollback/Diag.h"
#include "Core/System.h"

#include "VideoCommon/AsyncRequests.h"
#include "VideoCommon/BPMemory.h"
#ifdef ORCA_BRAWL_ONLINE
#include "VideoCommon/BrawlOnlinePacing.h"
#endif
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/DataReader.h"
#include "VideoCommon/FramebufferManager.h"
#include "VideoCommon/OpcodeDecoding.h"
#include "VideoCommon/Present.h"
#include "VideoCommon/VertexLoaderManager.h"
#include "VideoCommon/VertexManagerBase.h"
#include "VideoCommon/VideoBackendBase.h"
#include "VideoCommon/VideoConfig.h"
#include "VideoCommon/VideoState.h"

namespace Fifo
{
static constexpr int GPU_TIME_SLOT_SIZE = 1000;

FifoManager::FifoManager(Core::System& system) : m_system{system}
{
}

FifoManager::~FifoManager() = default;

void FifoManager::RefreshConfig()
{
  m_config_sync_gpu = Config::Get(Config::MAIN_SYNC_GPU);
  m_config_sync_gpu_max_distance = Config::Get(Config::MAIN_SYNC_GPU_MAX_DISTANCE);
  m_config_sync_gpu_min_distance = Config::Get(Config::MAIN_SYNC_GPU_MIN_DISTANCE);
  m_config_sync_gpu_overclock = Config::Get(Config::MAIN_SYNC_GPU_OVERCLOCK);
}

void FifoManager::DoState(PointerWrap& p)
{
  p.DoArray(m_video_buffer, FIFO_SIZE);
  u8* write_ptr = m_video_buffer_write_ptr;
  if (!p.DoPointer(write_ptr, m_video_buffer, FIFO_SIZE))
    return;
  m_video_buffer_write_ptr = write_ptr;
  if (!p.DoPointer(m_video_buffer_read_ptr, m_video_buffer, FIFO_SIZE))
    return;
  if (p.IsReadMode() && m_video_buffer_read_ptr > write_ptr)
  {
    p.SetMeasureMode();
    return;
  }
  if (p.IsReadMode() && m_use_deterministic_gpu_thread)
  {
    // We're good and paused, right?
    m_video_buffer_seen_ptr = m_video_buffer_pp_read_ptr = m_video_buffer_read_ptr;
    m_texture_reads = {};
    NoteGuestRead();  // The restored state may redisplay an XFB.
    // Whatever the CPU thread queued before the load runs before the loaded commands.
    RebaseStreamActions(m_video_buffer + FIFO_SIZE + 1, 0, m_video_buffer_read_ptr);
  }

  p.Do(m_sync_ticks);
  p.Do(m_syncing_suspended);
}

void FifoManager::DoStreamState(PointerWrap& p)
{
  u32 tail = static_cast<u32>(m_video_buffer_write_ptr.load() - m_video_buffer_pp_read_ptr);
  p.Do(tail);
  if (p.IsReadMode())
  {
    // After the drain both read pointers are at the start of the buffer and the video thread is
    // idle, with the seen pointer at the write pointer.
    if (tail > FIFO_SIZE || m_video_buffer_pp_read_ptr != m_video_buffer ||
        m_video_buffer_read_ptr != m_video_buffer ||
        m_fifo_aux_read_ptr != m_fifo_aux_write_ptr)
    {
      ERROR_LOG_FMT(VIDEO, "Rollback snapshot: the video thread was not drained before a load");
      p.SetMeasureMode();
      return;
    }
    m_texture_reads = {};
    NoteGuestRead();  // The queued restore can flush draws and redisplay an XFB.
    p.DoArray(m_video_buffer, tail);
    // The restore is already queued at the start of the buffer, so a video thread that looks
    // between these two restores first, and then finds only a partial command.
    m_video_buffer_write_ptr = m_video_buffer + tail;
    m_video_buffer_seen_ptr = m_video_buffer + tail;
  }
  else
  {
    p.DoArray(m_video_buffer_pp_read_ptr, tail);
  }

  p.Do(m_sync_ticks);
  p.Do(m_syncing_suspended);
}

void FifoManager::PauseAndLock()
{
  SyncGPU(SyncGPUReason::Other);
  EmulatorState(false);

  if (!m_system.IsDualCoreMode() || m_use_deterministic_gpu_thread)
    return;

  m_gpu_mainloop.WaitYield(std::chrono::milliseconds(100), Host_YieldToUI);
}

void FifoManager::RestoreState(const bool was_running)
{
  if (was_running)
    EmulatorState(true);
}

void FifoManager::Init()
{
  if (!m_config_callback_id)
    m_config_callback_id = Config::AddConfigChangedCallback([this] { RefreshConfig(); });
  RefreshConfig();

  // Padded so that SIMD overreads in the vertex loader are safe
  m_video_buffer = static_cast<u8*>(Common::AllocateMemoryPages(FIFO_SIZE + 4));
  DropStreamActions();
  // BPInit starts with one untextured stage and a full write mask.
  m_texture_reads = {.enabled = 0, .active = 1, .indirect = false, .masked = false};
  ResetVideoBuffer();
  if (m_system.IsDualCoreMode())
    m_gpu_mainloop.Prepare();
  m_sync_ticks.store(0);
}

void FifoManager::Shutdown()
{
  if (m_gpu_mainloop.IsRunning())
    PanicAlertFmt("FIFO shutting down while active");

#ifdef ORCA_BRAWL_ONLINE
  m_rollback_session_determinism = false;
  BrawlOnlinePacing::Reset();
#endif
  DropStreamActions();
  Common::FreeMemoryPages(m_video_buffer, FIFO_SIZE + 4);
  m_video_buffer = nullptr;
  m_video_buffer_write_ptr = nullptr;
  m_video_buffer_pp_read_ptr = nullptr;
  m_video_buffer_read_ptr = nullptr;
  m_video_buffer_seen_ptr = nullptr;
  m_fifo_aux_write_ptr = nullptr;
  m_fifo_aux_read_ptr = nullptr;

  if (m_config_callback_id)
  {
    Config::RemoveConfigChangedCallback(*m_config_callback_id);
    m_config_callback_id = std::nullopt;
  }
}

// May be executed from any thread, even the graphics thread.
// Created to allow for self shutdown.
void FifoManager::ExitGpuLoop()
{
  auto& command_processor = m_system.GetCommandProcessor();
  auto& fifo = command_processor.GetFifo();

  // This should break the wait loop in CPU thread
  fifo.bFF_GPReadEnable.store(0, std::memory_order_relaxed);
  FlushGpu();

  // Terminate GPU thread loop
  m_emu_running_state.Set();
  m_gpu_mainloop.Stop(Common::BlockingLoop::StopMode::NonBlock);
}

void FifoManager::EmulatorState(bool running)
{
  m_emu_running_state.Set(running);
  if (running)
    m_gpu_mainloop.Wakeup();
  else
    m_gpu_mainloop.AllowSleep();
}

// Test only (Orca/VideoWait.h): what a SyncGPU waits for, by its reason (in SyncGPUReason order).
static constexpr Orca::VideoWait::Cause WAIT_CAUSE[] = {
    Orca::VideoWait::Cause::Other,  // Other
    Orca::VideoWait::Cause::Wrap,   // Wraparound
    Orca::VideoWait::Cause::Other,  // EFBPoke
    Orca::VideoWait::Cause::Other,  // PerfQuery
    Orca::VideoWait::Cause::Other,  // BBox
    Orca::VideoWait::Cause::Other,  // Swap
    Orca::VideoWait::Cause::Reset,  // AuxSpace
    Orca::VideoWait::Cause::Reset,  // FifoReset
};
static_assert(std::size(WAIT_CAUSE) == static_cast<std::size_t>(SyncGPUReason::FifoReset) + 1);

void FifoManager::SyncGPU(SyncGPUReason reason, bool may_move_read_ptr)
{
  if (m_use_deterministic_gpu_thread)
  {
    {
      const Common::PictureGap::Scope gap(Common::PictureGap::Work::GpuWait);
      const Rollback::Diag::PassScope pass(Rollback::Diag::PassWork::GpuWait);
      const Orca::VideoWait::Scope wait(WAIT_CAUSE[static_cast<std::size_t>(reason)]);
      m_gpu_mainloop.Wait();
    }
    if (!m_gpu_mainloop.IsRunning())
      return;

    // Opportunistically reset FIFOs so we don't wrap around.
    if (may_move_read_ptr && m_fifo_aux_write_ptr != m_fifo_aux_read_ptr)
    {
      PanicAlertFmt("Aux FIFO not synced ({}, {})", fmt::ptr(m_fifo_aux_write_ptr),
                    fmt::ptr(m_fifo_aux_read_ptr));
    }

    memmove(m_fifo_aux_data, m_fifo_aux_read_ptr, m_fifo_aux_write_ptr - m_fifo_aux_read_ptr);
    m_fifo_aux_write_ptr -= (m_fifo_aux_read_ptr - m_fifo_aux_data);
    m_fifo_aux_read_ptr = m_fifo_aux_data;

    if (may_move_read_ptr)
    {
      u8* write_ptr = m_video_buffer_write_ptr;

      // A paused video thread can lose undecoded state writes in the compaction. Don't rely
      // on them to rule out a texture read, or on a dropped token to flush a pending draw.
      if (m_video_buffer_read_ptr != m_video_buffer_pp_read_ptr)
      {
        m_texture_reads = {};
        NoteGuestRead();
      }
      // what's left over in the buffer
      size_t size = write_ptr - m_video_buffer_pp_read_ptr;

      RebaseStreamActions(m_video_buffer_pp_read_ptr, m_video_buffer_pp_read_ptr - m_video_buffer,
                          m_video_buffer);
      memmove(m_video_buffer, m_video_buffer_pp_read_ptr, size);
      // This change always decreases the pointers.  We write seen_ptr
      // after write_ptr here, and read it before in RunGpuLoop, so
      // 'write_ptr > seen_ptr' there cannot become spuriously true.
      m_video_buffer_write_ptr = write_ptr = m_video_buffer + size;
      m_video_buffer_pp_read_ptr = m_video_buffer;
      m_video_buffer_read_ptr = m_video_buffer;
      m_video_buffer_seen_ptr = write_ptr;
    }
  }
}

void FifoManager::PushFifoAuxBuffer(const void* ptr, size_t size)
{
  if (size > (size_t)(m_fifo_aux_data + FIFO_SIZE - m_fifo_aux_write_ptr))
  {
    SyncGPU(SyncGPUReason::AuxSpace, /* may_move_read_ptr */ false);
    if (!m_gpu_mainloop.IsRunning())
    {
      // GPU is shutting down
      return;
    }
    if (size > (size_t)(m_fifo_aux_data + FIFO_SIZE - m_fifo_aux_write_ptr))
    {
      // That will sync us up to the last 32 bytes, so this short region
      // of FIFO would have to point to a 2MB display list or something.
      PanicAlertFmt("Absurdly large aux buffer");
      return;
    }
  }
  memcpy(m_fifo_aux_write_ptr, ptr, size);
  m_fifo_aux_write_ptr += size;
}

void* FifoManager::PopFifoAuxBuffer(size_t size)
{
  void* ret = m_fifo_aux_read_ptr;
  m_fifo_aux_read_ptr += size;
  return ret;
}

// Description: RunGpuLoop() sends data through this function.
void FifoManager::ReadDataFromFifo(u32 read_ptr)
{
  if (GPFifo::GATHER_PIPE_SIZE >
      static_cast<size_t>(m_video_buffer + FIFO_SIZE - m_video_buffer_write_ptr))
  {
    const size_t existing_len = m_video_buffer_write_ptr - m_video_buffer_read_ptr;
    if (GPFifo::GATHER_PIPE_SIZE > static_cast<size_t>(FIFO_SIZE - existing_len))
    {
      PanicAlertFmt("FIFO out of bounds (existing {} + new {} > {})", existing_len,
                    GPFifo::GATHER_PIPE_SIZE, FIFO_SIZE);
      return;
    }
    memmove(m_video_buffer, m_video_buffer_read_ptr, existing_len);
    m_video_buffer_write_ptr = m_video_buffer + existing_len;
    m_video_buffer_read_ptr = m_video_buffer;
  }
  // Copy new video instructions to m_video_buffer for future use in rendering the new picture
  auto& memory = m_system.GetMemory();
  memory.CopyFromEmu(m_video_buffer_write_ptr, read_ptr, GPFifo::GATHER_PIPE_SIZE);
  m_video_buffer_write_ptr += GPFifo::GATHER_PIPE_SIZE;
}

// The deterministic_gpu_thread version.
void FifoManager::ReadDataFromFifoOnCPU(u32 read_ptr)
{
  u8* write_ptr = m_video_buffer_write_ptr;
  if (GPFifo::GATHER_PIPE_SIZE > static_cast<size_t>(m_video_buffer + FIFO_SIZE - write_ptr))
  {
    // We can't wrap around while the GPU is working on the data.
    // This should be very rare due to the reset in SyncGPU.
    SyncGPU(SyncGPUReason::Wraparound);
    if (!m_gpu_mainloop.IsRunning())
    {
      // GPU is shutting down, so the next asserts may fail
      return;
    }

    if (m_video_buffer_pp_read_ptr != m_video_buffer_read_ptr)
    {
      PanicAlertFmt("Desynced read pointers");
      return;
    }
    write_ptr = m_video_buffer_write_ptr;
    const size_t existing_len = write_ptr - m_video_buffer_pp_read_ptr;
    if (GPFifo::GATHER_PIPE_SIZE > static_cast<size_t>(FIFO_SIZE - existing_len))
    {
      PanicAlertFmt("FIFO out of bounds (existing {} + new {} > {})", existing_len,
                    GPFifo::GATHER_PIPE_SIZE, FIFO_SIZE);
      return;
    }
  }
  auto& memory = m_system.GetMemory();
  memory.CopyFromEmu(m_video_buffer_write_ptr, read_ptr, GPFifo::GATHER_PIPE_SIZE);
  u8* const commands = m_video_buffer_pp_read_ptr;
  m_video_buffer_pp_read_ptr = OpcodeDecoder::RunFifo<true>(
      DataReader(commands, write_ptr + GPFifo::GATHER_PIPE_SIZE), nullptr,
      m_read_wait_mode == Orca::ReadWaitMode::Narrow ? this : nullptr);
  if (m_xfb_copy_pending)
  {
    // The time goes in front of the copy, the count behind it. The video thread cannot see the
    // data the copy is in yet, so it is at `commands` at most.
    m_xfb_copy_pending = false;
    const u64 ticks = m_next_field_ticks;
    const TimePoint due = m_system.GetCoreTiming().GetTargetHostTime(static_cast<s64>(ticks));
    QueueStreamAction(commands, [ticks, due] {
      if (g_presenter)
        g_presenter->SetNextSwapEstimatedTime(ticks, due);
    });
    QueueSwap([] {});
  }
  if (m_sync_point_pending)
  {
    // Right after the command, before the video thread can see the data it is in.
    m_sync_point_pending = false;
    const u64 point = ++m_sync_points_queued;
    QueueAtStreamPosition([this, point] {
      PublishStreamCounter(m_sync_points_done, point);
#ifdef ORCA_BRAWL_ONLINE
      // The token has finished reading guest data. Release the CPU before the present hold.
      if (m_system.GetCoreTiming().InPacedSession() && g_presenter)
        g_presenter->PresentPending(true);
#endif
    });
  }
  // This would have to be locked if the GPU thread didn't spin.
  m_video_buffer_write_ptr = write_ptr + GPFifo::GATHER_PIPE_SIZE;
}

void FifoManager::ResetVideoBuffer()
{
  RebaseStreamActions(m_video_buffer + FIFO_SIZE + 1, 0, m_video_buffer);
  m_video_buffer_read_ptr = m_video_buffer;
  m_video_buffer_write_ptr = m_video_buffer;
  m_video_buffer_seen_ptr = m_video_buffer;
  m_video_buffer_pp_read_ptr = m_video_buffer;
  m_fifo_aux_write_ptr = m_fifo_aux_data;
  m_fifo_aux_read_ptr = m_fifo_aux_data;
}

// Description: Main FIFO update loop
// Purpose: Keep the Core HW updated about the CPU-GPU distance
void FifoManager::RunGpuLoop()
{
  m_gpu_mainloop.Run(
      [this] {
        // Run events from the CPU thread.
        AsyncRequests::GetInstance()->PullEvents();
        if (g_presenter)
          g_presenter->PresentPending();

        // Do nothing while paused
        if (!m_emu_running_state.IsSet())
          return;

        if (m_use_deterministic_gpu_thread)
        {
          // All the fifo/CP stuff is on the CPU.  We just need to run the opcode decoder.
          u8* seen_ptr = m_video_buffer_seen_ptr;
          u8* write_ptr = m_video_buffer_write_ptr;
          // See comment in SyncGPU
          if (write_ptr > seen_ptr)
          {
            const Rollback::Diag::PassScope busy(Rollback::Diag::PassWork::VideoBusy);
            // Stop at each stream action: what it changes applies from that command on. The
            // write pointer is read before the actions, so every action queued before the data
            // up to it is seen here.
            for (;;)
            {
              u8* const next = RunReachedStreamActions();
              // A single batch can contain seconds of presents and PNG readbacks. After
              // ExitGpuLoop, skip the remaining commands even if there's no next action.
              // Shutdown drops the queued actions. Pausing keeps the loop running.
              if (!m_gpu_mainloop.IsRunning())
                return;
              if (!next || next >= write_ptr)
                break;
              SetVideoPhase(VideoPhase::Decoding);
              m_video_buffer_read_ptr =
                  OpcodeDecoder::RunFifo(DataReader(m_video_buffer_read_ptr, next), nullptr);
              m_video_decoded_ptr.store(m_video_buffer_read_ptr, std::memory_order_relaxed);
              if (m_video_buffer_read_ptr < next)
              {
                // The action sits inside a command: the preprocessor and the decoder split the
                // stream differently. Waiting for the decoder to reach it would stall both
                // threads for good, so run it here, a partial command early. Only the picture
                // can differ.
                if (!m_reported_split_action)
                {
                  m_reported_split_action = true;
                  ERROR_LOG_FMT(VIDEO,
                                "Next-gen dual core: a stream action at +{} lies inside a command "
                                "at +{} (write +{}); run early",
                                next - m_video_buffer, m_video_buffer_read_ptr - m_video_buffer,
                                write_ptr - m_video_buffer);
                }
                RunReachedStreamActions(next);
              }
            }
            SetVideoPhase(VideoPhase::Decoding);
            m_video_buffer_read_ptr =
                OpcodeDecoder::RunFifo(DataReader(m_video_buffer_read_ptr, write_ptr), nullptr);
            m_video_decoded_ptr.store(m_video_buffer_read_ptr, std::memory_order_relaxed);
            m_video_buffer_seen_ptr = write_ptr;
          }
          RunReachedStreamActions();
          SetVideoPhase(VideoPhase::Idle);
          // Sleep once caught up (Orca::GpuIdleSleep): the loop still runs this once more first,
          // and any wakeup in between keeps it awake.
          if (m_gpu_idle_sleep)
            m_gpu_mainloop.AllowSleep();
        }
        else
        {
          auto& command_processor = m_system.GetCommandProcessor();
          auto& fifo = command_processor.GetFifo();
          command_processor.SetCPStatusFromGPU();

          // check if we are able to run this buffer
          while (!command_processor.IsInterruptWaiting() &&
                 fifo.bFF_GPReadEnable.load(std::memory_order_relaxed) &&
                 fifo.CPReadWriteDistance.load(std::memory_order_relaxed) &&
                 !AtBreakpoint(m_system))
          {
            if (m_config_sync_gpu && m_sync_ticks.load() < m_config_sync_gpu_min_distance)
              break;

            u32 cyclesExecuted = 0;
            u32 readPtr = fifo.CPReadPointer.load(std::memory_order_relaxed);
            ReadDataFromFifo(readPtr);

            if (readPtr == fifo.CPEnd.load(std::memory_order_relaxed))
              readPtr = fifo.CPBase.load(std::memory_order_relaxed);
            else
              readPtr += GPFifo::GATHER_PIPE_SIZE;

            const s32 distance =
                static_cast<s32>(fifo.CPReadWriteDistance.load(std::memory_order_relaxed)) -
                GPFifo::GATHER_PIPE_SIZE;
            ASSERT_MSG(COMMANDPROCESSOR, distance >= 0,
                       "Negative fifo.CPReadWriteDistance = {} in FIFO Loop !\nThat can produce "
                       "instability in the game. Please report it.",
                       distance);

            u8* write_ptr = m_video_buffer_write_ptr;
            m_video_buffer_read_ptr = OpcodeDecoder::RunFifo(
                DataReader(m_video_buffer_read_ptr, write_ptr), &cyclesExecuted);

            fifo.CPReadPointer.store(readPtr, std::memory_order_relaxed);
            fifo.CPReadWriteDistance.fetch_sub(GPFifo::GATHER_PIPE_SIZE, std::memory_order_seq_cst);
            if ((write_ptr - m_video_buffer_read_ptr) == 0)
            {
              fifo.SafeCPReadPointer.store(fifo.CPReadPointer.load(std::memory_order_relaxed),
                                           std::memory_order_relaxed);
            }

            command_processor.SetCPStatusFromGPU();

            if (m_config_sync_gpu)
            {
              cyclesExecuted = (int)(cyclesExecuted / m_config_sync_gpu_overclock);
              int old = m_sync_ticks.fetch_sub(cyclesExecuted);
              if (old >= m_config_sync_gpu_max_distance &&
                  old - (int)cyclesExecuted < m_config_sync_gpu_max_distance)
              {
                m_sync_wakeup_event.Set();
              }
            }

            // This call is pretty important in DualCore mode and must be called in the FIFO Loop.
            // If we don't, s_swapRequested or s_efbAccessRequested won't be set to false
            // leading the CPU thread to wait in Video_OutputXFB or Video_AccessEFB thus slowing
            // things down.
            AsyncRequests::GetInstance()->PullEvents();
          }

          // fast skip remaining GPU time if fifo is empty
          if (m_sync_ticks.load() > 0)
          {
            int old = m_sync_ticks.exchange(0);
            if (old >= m_config_sync_gpu_max_distance)
              m_sync_wakeup_event.Set();
          }

          // The fifo is empty and it's unlikely we will get any more work in the near future.
          // Make sure VertexManager finishes drawing any primitives it has stored in it's buffer.
          g_vertex_manager->Flush();
          g_framebuffer_manager->RefreshPeekCache();
        }
      },
      // Often enough to show a pending frame on time. Chosen once, when the video thread starts,
      // which can be before next-gen dual core is known; a video thread that sleeps when idle
      // must never hold a pending frame for 100 ms.
      (m_dualcore_ng || Orca::GetGpuIdlePolicy().short_timeout) ? 1 : 100);
}

void FifoManager::QueueAtStreamPosition(Common::MoveOnlyFunction<void()> action)
{
  QueueStreamAction(m_video_buffer_pp_read_ptr, std::move(action));
}

void FifoManager::QueueStreamAction(u8* position, Common::MoveOnlyFunction<void()> action)
{
  {
    std::lock_guard lock(m_stream_actions_lock);
    m_stream_actions.push_back({position, std::move(action)});
    m_stream_action_count.store(m_stream_actions.size(), std::memory_order_release);
  }
  m_gpu_mainloop.Wakeup();
}

u8* FifoManager::RunReachedStreamActions(const u8* reached)
{
  while (m_stream_action_count.load(std::memory_order_acquire) != 0 && m_gpu_mainloop.IsRunning())
  {
    Common::MoveOnlyFunction<void()> action;
    {
      std::lock_guard lock(m_stream_actions_lock);
      if (m_stream_actions.empty())
        return nullptr;
      // Read here, not once before the loop: SyncGPU may have moved the buffer since, and a stale
      // pointer would run actions queued after that before the commands ahead of them.
      if (m_stream_actions.front().position > (reached ? reached : m_video_buffer_read_ptr))
        return m_stream_actions.front().position;
      if (reached == nullptr && m_stream_actions.front().position < m_video_buffer_read_ptr &&
          !m_reported_passed_action)
      {
        m_reported_passed_action = true;
        ERROR_LOG_FMT(VIDEO,
                      "Next-gen dual core: a stream action at +{} was passed, the decoder is at "
                      "+{}",
                      m_stream_actions.front().position - m_video_buffer,
                      m_video_buffer_read_ptr - m_video_buffer);
      }
      action = std::move(m_stream_actions.front().action);
      m_stream_actions.pop_front();
      m_stream_action_count.store(m_stream_actions.size(), std::memory_order_release);
    }
    SetVideoPhase(VideoPhase::Action);
    action();
  }
  return nullptr;
}

void FifoManager::SetVideoPhase(VideoPhase phase)
{
  if (m_video_phase.load(std::memory_order_relaxed) == phase)
    return;
  m_video_phase.store(phase, std::memory_order_relaxed);
  m_video_phase_since_us.store(std::chrono::duration_cast<std::chrono::microseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count(),
                               std::memory_order_relaxed);
}

void FifoManager::RebaseStreamActions(const u8* from, std::ptrdiff_t shift, u8* to)
{
  std::lock_guard lock(m_stream_actions_lock);
  for (StreamAction& queued : m_stream_actions)
    queued.position = queued.position >= from ? queued.position - shift : to;
}

void FifoManager::DropStreamActions()
{
  {
    std::lock_guard lock(m_stream_actions_lock);
    m_stream_actions.clear();
    m_stream_action_count.store(0, std::memory_order_release);
  }
  ResetStreamCounters();
}

u64 FifoManager::QueueSwap(Common::MoveOnlyFunction<void()> present)
{
  const u64 swap = ++m_swaps_queued;
  QueueAtStreamPosition([this, swap, present = std::move(present)]() mutable {
    present();
    PublishStreamCounter(m_swaps_done, swap);
  });
  return swap;
}

void FifoManager::WaitForSwap(u64 swap)
{
  WaitForStreamCounter(m_swaps_done, swap, "present");
}

void FifoManager::NotePreprocessedXFBCopy()
{
#ifdef ORCA_BRAWL_ONLINE
  // Brawl Online queues its own schedule and may show the picture at a later token.
  if (m_system.GetCoreTiming().InPacedSession())
    return;
#endif
  // Re-run frames are not shown.
  if (m_dualcore_ng && g_ActiveConfig.bImmediateXFB && !VideoCommon_CPUSkipsRender())
    m_xfb_copy_pending = true;
}

void FifoManager::SetDualCoreNGForTest(bool on)
{
  SetDualCoreNGForTest(on, Orca::ReadWaitMode::On);
}

void FifoManager::SetDualCoreNGForTest(bool on, Orca::ReadWaitMode mode)
{
  m_dualcore_ng = on && m_use_deterministic_gpu_thread;
  m_read_wait_mode = m_dualcore_ng ? mode : Orca::ReadWaitMode::Off;
}

#ifdef ORCA_BRAWL_ONLINE
bool FifoManager::WaitsForSyncPoints() const
{
  return m_read_wait_mode != Orca::ReadWaitMode::Off;
}
#endif

void FifoManager::NotePreprocessedBP(u8 reg, u32 value)
{
  // A partial write can retain old bits. Assume any affected stage might sample until an
  // unmasked write proves otherwise. A mask written over a mask can only clear more bits.
  auto& tex = m_texture_reads;
  if (reg == BPMEM_BP_MASK)
  {
    tex.masked |= value != 0xffffff;
    return;
  }
  const bool masked = tex.masked;
  tex.masked = false;
  if (reg == BPMEM_GENMODE)
  {
    const GenMode mode{.hex = value};
    tex.indirect = masked || mode.numindstages != 0;
    tex.active = masked ? 0xffff : (1u << (mode.numtevstages + 1)) - 1;
  }
  else if (reg >= BPMEM_TREF && reg < BPMEM_TREF + 8)
  {
    const TwoTevStageOrders orders{.hex = value};
    const u32 pair = masked ? 3 : orders.getEnable(0) | (orders.getEnable(1) << 1);
    const u32 shift = 2 * (reg - BPMEM_TREF);
    tex.enabled = (tex.enabled & ~(3u << shift)) | (pair << shift);
  }
  else if ((reg == BPMEM_LOADTLUT1 && (masked || BPU_LoadTlutInfo{.hex = value}.tmem_line_count)) ||
           (reg == BPMEM_PRELOAD_MODE && (masked || BPU_PreloadTileInfo{.hex = value}.count)))
  {
    // Even hidden re-runs update TMEM. An unmasked zero preload is just GX_TexModeSync.
    NoteGuestRead();
  }
  else if (reg == BPMEM_TRIGGER_EFB_COPY &&
           (masked || UPE_Copy{.Hex = value}.copy_to_xfb || !VideoCommon_CPUSkipsRender()))
  {
    // Next-gen copies don't write RAM, but the cache hashes the destination and Immediate
    // XFB can fetch it. Even a hidden XFB runs OnFrameEnd, which can rehash older copies.
    NoteGuestRead();
  }
}

void FifoManager::NotePreprocessedDraw(bool indexed)
{
  // VertexManagerBase::UsedTextures runs at flush, possibly at the token itself. A direct
  // draw can still sample RAM, even without any texture-register writes in this interval.
  if (!m_guest_read_pending &&
      (indexed || m_texture_reads.indirect || (m_texture_reads.active & m_texture_reads.enabled)) &&
      !VideoCommon_CPUSkipsRender())
    NoteGuestRead();
}

void FifoManager::NotePreprocessedSyncPoint()
{
  if (m_read_wait_mode == Orca::ReadWaitMode::Off)
    return;

  // Keep the stream action even for clean tokens: it releases paced presents. Only advance
  // the CPU's wait target for a token covering new reads. A clean token must never erase a
  // still-outstanding target, including when the PE coalesces several events.
  m_sync_point_pending = true;
  if (m_read_wait_mode == Orca::ReadWaitMode::On || m_guest_read_pending)
    m_read_wait_target = m_sync_points_queued + 1;
  m_guest_read_pending = false;
}

void FifoManager::WaitForSyncPoints()
{
  WaitForStreamCounter(m_sync_points_done, m_read_wait_target, "draw done");
}

void FifoManager::PublishStreamCounter(std::atomic<u64>& counter, u64 value)
{
  {
    std::lock_guard lock(m_stream_counter_lock);
    counter.store(value, std::memory_order_release);
  }
  m_stream_counter_cv.notify_all();
}

void FifoManager::WaitForStreamCounter(const std::atomic<u64>& counter, u64 target,
                                       const char* what)
{
  const u64 done = counter.load(std::memory_order_acquire);
  if (done >= target)
  {
    if (Orca::VideoWait::On() && m_dualcore_ng && &counter == &m_sync_points_done)
      Orca::VideoWait::ReadWaitSkipped(m_read_wait_mode == Orca::ReadWaitMode::Off ||
                                       done < m_sync_points_queued);
    return;
  }
  m_gpu_mainloop.Wakeup();
  const Rollback::Diag::PassScope pass(Rollback::Diag::PassWork::GpuWait);
  const Orca::VideoWait::Scope wait(&counter == &m_sync_points_done ?
                                        Orca::VideoWait::Cause::ReadWait :
                                        Orca::VideoWait::Cause::Other);
  // A stall is logged after 2 s and again every 10 s, with where each thread is. Only a test rig
  // gives up (ORCA_DUALCORE_STALL_GIVEUP=1): the CPU thread would then run on before the video
  // thread is done, so the rig fails the run rather than counting it.
  constexpr auto REPORT_AFTER = std::chrono::seconds(2);
  constexpr auto REPORT_EVERY = std::chrono::seconds(10);
  const auto start = std::chrono::steady_clock::now();
  auto next_report = start + REPORT_AFTER;
  std::unique_lock lock(m_stream_counter_lock);
  // Checked again now and then: a video thread that stops (shutdown, pause) never gets there.
  while (counter.load(std::memory_order_acquire) < target && m_gpu_mainloop.IsRunning() &&
         m_emu_running_state.IsSet())
  {
    m_stream_counter_cv.wait_for(lock, std::chrono::milliseconds(2));
    const auto now = std::chrono::steady_clock::now();
    if (now < next_report)
      continue;
    const double waited_ms = std::chrono::duration<double, std::milli>(now - start).count();
    const bool give_up = m_dualcore_stall_give_up && next_report > start + REPORT_AFTER;
    next_report = now + REPORT_EVERY;
    lock.unlock();
    ReportStreamStall(counter, target, what, waited_ms);
    m_gpu_mainloop.Wakeup();
    if (give_up)
    {
      ++m_stream_stalls;
      ERROR_LOG_FMT(VIDEO,
                    "Next-gen dual core: gave up waiting for the {} after {:.0f} ms ({} so far); "
                    "this run does not count",
                    what, waited_ms, m_stream_stalls);
      return;
    }
    lock.lock();
  }
}

void FifoManager::ReportStreamStall(const std::atomic<u64>& counter, u64 target, const char* what,
                                    double waited_ms)
{
  static constexpr const char* PHASES[] = {"idle", "decoding", "in a stream action"};
  const auto offset = [this](const u8* ptr) -> s64 {
    return ptr != nullptr ? static_cast<s64>(ptr - m_video_buffer) : -1;
  };
  s64 next_action = -1;
  size_t actions;
  {
    std::lock_guard lock(m_stream_actions_lock);
    actions = m_stream_actions.size();
    if (!m_stream_actions.empty())
      next_action = offset(m_stream_actions.front().position);
  }
  const s64 now_us = std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
  const VideoPhase phase = m_video_phase.load(std::memory_order_relaxed);
  // The start of the command the decoder stopped at.
  std::string command;
  const u8* const write_ptr = m_video_buffer_write_ptr.load();
  if (const u8* ptr = m_video_decoded_ptr.load(std::memory_order_relaxed); ptr != nullptr)
  {
    for (int i = 0; i < 16 && ptr + i < write_ptr; ++i)
      command += fmt::format("{:02x}", ptr[i]);
  }
  ERROR_LOG_FMT(VIDEO,
                "Next-gen dual core: the {} wait has waited {:.0f} ms: reached {} of {} (presents "
                "{}/{}, draw dones {}/{}); video thread {} for {} ms, decoded +{}, seen +{}; CPU "
                "preprocessed +{}, wrote +{}; {} stream actions, next at +{}; loop {}; aux unread {}; command {}",
                what, waited_ms, counter.load(std::memory_order_acquire), target,
                m_swaps_done.load(std::memory_order_acquire), m_swaps_queued,
                m_sync_points_done.load(std::memory_order_acquire), m_sync_points_queued,
                PHASES[static_cast<int>(phase)],
                (now_us - m_video_phase_since_us.load(std::memory_order_relaxed)) / 1000,
                offset(m_video_decoded_ptr.load(std::memory_order_relaxed)),
                offset(m_video_buffer_seen_ptr.load()), offset(m_video_buffer_pp_read_ptr),
                offset(m_video_buffer_write_ptr.load()), actions, next_action,
                m_gpu_mainloop.IsRunning() ? "running" : "stopped",
                m_fifo_aux_write_ptr - m_fifo_aux_read_ptr, command);
}

void FifoManager::ResetStreamCounters()
{
  std::lock_guard lock(m_stream_counter_lock);
  m_swaps_done.store(m_swaps_queued, std::memory_order_release);
  m_sync_points_done.store(m_sync_points_queued, std::memory_order_release);
  m_sync_point_pending = false;
  m_read_wait_target = m_sync_points_queued;
  m_guest_read_pending = false;
  m_texture_reads = {};
  m_xfb_copy_pending = false;
}

void FifoManager::FlushGpu()
{
  if (!m_system.IsDualCoreMode() || m_use_deterministic_gpu_thread)
    return;

  const Common::PictureGap::Scope gap(Common::PictureGap::Work::GpuWait);
  const Rollback::Diag::PassScope pass(Rollback::Diag::PassWork::GpuWait);
  const Orca::VideoWait::Scope wait(Orca::VideoWait::Cause::Other);
  m_gpu_mainloop.Wait();
}

void FifoManager::GpuMaySleep()
{
  m_gpu_mainloop.AllowSleep();
}

void FifoManager::WakeGpuThread()
{
  if (m_system.IsDualCoreMode())
    m_gpu_mainloop.Wakeup();
}

bool AtBreakpoint(Core::System& system)
{
  auto& command_processor = system.GetCommandProcessor();
  const auto& fifo = command_processor.GetFifo();
  return fifo.bFF_BPEnable.load(std::memory_order_relaxed) &&
         (fifo.CPReadPointer.load(std::memory_order_relaxed) ==
          fifo.CPBreakpoint.load(std::memory_order_relaxed));
}

void FifoManager::RunGpu()
{
  const bool is_dual_core = m_system.IsDualCoreMode();

  // wake up GPU thread
  if (is_dual_core && !m_use_deterministic_gpu_thread)
  {
    m_gpu_mainloop.Wakeup();
  }

  // if the sync GPU callback is suspended, wake it up.
  if (!is_dual_core || m_use_deterministic_gpu_thread || m_config_sync_gpu)
  {
    if (m_syncing_suspended)
    {
      m_syncing_suspended = false;
      m_system.GetCoreTiming().ScheduleEvent(GPU_TIME_SLOT_SIZE, m_event_sync_gpu,
                                             GPU_TIME_SLOT_SIZE);
    }
  }
}

int FifoManager::RunGpuOnCpu(int ticks)
{
  auto& command_processor = m_system.GetCommandProcessor();
  auto& fifo = command_processor.GetFifo();
  bool reset_simd_state = false;
  int available_ticks = int(ticks * m_config_sync_gpu_overclock) + m_sync_ticks.load();
  while (fifo.bFF_GPReadEnable.load(std::memory_order_relaxed) &&
         fifo.CPReadWriteDistance.load(std::memory_order_relaxed) && !AtBreakpoint(m_system) &&
         available_ticks >= 0)
  {
    if (m_use_deterministic_gpu_thread)
    {
      ReadDataFromFifoOnCPU(fifo.CPReadPointer.load(std::memory_order_relaxed));
      m_gpu_mainloop.Wakeup();
    }
    else
    {
      if (!reset_simd_state)
      {
        Common::FPU::SaveSIMDState();
        Common::FPU::LoadDefaultSIMDState();
        reset_simd_state = true;
      }
      ReadDataFromFifo(fifo.CPReadPointer.load(std::memory_order_relaxed));
      u32 cycles = 0;
      m_video_buffer_read_ptr = OpcodeDecoder::RunFifo(
          DataReader(m_video_buffer_read_ptr, m_video_buffer_write_ptr), &cycles);
      available_ticks -= cycles;
    }

    if (fifo.CPReadPointer.load(std::memory_order_relaxed) ==
        fifo.CPEnd.load(std::memory_order_relaxed))
    {
      fifo.CPReadPointer.store(fifo.CPBase.load(std::memory_order_relaxed),
                               std::memory_order_relaxed);
    }
    else
    {
      fifo.CPReadPointer.fetch_add(GPFifo::GATHER_PIPE_SIZE, std::memory_order_relaxed);
    }

    fifo.CPReadWriteDistance.fetch_sub(GPFifo::GATHER_PIPE_SIZE, std::memory_order_relaxed);
  }

  command_processor.SetCPStatusFromGPU();

  if (reset_simd_state)
  {
    Common::FPU::LoadSIMDState();
  }

  // Discard all available ticks as there is nothing to do any more.
  m_sync_ticks.store(std::min(available_ticks, 0));

  // If the GPU is idle, drop the handler.
  if (available_ticks >= 0)
    return -1;

  // Always wait at least for GPU_TIME_SLOT_SIZE cycles.
  return -available_ticks + GPU_TIME_SLOT_SIZE;
}

void FifoManager::UpdateWantDeterminism(bool want)
{
  // We are paused (or not running at all yet), so
  // it should be safe to change this.
  m_want_determinism = want;
  bool gpu_thread = false;
  switch (Config::GetGPUDeterminismMode())
  {
  case Config::GPUDeterminismMode::Auto:
    gpu_thread = want || m_rollback_session_determinism;
    break;
  case Config::GPUDeterminismMode::Disabled:
    gpu_thread = false;
    break;
  case Config::GPUDeterminismMode::FakeCompletion:
    gpu_thread = true;
    break;
  }

  gpu_thread = gpu_thread && m_system.IsDualCoreMode();
  m_dualcore_ng = gpu_thread && Orca::SessionDualCoreNG();
  m_read_wait_mode = m_dualcore_ng ? Orca::DualCoreReadWait() : Orca::ReadWaitMode::Off;
  m_dualcore_stall_give_up = m_dualcore_ng && Orca::DualCoreStallGiveUp();
  m_gpu_idle_sleep = m_dualcore_ng && Orca::GpuIdleSleep();

  if (m_use_deterministic_gpu_thread != gpu_thread)
  {
    m_use_deterministic_gpu_thread = gpu_thread;
    if (gpu_thread)
    {
      // These haven't been updated in non-deterministic mode.
      m_video_buffer_seen_ptr = m_video_buffer_pp_read_ptr = m_video_buffer_read_ptr;
      CopyPreprocessCPStateFromMain();
      // Parked here, so the CPU can seed its texture-use flags from the same state.
      m_texture_reads = {.masked = false};
      NotePreprocessedBP(BPMEM_GENMODE, bpmem.genMode.hex);
      for (u8 i = 0; i < 8; ++i)
        NotePreprocessedBP(BPMEM_TREF + i, bpmem.tevorders[i].hex);
      m_texture_reads.masked = bpmem.bpMask != 0xffffff;
      VertexLoaderManager::MarkAllDirty();
    }
  }
}

/* This function checks the emulated CPU - GPU distance and may wake up the GPU,
 * or block the CPU if required. It should be called by the CPU thread regularly.
 * @ticks The gone emulated CPU time.
 * @return A good time to call WaitForGpuThread() next.
 */
int FifoManager::WaitForGpuThread(int ticks)
{
  int old = m_sync_ticks.fetch_add(ticks);
  int now = old + ticks;

  // GPU is idle, so stop polling.
  if (old >= 0 && m_gpu_mainloop.IsDone())
    return -1;

  // Wakeup GPU
  if (old < m_config_sync_gpu_min_distance && now >= m_config_sync_gpu_min_distance)
    RunGpu();

  // If the GPU is still sleeping, wait for a longer time
  if (now < m_config_sync_gpu_min_distance)
    return GPU_TIME_SLOT_SIZE + m_config_sync_gpu_min_distance - now;

  // Wait for GPU
  if (now >= m_config_sync_gpu_max_distance)
  {
    const Common::PictureGap::Scope gap(Common::PictureGap::Work::GpuWait);
    const Rollback::Diag::PassScope pass(Rollback::Diag::PassWork::GpuWait);
    const Orca::VideoWait::Scope wait(Orca::VideoWait::Cause::Other);
    m_sync_wakeup_event.Wait();
  }

  return GPU_TIME_SLOT_SIZE;
}

void FifoManager::SyncGPUCallback(Core::System& system, u64 ticks, s64 cyclesLate)
{
  ticks += cyclesLate;
  int next = -1;

  auto& fifo = system.GetFifo();
  if (!system.IsDualCoreMode() || fifo.m_use_deterministic_gpu_thread)
  {
    next = fifo.RunGpuOnCpu(int(ticks));
  }
  else if (fifo.m_config_sync_gpu)
  {
    next = fifo.WaitForGpuThread(int(ticks));
  }

  fifo.m_syncing_suspended = next < 0;
  if (!fifo.m_syncing_suspended)
    system.GetCoreTiming().ScheduleEvent(next, fifo.m_event_sync_gpu, next);
}

void FifoManager::SyncGPUForRegisterAccess()
{
  // In deterministic mode every register the game can read is CPU-thread state, so waiting for the
  // video thread here only compacts the buffers. Next-gen dual core skips the wait.
  if (!m_dualcore_ng)
    SyncGPU(SyncGPUReason::Other);

  if (!m_system.IsDualCoreMode() || m_use_deterministic_gpu_thread)
    RunGpuOnCpu(GPU_TIME_SLOT_SIZE);
  else if (m_config_sync_gpu)
    WaitForGpuThread(GPU_TIME_SLOT_SIZE);
}

#ifdef ORCA_BRAWL_ONLINE
// Ported from Brawl Online (FifoManager::SetRollbackSessionDeterminism). The video thread is
// drained and parked before the mode flips, as UpdateWantDeterminism expects ("we are paused").
void FifoManager::SetRollbackSessionDeterminism(bool active)
{
  if (m_rollback_session_determinism == active)
    return;
  SyncGPU(SyncGPUReason::Other);
  FlushGpu();
  const bool was_running = m_emu_running_state.IsSet();
  EmulatorState(false);
  if (m_system.IsDualCoreMode())
    m_gpu_mainloop.Wait();
  BrawlOnlinePacing::Reset();
  m_rollback_session_determinism = active;
  UpdateWantDeterminism(m_want_determinism);
  if (was_running)
    EmulatorState(true);
}
#endif

// Ported from Brawl Online (FifoManager::RunGpuAtLoopTop).
void FifoManager::RunGpuAtFrameBoundary()
{
  if (m_system.IsDualCoreMode() && !m_use_deterministic_gpu_thread)
    return;
  // Single core: everything sent so far, past the usual tick budget.
  if (!m_system.IsDualCoreMode())
    m_sync_ticks.store(std::max(m_sync_ticks.load(), 0));
  const int next = RunGpuOnCpu(m_system.IsDualCoreMode() ? GPU_TIME_SLOT_SIZE : 1 << 24);
  if (next >= 0 && m_syncing_suspended)
  {
    m_syncing_suspended = false;
    m_system.GetCoreTiming().ScheduleEvent(next, m_event_sync_gpu, next);
  }
}

// Initialize GPU - CPU thread syncing, this gives us a deterministic way to start the GPU thread.
void FifoManager::Prepare()
{
  m_event_sync_gpu = m_system.GetCoreTiming().RegisterEvent("SyncGPUCallback", SyncGPUCallback);
  m_syncing_suspended = true;
}
}  // namespace Fifo
