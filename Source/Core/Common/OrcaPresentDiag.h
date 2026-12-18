// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ORCA_DIAG_ENV_OVERRIDE
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

// Independent of the perf meter (which excludes OMC menus), the video and AppKit loops, and
// CoreTiming. Only the owning threads touch guest, window or layer objects.
namespace Orca::PresentDiag
{
using Counter = std::atomic<std::uint64_t>;
inline Counter fields{}, boundaries{}, attempts{}, pictures{}, submitted{}, displayed{}, dropped{},
    no_drawable{}, deferred{}, drained{};
inline std::atomic<int> embedded{-1}, requested{-1}, parent_visible{-1}, ordered{-1}, focused{-1},
    occluded{-1}, hidden{-1}, surface{-1}, layer_hidden{-1}, window_w{-1}, window_h{-1},
    layer_w{-1}, layer_h{-1}, dual{-1}, ng{-1}, read_wait{-1}, idle_sleep{-1},
    input_gate{-1}, virtual_pad{-1}, immediate_xfb{-1}, vsync{-1}, present_drawable{-1};
inline std::atomic<int> session{-1}, hosted_pool{-1}, activity{-1}, cpu_qos{-1}, room_qos{-1},
    controller_qos{-1};
inline Counter window_sample{};

inline std::uint64_t NowUs()
{
  return std::chrono::duration_cast<std::chrono::microseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Count time with at least one wait in progress, even if the CPU never wakes. The mutex
// protects the two timestamps only and is never held across emulator or Metal calls.
struct Timer
{
  std::uint64_t Milliseconds()
  {
    std::lock_guard lock(mutex);
    return (total + (active ? NowUs() - since : 0)) / 1000;
  }

  std::mutex mutex;
  std::uint64_t total = 0, since = 0;
  unsigned active = 0;
};
inline Timer fifo, swap, acquire, pace;

struct Wait
{
  explicit Wait(Timer& timer) : m_timer(timer)
  {
    std::lock_guard lock(m_timer.mutex);
    if (m_timer.active++ == 0)
      m_timer.since = NowUs();
  }
  ~Wait()
  {
    std::lock_guard lock(m_timer.mutex);
    if (--m_timer.active == 0)
      m_timer.total += NowUs() - m_timer.since;
  }
  Wait(const Wait&) = delete;
  Wait& operator=(const Wait&) = delete;
  Timer& m_timer;
};

class Reporter
{
public:
  Reporter();
  ~Reporter();

private:
  std::mutex m_mutex;
  std::condition_variable m_wake;
  bool m_stop = false;
  std::thread m_thread;
};
}  // namespace Orca::PresentDiag
#endif
