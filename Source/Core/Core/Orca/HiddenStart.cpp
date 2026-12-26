// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/HiddenStart.h"

#include <atomic>

namespace Orca::HiddenStart
{
namespace
{
constexpr auto REVEAL_AFTER = std::chrono::seconds(20);
constexpr auto STOP_ANSWERING_AFTER = std::chrono::seconds(120);
std::atomic<Clock::duration::rep> s_deadline{0};
}  // namespace

void Begin(Clock::time_point since)
{
  const auto deadline = since + REVEAL_AFTER;
  s_deadline.store(deadline.time_since_epoch().count(), std::memory_order_relaxed);
}

void End()
{
  s_deadline.store(0, std::memory_order_relaxed);
}

bool Active()
{
  const auto deadline = s_deadline.load(std::memory_order_relaxed);
  return deadline && Clock::now().time_since_epoch().count() < deadline;
}

bool CanAnswer()
{
  // Begin receives the same original start time on each frame. Even a guest
  // that stops making frames must give the controller back at the hard limit.
  const auto deadline = s_deadline.load(std::memory_order_relaxed);
  const auto since = Clock::time_point{Clock::duration{deadline}} - REVEAL_AFTER;
  return deadline && Clock::now() < since + STOP_ANSWERING_AFTER;
}

bool TimedOut()
{
  const auto deadline = s_deadline.load(std::memory_order_relaxed);
  return deadline && Clock::now().time_since_epoch().count() >= deadline;
}
}  // namespace Orca::HiddenStart
