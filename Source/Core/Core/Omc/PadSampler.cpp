// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/PadSampler.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#include "Common/Thread.h"

#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#endif

namespace Omc
{
namespace
{
// Sleeps to a time point at about a millisecond's accuracy. Windows' default timer ticks every 15.6 ms, so there
// a high-resolution waitable timer (Windows 10 1803 and later), else timeBeginPeriod(1) for the sampler's life.
// No spinning: a late wake only makes one sample late (PadSampler::Stats::max_gap_us shows it).
class Waiter
{
public:
#ifdef _WIN32
  Waiter()
  {
    m_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                     TIMER_ALL_ACCESS);
    if (!m_timer)
      m_period = timeBeginPeriod(1) == TIMERR_NOERROR;
  }
  ~Waiter()
  {
    if (m_timer)
      CloseHandle(m_timer);
    if (m_period)
      timeEndPeriod(1);
  }
  Waiter(const Waiter&) = delete;
  Waiter& operator=(const Waiter&) = delete;
#endif

  void Until(std::chrono::steady_clock::time_point at)
  {
#ifdef _WIN32
    const auto left = at - std::chrono::steady_clock::now();
    if (left <= std::chrono::steady_clock::duration::zero())
      return;
    if (m_timer)
    {
      using Ticks = std::chrono::duration<LONGLONG, std::ratio<1, 10'000'000>>;  // 100 ns
      LARGE_INTEGER due;
      due.QuadPart = -std::max<LONGLONG>(1, std::chrono::duration_cast<Ticks>(left).count());
      if (SetWaitableTimerEx(m_timer, &due, 0, nullptr, nullptr, nullptr, 0))
      {
        WaitForSingleObject(m_timer, INFINITE);
        return;
      }
    }
#endif
    std::this_thread::sleep_until(at);
  }

private:
#ifdef _WIN32
  HANDLE m_timer = nullptr;
  bool m_period = false;
#endif
};
}  // namespace

bool ChangeFilter::Feed(std::span<const u8> now)
{
  const std::size_t size = std::min(now.size(), m_last.size());
  const std::span<const u8> before{m_last.data(), m_size};
  const bool change = !m_has || size != m_size ||
                      (m_meaningful ? m_meaningful(before, now.first(size)) :
                                      std::memcmp(m_last.data(), now.data(), size) != 0);
  if (change)
  {
    std::memcpy(m_last.data(), now.data(), size);
    m_size = size, m_has = true;
  }
  return change;
}

bool PadSampler::Start(Read read, Emit emit, Options options)
{
  if (m_thread.joinable() || !read || !emit)
    return false;
  m_stop.store(false);
  {
    std::lock_guard lock(m_stats_lock);
    m_stats = {};
  }
  m_thread = std::thread(&PadSampler::Run, this, std::move(read), std::move(emit), std::move(options));
  return true;
}

void PadSampler::Stop()
{
  if (!m_thread.joinable())
    return;
  m_stop.store(true);
  m_thread.join();
}

PadSampler::Stats PadSampler::GetStats() const
{
  std::lock_guard lock(m_stats_lock);
  return m_stats;
}

void PadSampler::Run(Read read, Emit emit, Options options)
{
  Common::SetCurrentThreadName("Orca pad sampler");
  const Clock clock = options.clock ? options.clock : Clock([] {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
  });
  const auto period = std::chrono::microseconds(std::max<u32>(options.period_us, 100));
  ChangeFilter filter(options.meaningful);
  Waiter waiter;
  u64 last_at = 0;
  auto next = std::chrono::steady_clock::now();
  while (!m_stop.load())
  {
    if (m_reset.exchange(false))
      filter.Reset();
    PadSnapshot snap;
    if (read(&snap) && snap.size <= PadSnapshot::MAX_BYTES)
    {
      snap.at_us = clock();
      const bool change = filter.Feed({snap.bytes.data(), snap.size});
      {
        std::lock_guard lock(m_stats_lock);
        ++m_stats.samples;
        if (last_at && snap.at_us - last_at > m_stats.max_gap_us)
          m_stats.max_gap_us = snap.at_us - last_at;
        m_stats.changes += change;
      }
      last_at = snap.at_us;
      if (change)
        emit(snap);
    }
    next += period;
    const auto now = std::chrono::steady_clock::now();
    if (next < now)
      next = now;  // late (a slow read, a busy machine): no catch-up burst
    waiter.Until(next);
  }
}
}  // namespace Omc
