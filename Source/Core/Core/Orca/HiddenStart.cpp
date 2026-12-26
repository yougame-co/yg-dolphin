// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/HiddenStart.h"

#include <atomic>

namespace Orca::HiddenStart
{
namespace
{
std::atomic<Clock::duration::rep> s_deadline{0};
}  // namespace

void Begin(Clock::time_point since)
{
  const auto deadline = since + std::chrono::seconds(20);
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

bool TimedOut()
{
  const auto deadline = s_deadline.load(std::memory_order_relaxed);
  return deadline && Clock::now().time_since_epoch().count() >= deadline;
}
}  // namespace Orca::HiddenStart
