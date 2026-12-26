// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>

namespace Orca::HiddenStart
{
// Part of a start the player has no use for: the window stays black, nothing is heard, and the
// game runs as fast as this machine can, without the time a Wii's storage would take. Host state
// only, never for a match. CPU thread; both queries on any thread.
using Clock = std::chrono::steady_clock;
void Begin(Clock::time_point since = Clock::now());
void End();
bool Active();
// Still making the save, but the player should see it now.
bool TimedOut();
}  // namespace Orca::HiddenStart
