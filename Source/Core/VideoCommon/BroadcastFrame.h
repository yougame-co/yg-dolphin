// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <thread>
#include "Common/CommonTypes.h"
#include "Common/MathUtil.h"

class AbstractTexture;
class AbstractFramebuffer;
class AbstractStagingTexture;

namespace Orca::BroadcastTrace
{
struct Frame;
}  // namespace Orca::BroadcastTrace
// GPU thread owns textures; one mapped slot is lent to the worker until it finishes.
// Busy GPU readbacks and busy writer jobs drop frames, never wait like FrameDumper does.
// The frame size and cadence are the live feed's (Broadcast::CurrentOptions), read at each capture:
// a change recreates the render target and each free readback, never one in flight.
class BroadcastFrame
{
public:
  BroadcastFrame();
  ~BroadcastFrame();
  void Capture(const AbstractTexture* texture, const MathUtil::Rectangle<int>& rect,
               float aspect_ratio, Orca::BroadcastTrace::Frame& trace);
private:
  struct Readback
  {
    std::unique_ptr<AbstractStagingTexture> texture;
    u64 timestamp = 0;
    u64 trace_id = 0;
    u32 width = 0, height = 0;  // the frame it holds (its texture's size)
  };
  std::unique_ptr<AbstractTexture> m_target;
  std::unique_ptr<AbstractFramebuffer> m_framebuffer;
  std::array<Readback, 3> m_readbacks;
  Readback* m_work = nullptr;
  const u8* m_pointer = nullptr;
  size_t m_stride = 0;
  u64 m_next = 0;
  std::atomic<int> m_job{0};  // 0 free, 1 worker owns mapped slot, 2 finished (GPU unmaps)
  std::atomic<bool> m_stop{false};
  std::thread m_worker;
};
