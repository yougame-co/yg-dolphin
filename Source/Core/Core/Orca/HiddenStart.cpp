// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/HiddenStart.h"

#include <atomic>

namespace Orca::HiddenStart
{
namespace
{
std::atomic<bool> s_active{false};
}  // namespace

void Begin()
{
  s_active.store(true, std::memory_order_relaxed);
}

void End()
{
  s_active.store(false, std::memory_order_relaxed);
}

bool Active()
{
  return s_active.load(std::memory_order_relaxed);
}
}  // namespace Orca::HiddenStart
