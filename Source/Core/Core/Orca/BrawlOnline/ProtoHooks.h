// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string_view>

#include "Core/Orca/BoProto/Scheduler.h"

namespace Core
{
class CPUThreadGuard;
class System;
}

namespace Omc
{
class Guest;
}
namespace Rollback
{
class RingPort;
}

namespace Orca::BoProto::Hooks
{
// The rollback pass and the result reader share the game's SESSION image.
void ApplyGuestPads(const Omc::Guest& guest, Rollback::RingPort& ring, u32 session, u8 ports,
                    int frame, const AppliedPads& pads);
u8 GonePorts(const Omc::Guest& guest, u32 session, u8 ports);
bool LocalPauseQuit(const Omc::Guest& guest, u32 session, u8 ports, int local);

// The BO online backend for this process, read once. ORCA_BO_BACKEND=bo selects Orca's own
// rollback speaking Brawl Online's protocol, =hers (or any other value) the legacy path. Unset,
// BO mode's own engine (BoMode::OwnEngine, the build the app and a LIVE hand test run)
// defaults to bo unless ORCA_BO_MODE=0; every other build stays off.
bool Selected();
// Selected's rule, for tests: the variable's value and whether this is BO's own engine with
// BO mode left on.
bool SelectedFor(std::string_view backend, bool own_engine_bo);
// Tests only: overrides Selected (nullopt reads the environment again).
void SetSelectedForTests(std::optional<bool> selected);
// Tests only: the match flag other threads read, up as from the barrier; Stop takes it down.
void SetInMatchForTests();
bool Running();
bool InMatch();
// InMatch from any thread: true from the barrier until Stop.
bool InMatchAnyThread();

// CPU thread. Drive the menu until SetupDecided, write the session record,
// then Arm. Transport and its Control/client must outlive the active game.
// Call Stop before destroying them. TakeResult retains the guest duration.
using Driver = void (*)(const Core::CPUThreadGuard&);
void SetDriver(Driver driver);
bool Arm(Transport& transport, int local_slot);
std::optional<Outcome> TakeResult();
void Stop();

void StageCreate(const Core::CPUThreadGuard& guard);
void StageFile(const Core::CPUThreadGuard& guard);
void LoopTop(const Core::CPUThreadGuard& guard);
void PadThread(const Core::CPUThreadGuard& guard);
void PacingElapsed(const Core::CPUThreadGuard& guard);
void PacingSteps(const Core::CPUThreadGuard& guard);
}  // namespace Orca::BoProto::Hooks
