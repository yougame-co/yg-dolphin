// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Brawl loads files during a match on other threads: Zelda's and Sheik's other form, a fighter's
// sounds, sudden death's music. How many frames a load takes depends on the emulator's timing, so
// builds (and a frame and its re-run) would see it finish on different frames. So every frame waits,
// before it runs, until what the last one asked for is there: in the game's own time, with no game
// logic running. The rule and the game's addresses are ported from Brawl Online's core (Gprb, the
// gameplay session).

#pragma once

#include "Common/CommonTypes.h"

namespace Core
{
class System;
}

namespace Omc
{
class Guest;
}

namespace Omc::LoadWait
{
// Discard saved guest registers and unfinished I/O waits on emulation stop.
void Reset();

// The main loop's first instruction, `li r25, 1`.
inline constexpr unsigned int LOOP_TOP = 0x800171B4;

// From the hook that replaces LOOP_TOP. True: the game has been sent to wait and comes back to
// LOOP_TOP; nothing else may happen until then.
bool Wait(Core::System& system, const Guest& g);

// A frame-end hook cannot run a wait. Check whether to defer it to the next loop top.
bool Settled(const Guest& g);

// The emulated time the match has spent waiting. Like the machine, it goes back with a rollback.
s64 WaitedTicks();
void SetWaitedTicks(s64 ticks);

// True if the last Wait returned with I/O still in flight at this boundary.
bool TimedOut();

// Virtual match tests only. Exhaust the retrace budget on the next real request.
void SetTimeoutForTest(bool enabled);

// Takes emulated time off the throttle's schedule. The other side counts frames, so a wait that was
// slept through would put this side behind.
void SkipOnSchedule(Core::System& system, s64 ticks);
}  // namespace Omc::LoadWait
