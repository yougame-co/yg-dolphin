// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Where a contract match (Core/Omc/Match.h) meets the game: hooks installed only when one is asked
// for. The game comes through a launcher, so they do nothing until Brawl's main loop is in memory.

#pragma once

namespace Core
{
class CPUThreadGuard;
}

namespace Omc::Hooks
{
bool Enabled();

struct FixedHook
{
  unsigned int address;
  const char* name;
};
inline constexpr FixedHook FIXED_HOOKS[] = {
    {0x800172D0, "OmcPacingElapsed"}, {0x8001730C, "OmcPacingSteps"}, {0x8002BA84, "OmcPadThread"},
    {0x809435F0, "OmcStageCreate"},   {0x80949C20, "OmcStageFile"},   {0x806DCE94, "OmcMatchSetup"},
};

void LoopTop(const Core::CPUThreadGuard& guard);
// From Rollback::OnFrameBoundary.
void FrameBoundary(const Core::CPUThreadGuard& guard);
void PacingElapsed(const Core::CPUThreadGuard& guard);
void PacingSteps(const Core::CPUThreadGuard& guard);
void PadThread(const Core::CPUThreadGuard& guard);
void StageCreate(const Core::CPUThreadGuard& guard);
void StageFile(const Core::CPUThreadGuard& guard);
void MatchSetup(const Core::CPUThreadGuard& guard);
}  // namespace Omc::Hooks
