// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Hooks.h"

#include <array>
#include <utility>

#include "Common/CommonTypes.h"
#include "Core/Core.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/Memmap.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/LoadWait.h"
#include "Core/Omc/Match.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

namespace Omc::Hooks
{
namespace
{
// The frame end's branch back to the loop top: Brawl's, once its launcher has loaded it.
bool GameLoaded(const Guest& g)
{
  return g.U32(0x80017508) == 0x4BFFFCAC;
}

struct CodeWord
{
  u32 address;
  u32 in_match;
  u32 own = 0;
};
// What a rollback can't take back, so no build does it in a match.
std::array s_match_code{
    CodeWord{0x800F16DC, 0x4800004C},  // the pause screen's snapshot: on as if not pressed
    CodeWord{0x800377D4, 0x4E800020},  // the HOME Menu, loaded at every pause: not at all
};

void SetMatchCode(Core::System& system, const Guest& g, bool in_match)
{
  static bool s_set = false;
  if (std::exchange(s_set, in_match) == in_match)
    return;
  for (CodeWord& word : s_match_code)
  {
    if (in_match)
      word.own = g.U32(word.address);
    g.Set32(word.address, in_match ? word.in_match : word.own);
    system.GetPPCState().iCache.Invalidate(system.GetMemory(), system.GetJitInterface(),
                                           word.address);
  }
}

template <typename F>
void Run(const Core::CPUThreadGuard& guard, F&& f)
{
  const Guest g(guard.GetSystem());
  Match* const match = Match::Active();
  if (match && !match->Finished() && GameLoaded(g))
    f(*match, g);
}
}  // namespace

bool Enabled()
{
  return Match::Active() != nullptr;
}

void LoopTop(const Core::CPUThreadGuard& guard)
{
  auto& ppc = guard.GetSystem().GetPPCState();
  bool waiting = false;
  Run(guard, [&](Match& match, const Guest& g) { waiting = match.OnLoopTop(guard.GetSystem(), g); });
  if (waiting)
    return;
  // The replaced instruction: li r25, 1
  ppc.gpr[25] = 1;
  ppc.npc = LoadWait::LOOP_TOP + 4;
}

void FrameBoundary(const Core::CPUThreadGuard& guard)
{
  Run(guard, [&](Match& match, const Guest& g) {
    match.OnBoundary(guard.GetSystem(), g);
    SetMatchCode(guard.GetSystem(), g, match.DrivesPacing());
  });
  static bool s_stopped = false;
  const Match* const match = Match::Active();
  if (match && match->Finished() && !std::exchange(s_stopped, true))
    Core::QueueHostJob([](Core::System& system) { Core::Stop(system); });
}

void PacingElapsed(const Core::CPUThreadGuard& guard)
{
  Run(guard, [&](Match& match, const Guest&) {
    if (match.DrivesPacing())
      guard.GetSystem().GetPPCState().gpr[20] = 1;
  });
}

void PacingSteps(const Core::CPUThreadGuard& guard)
{
  Run(guard, [&](Match& match, const Guest& g) {
    if (!match.DrivesPacing())
      return;
    auto& ppc = guard.GetSystem().GetPPCState();
    ppc.gpr[20] = 1;
    g.Set32(ppc.gpr[23] + 0xFC, g.U16(ppc.gpr[23] + 0xF8));
  });
}

void PadThread(const Core::CPUThreadGuard& guard)
{
  Run(guard, [&](Match& match, const Guest& g) { match.OnPadThread(guard.GetSystem(), g); });
}

void StageCreate(const Core::CPUThreadGuard& guard)
{
  Run(guard, [](Match& match, const Guest& g) { match.OnStageCreate(g); });
}

void StageFile(const Core::CPUThreadGuard& guard)
{
  Run(guard, [](Match& match, const Guest& g) { match.OnStageFile(g); });
}

void MatchSetup(const Core::CPUThreadGuard& guard)
{
  Run(guard, [&](Match& match, const Guest& g) {
    u32& stage_kind = guard.GetSystem().GetPPCState().gpr[4];
    stage_kind = match.OnMatchSetup(guard.GetSystem(), g, stage_kind);
    // Not from the start: the launcher has other code there.
    HLE::Patch(guard.GetSystem(), LoadWait::LOOP_TOP, "OmcLoopTop");
  });
}
}  // namespace Omc::Hooks
