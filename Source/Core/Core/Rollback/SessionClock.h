// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>

namespace Rollback
{
// Session time only. Host watchdogs, profiling and the guest CPU clock stay independent.
struct SessionClock
{
  using Read = std::uint64_t (*)(const void*);
  Read read;
  const void* context;
  double frame_us;

  std::uint64_t NowUs() const { return read(context); }
};

// One owner (the session thread), any rational frame rate. Keep the fractional remainder
// instead of rounding each frame. A retry advances the link, a rollback replay does not.
class TickClock
{
public:
  explicit TickClock(std::uint32_t rate, std::uint32_t seconds)
      : m_rate(rate), m_period_us(1000000ULL * seconds)
  {
  }
  bool Valid() const { return m_rate && m_period_us; }
  std::uint64_t Tick() const { return m_tick; }
  std::uint64_t NowUs() const { return m_us; }
  double FrameUs() const { return Valid() ? static_cast<double>(m_period_us) / m_rate : 0; }
  SessionClock Source() const &
  {
    return {[](const void* self) { return static_cast<const TickClock*>(self)->NowUs(); }, this, FrameUs()};
  }
  SessionClock Source() const && = delete;

  bool Commit(std::uint64_t tick)
  {
    if (!Valid() || !tick || tick != m_tick + 1)
      return false;
    m_tick = tick;
    m_remainder += m_period_us;
    m_us += m_remainder / m_rate;
    m_remainder %= m_rate;
    return true;
  }

private:
  const std::uint32_t m_rate;
  const std::uint64_t m_period_us;
  std::uint64_t m_tick = 0, m_us = 0, m_remainder = 0;
};
}  // namespace Rollback
