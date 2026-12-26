// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Core/Orca/BoProto/Scheduler.h"

namespace Core
{
class CPUThreadGuard;
class System;
}

namespace Orca::BoProto::Hooks
{
bool Selected();
bool Running();
bool InMatch();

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
