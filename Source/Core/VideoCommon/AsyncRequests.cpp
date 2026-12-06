// Copyright 2015 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/AsyncRequests.h"

#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

#include "VideoCommon/Fifo.h"
#include "VideoCommon/VertexManagerBase.h"
#include "VideoCommon/VideoBackendBase.h"
#include "VideoCommon/VideoEvents.h"

AsyncRequests AsyncRequests::s_singleton;

AsyncRequests::AsyncRequests() = default;

void AsyncRequests::PullEvents()
{
  if (m_queue.Empty())
    return;

  // This is only called if the queue isn't empty.
  // So just flush the pipeline to get accurate results.
  g_vertex_manager->Flush();

  while (!m_queue.Empty())
  {
    std::invoke(std::move(m_queue.Front()));
    m_queue.Pop();
  }
}

void AsyncRequests::QueueEvent(Event&& event)
{
  m_queue.Push(std::move(event));

  auto& fifo = Core::System::GetInstance().GetFifo();
  // Not inside a rollback snapshot's DoState: RunGpu can schedule the GPU-sync event, which the
  // state being saved or loaded does not have, and only the peers that snapshot this frame would.
  // Never with the deterministic GPU thread: there RunGpu does not wake the video thread, it only
  // schedules the GPU-sync event, and requests pushed from host timers (overlay redraws while a
  // session stalls) would schedule it on one peer only. The CPU thread's own FIFO writes call
  // RunGpu themselves.
  if (!Rollback::InSnapshotDoState() && !fifo.UseDeterministicGPUThread())
    fifo.RunGpu();
  // In deterministic dual core RunGpu does not wake the video thread, which would then only see
  // the request when its sleep times out (100 ms).
  fifo.WakeGpuThread();
}

void AsyncRequests::WaitForEmptyQueue()
{
  m_queue.WaitForEmpty();
}

void AsyncRequests::DropEvents()
{
  m_queue.Clear();
}

void AsyncRequests::SetPassthrough(bool enable)
{
  m_passthrough = enable;
}
