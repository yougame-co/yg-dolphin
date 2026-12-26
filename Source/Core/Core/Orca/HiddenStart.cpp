// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/HiddenStart.h"

#include <atomic>
#include <utility>

#include "Core/Core.h"

namespace Orca::HiddenStart
{
namespace
{
std::atomic<bool> s_active{false};
bool s_owns_throttle = false;
}  // namespace

void Begin()
{
  if (s_active.exchange(true, std::memory_order_relaxed))
    return;
  s_owns_throttle = !Core::GetIsThrottlerTempDisabled();
  if (s_owns_throttle)
    Core::SetIsThrottlerTempDisabled(true);
}

void End()
{
  if (!s_active.exchange(false, std::memory_order_relaxed))
    return;
  if (std::exchange(s_owns_throttle, false))
    Core::SetIsThrottlerTempDisabled(false);
}

bool Active()
{
  return s_active.load(std::memory_order_relaxed);
}
}  // namespace Orca::HiddenStart
