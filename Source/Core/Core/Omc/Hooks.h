// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Where a contract match (Core/Omc/Match.h) meets the game: hooks installed only when one is asked
// for. The game comes through a launcher, so they do nothing until Brawl's main loop is in memory.

#pragma once

#include <optional>

#include "Common/CommonTypes.h"
#include "Core/Omc/OnlineModes.h"

namespace Core
{
class CPUThreadGuard;
class System;
}

namespace Orca::UX
{
class GuestMemory;
}

namespace Orca
{
// Bo is Orca's scheduler. LegacyBo preserves the existing BO mode for comparison.
enum class OnlineBackend
{
  None,
  Omc,
  Bo,
  LegacyBo,
};
OnlineBackend GetOnlineBackend();
}  // namespace Orca

namespace Omc
{
class OwnUnlocks;
class FirstSave;
}

namespace Omc::Hooks
{
// Project+'s loaded record, including a new one before the first save.
// stages=false leaves Brawl's 12 stage flags as the save has them (live Brawl Online: a
// stock client's fresh save must offer the same stages as ours).
// `own` remembers every value this replaces, so the player's save never gets ours.
void UnlockBrawl(Orca::UX::GuestMemory& memory, bool stages = true,
                 OwnUnlocks* own = nullptr);

void Reset();
// A new player's first start answers the game's save question itself: port 1's A button then.
std::optional<bool> FirstSaveInput();
// Publish the boot decision before presentation. Clear it before releasing the save tracker.
void SetFirstSavePending(bool pending);
// This boot still has that to do, or is doing it. Any thread, once the boot has seeded the save.
bool FirstSaveAhead();
bool Enabled();
// Unit tests have no match, which Enabled asks for: the controller then reaches the game as in one.
void EnableForTests(bool enabled);
FirstSave& FirstSaveForTests();
bool MakeFirstSaveForTests(const Core::CPUThreadGuard& guard);
// CPU thread, at the controller poll, before the game sees Y.
bool BlockStageMusic(Core::System& system);
// This copy has OMC's online menu (Find a match / Code), opened by Escape or Z and Start.
bool MenuAvailable();
// CPU thread. This boot has armed an online entry in the game itself.
bool GameHasOnlineEntry();
// MenuAvailable, asked only of a match the boot has already made (Match::Made): never makes one,
// so the app's caps line may ask before a boot or in a test without one. Any thread.
bool MenuMade();
// A mode picked in the game's Online menu, in a copy with that menu: Find a match in it. The default
// is Online -> Casual (UNRANKED). False: no menu, the pick stays the game's own, or a mode that isn't
// ready (YouGame::ModeReady), and nothing started.
bool FindFromMenu(OnlineSearch search = {});

struct FixedHook
{
  unsigned int address;
  const char* name;
};
inline constexpr FixedHook FIXED_HOOKS[] = {
    {0x800172D0, "OmcPacingElapsed"}, {0x8001730C, "OmcPacingSteps"}, {0x8002BA84, "OmcPadThread"},
    {0x809435F0, "OmcStageCreate"},   {0x80949C20, "OmcStageFile"},   {0x806DCE94, "OmcMatchSetup"},
};

// True when LoopTop will deliver this frame boundary after guest I/O settles.
bool DeferRegionBoundary(const Core::CPUThreadGuard& guard);
void LoopTop(const Core::CPUThreadGuard& guard);
// muProcTop tests confirm (bit 4) after handling cursor movement. PLAY ONLINE is button 2.
constexpr bool FindOnPlayOnline(bool armed, u16 cursor, u32 presses)
{
  return armed && cursor == 2 && (presses & 0x10) != 0;
}
void PlayOnline(const Core::CPUThreadGuard& guard);
// From Rollback::OnFrameBoundary.
void FrameBoundary(const Core::CPUThreadGuard& guard);
void PacingElapsed(const Core::CPUThreadGuard& guard);
void PacingSteps(const Core::CPUThreadGuard& guard);
void PadThread(const Core::CPUThreadGuard& guard);
void StageCreate(const Core::CPUThreadGuard& guard);
void StageFile(const Core::CPUThreadGuard& guard);
void MatchSetup(const Core::CPUThreadGuard& guard);
}  // namespace Omc::Hooks
