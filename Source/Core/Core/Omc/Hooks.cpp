// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Hooks.h"

#include <array>
#include <utility>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/Memmap.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/JoinPanel.h"
#include "Core/Omc/LoadWait.h"
#include "Core/Omc/Match.h"
#include "Core/Omc/YouGameMatch.h"
#ifdef ORCA_BRAWL_ONLINE
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Orca/BrawlOnline/ProtoHooks.h"
#endif
#include "Core/Orca/Audio/Nw4rHooks.h"
#include "Core/Orca/Engine/GuestMemory.h"
#include "Core/Orca/Games/Brawl/BrawlGame.h"
#include "Core/Orca/Games/Brawl/BrawlModule.h"
#include "Core/Orca/Games/Brawl/MenuText.h"
#include "Core/Orca/UX/GamePatches.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Harness.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

Orca::OnlineBackend Orca::GetOnlineBackend()
{
#ifdef ORCA_BRAWL_ONLINE
  // Constructing an OMC match can itself arm PLAY ONLINE. Check BO first.
  if (BoProto::Hooks::Selected())
    return OnlineBackend::Bo;
  if (BoMode::Enabled())
    return OnlineBackend::LegacyBo;
#endif
  return Omc::Match::Active() ? OnlineBackend::Omc : OnlineBackend::None;
}

namespace Omc::Hooks
{
namespace
{
bool s_loop_boundaries = false;
bool s_deferred_boundary = false;
bool s_stopped = false;
bool s_match_code_set = false;
bool s_enabled_for_tests = false;

Match* ActiveMatch()
{
  return Enabled() ? Match::Active() : nullptr;
}

// The frame end's branch back to the loop top: Brawl's, once its launcher has loaded it.
bool GameLoaded(const Guest& g)
{
  return g.U32(0x80017508) == 0x4BFFFCAC;
}

// Native OMC has no drop-in menu edits. Hook both confirm checks only in sora_menu_main.
void UpdatePlayOnline(const Core::CPUThreadGuard& guard, const Guest& g)
{
  constexpr std::array<u32, 2> checks{0x81179ED0, 0x8117A0A8};
  if (!CurrentScene(g, "muMenuMain"))
  {
    if (HLE::GetHookByAddress(checks[0]))
      HLE::UnPatch(guard.GetSystem(), "OmcPlayOnline");
    return;
  }
  if (!Orca::UX::Builtin().Active() ||
      Orca::UX::Builtin().Describe().id != Orca::UX::BrawlGame::BRAWL_REV2_PPLUS)
    return;

  for (const u32 at : checks)
  {
    if (g.U32(at) != 0x57C006F7 || g.U32(at + 8) != 0xA01D0042 || g.U32(at + 12) != 0x28000002)
      return;
  }
  for (const u32 at : checks)
  {
    if (!HLE::GetHookByAddress(at))
      HLE::Patch(guard.GetSystem(), at, "OmcPlayOnline");
  }
  Orca::UX::GuardMemory memory(guard);
  Orca::UX::ApplyPlayOnlineFooter(memory);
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
  if (std::exchange(s_match_code_set, in_match) == in_match)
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
  Match* const match = ActiveMatch();
  if (match && !match->Finished() && GameLoaded(g))
    f(*match, g);
}
}  // namespace

void Reset()
{
  // Discard pending hooks and patch ownership. The next boot has different guest memory.
  s_loop_boundaries = s_deferred_boundary = s_stopped = s_match_code_set = false;
  LoadWait::Reset();
}

void UnlockBrawl(Orca::UX::GuestMemory& memory, bool stages)
{
  // Wait for Project+'s gmCheckChKindUseEnable and Brawl's GameGlobal::record. A save
  // loaded after the first frame can put the old flags back, so check again whenever no
  // session is open. This is Orca's own Brawl save: all challenges done, as P+ players have it.
  constexpr u32 RECORD = 0x9017B640;
  const u32 global = memory.Read32(0x805A00E0);
  if (memory.Read32(0x8004F4A0) != 0x38600001 || !memory.Valid(global + 0x24) ||
      memory.Read32(global + 0x24) != RECORD || !memory.Valid(RECORD + 0x15A7))
    return;

  const auto unlock = [&](u32 offset, u32 mask) {
    const u32 own = memory.Read32(RECORD + offset);
    if ((own & mask) != mask)
      memory.Write32(RECORD + offset, own | mask);
  };
  // As in RSBE01.patches: 14 fighters (three bits each), 12 stage flags and 102 prizes
  // (unlocked and announced). Keep the other bits in each last word.
  unlock(0, 0xFFFFFFFF);
  unlock(4, 0x3FF);
  if (stages)
    unlock(0x18, 0xFFF);
  for (u32 i = 0; i < 6; ++i)
    unlock(0x24C + 4 * i, 0xFFFFFFFF);
  unlock(0x264, 0xFFF);

  // sqPrizeCheck tests all 128 challenges *before* NETBOOST's scPrizeInfo skip. Only
  // state 2 passes 0x80055398 without opening scClearGetter when a challenge is met.
  for (u32 offset = 0x1528; offset < 0x15A8; offset += 4)
  {
    if (memory.Read32(RECORD + offset) != 0x02020202)
      memory.Write32(RECORD + offset, 0x02020202);
  }
}

void EnableForTests(bool enabled)
{
  s_enabled_for_tests = enabled;
}

bool Enabled()
{
  return s_enabled_for_tests || Orca::GetOnlineBackend() == Orca::OnlineBackend::Omc;
}

bool MenuAvailable()
{
  const Match* const match = ActiveMatch();
  return match && match->HasMenu();
}

bool MenuMade()
{
  // Made: Active() below returns that match, without making one.
  return Match::Made() && MenuAvailable();
}

bool FindFromMenu(OnlineSearch search)
{
  Match* const match = ActiveMatch();
  if (!match || !match->HasMenu() || !YouGame::ModeReady(search.mode))
    return false;
  NOTICE_LOG_FMT(ROLLBACK, "omc: Online -> {}: Find a match",
                 search.mode == OnlineMode::Unranked ? "Casual" : Info(search.mode).name);
  match->FindFromMenu(std::move(search));
  return true;
}

bool DeferRegionBoundary(const Core::CPUThreadGuard& guard)
{
  const auto* match = ActiveMatch();
  if (!match || !match->DrivesPacing())
    return false;
  // Always run the application-frame store at 0x80017504 before saving or loading. Keep
  // this point for the session, including any Whole history built after a fallback.
  if (!s_loop_boundaries && match->StartingGameplay(Guest(guard.GetSystem())))
    s_loop_boundaries = ReplayAsked() || FollowRequested() ?
                            Rollback::Harness::RegionProbeRequested() :
                            EnvVar("YG_REGION_MODE") != "0";
  s_deferred_boundary = s_loop_boundaries;
  return s_deferred_boundary;
}

void LoopTop(const Core::CPUThreadGuard& guard)
{
  if (s_deferred_boundary)
  {
    if (LoadWait::Wait(guard.GetSystem(), Guest(guard.GetSystem())))
      return;
    s_deferred_boundary = false;
    Rollback::OnFrameBoundary(guard, LoadWait::LOOP_TOP);
  }
  if (Orca::Audio::Nw4rHooks::RunStops(guard.GetSystem(), LoadWait::LOOP_TOP))
    return;
  auto& ppc = guard.GetSystem().GetPPCState();
  bool waiting = false;
  Run(guard, [&](Match& match, const Guest& g) { waiting = match.OnLoopTop(guard.GetSystem(), g); });
  if (waiting)
    return;
  // The replaced instruction: li r25, 1
  ppc.gpr[25] = 1;
  ppc.npc = LoadWait::LOOP_TOP + 4;
}

void PlayOnline(const Core::CPUThreadGuard& guard)
{
  const Guest g(guard.GetSystem());
  auto& regs = guard.GetSystem().GetPPCState().gpr;
  // The main menu can also show during a connected entry: its presses are the match's then.
  const Match* const match = ActiveMatch();
  if (!match || !match->Offline())
    return;
  if (!FindOnPlayOnline(MenuAvailable() && YouGame::StartedByApp(), g.U16(regs[29] + 0x42),
                        regs[30]) ||
      !CurrentScene(g, "muMenuMain"))
    return;

  // muProcTop sees neither confirm nor a simultaneous back. It stays on SELECT MODE.
  regs[30] &= ~0x30u;
  JoinPanel::PlayOnline();
}

void FrameBoundary(const Core::CPUThreadGuard& guard)
{
  Run(guard, [&](Match& match, const Guest& g) {
    // Only while no session is open: the other player's game makes no such write.
    if (match.Offline() && !match.DrivesPacing() && !InMatchScene(g))
    {
      Orca::UX::GuardMemory memory(guard);
      UnlockBrawl(memory);
      // Only live menu boots bypass the drop-in save skip. Replays have no menu or offline
      // phase. Finish the boot edits before OnBoundary can open a session.
      if (match.HasMenu() && !Rollback::IsResimulating())
        Orca::UX::ApplyProjectPlusBootSkip(guard);
    }
    if (match.HasMenu() && YouGame::StartedByApp() && !match.DrivesPacing() && match.Offline())
      UpdatePlayOnline(guard, g);
    match.OnBoundary(guard.GetSystem(), g);
    SetMatchCode(guard.GetSystem(), g, match.DrivesPacing());
  });
  const Match* const match = ActiveMatch();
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
    s_loop_boundaries = s_deferred_boundary = false;
    // Not from the start: the launcher has other code there.
    HLE::Patch(guard.GetSystem(), LoadWait::LOOP_TOP, "OmcLoopTop");
  });
}
}  // namespace Omc::Hooks
