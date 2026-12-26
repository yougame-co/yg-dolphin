// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include "OmcKit.h"

#include <algorithm>
#include <chrono>

namespace OmcKit
{
// Only forward frames advance this clock. Preserve small misses, including
// sleep overshoot, but never repay a long pause with a burst of frames.
class FrameDeadline
{
public:
  using Clock = std::chrono::steady_clock;
  void Reset(Clock::time_point now)
  {
    m_last = now;
    m_debt = {};
  }

  Clock::time_point Next(uint32_t frame_us, int32_t adjustment)
  {
    using std::chrono::microseconds;
    const Clock::duration step = microseconds(std::min(frame_us / 8, 2000u));
    m_limit = 8 * step;
    m_due = m_last + microseconds(int64_t(frame_us) + adjustment);
    // Never cancel an intentional sync hold or compound a speed-up.
    return adjustment ? m_due : m_due - std::min(m_debt, step);
  }

  void Arrived(Clock::time_point now)
  {
    m_debt = std::clamp(m_debt + (now - m_due), Clock::duration::zero(), m_limit);
    m_last = now;
  }

private:
  Clock::time_point m_last{}, m_due{};
  Clock::duration m_debt{}, m_limit{};
};

// Local to one empty-plan loop. A frame or a rollback starts a fresh wait.
struct FrameWait
{
  using Clock = std::chrono::steady_clock;
  Clock::time_point next{};

  bool Due(Clock::time_point now)
  {
    if (next == Clock::time_point{})
      next = now + std::chrono::seconds(1);
    if (now < next)
      return false;
    next = now + std::chrono::milliseconds(250);
    return true;
  }
};

// Keep driver configuration and ownership tied to the same fork declaration.
class Pacing
{
public:
  // Returns true once to report why the fork retains its limiter.
  bool Configure(const Options& options, omc_drv_config& config)
  {
    m_enabled = options.honours_pacing;
    config.pacing = m_enabled;
    if (m_enabled || m_reported)
      return false;
    m_reported = true;
    return true;
  }

  bool Owns(bool live_session) const { return m_enabled && live_session; }

private:
  bool m_enabled = false;
  bool m_reported = false;
};
}  // namespace OmcKit
