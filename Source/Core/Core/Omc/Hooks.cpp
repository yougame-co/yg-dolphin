// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Hooks.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/NandPaths.h"
#include "Common/StringUtil.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SystemTimers.h"
#include "Core/Omc/FirstSave.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/JoinPanel.h"
#include "Core/Omc/LoadWait.h"
#include "Core/Omc/Match.h"
#include "Core/Omc/OwnUnlocks.h"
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
#include "Core/Orca/Games/Brawl/OnlineMenu.h"
#include "Core/Orca/HiddenStart.h"
#include "Core/Orca/PPlusSave.h"
#include "Core/Orca/UX/GamePatches.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Harness.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"
#include "Core/WiiRoot.h"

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
bool s_game_online_entry = false;
// Only while the player's progress is kept (Orca::ProgressWrites). CPU thread.
OwnUnlocks s_own_unlocks;
FirstSave s_first_save;
std::optional<bool> s_disk_full;  // looked at once, before the first save is made
std::optional<std::chrono::steady_clock::time_point> s_hidden_since;
std::atomic<bool> s_first_save_over{true};
bool s_from_controls = false;  // the last scene that wasn't a change of scenes was scButton
bool s_unlocks_missing = false;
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
  // The game unloads the main menu on subpages. Remember that this boot
  // offers its own way back to the panel even while the hooks are unloaded.
  if (!s_game_online_entry)
  {
    s_game_online_entry = std::ranges::all_of(checks, [](u32 at) {
      const u32 index = HLE::GetHookByAddress(at);
      return index && std::string_view(HLE::GetHookNameByIndex(index)) == "OmcPlayOnline";
    });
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

// Brawl's GameGlobal::record, and in it one byte for each of the 128 challenges.
constexpr u32 RECORD = 0x9017B640;
constexpr u32 CHALLENGES = 0x1528, CHALLENGES_END = 0x15A8, CHALLENGES_DONE = 0x02020202;

bool AllChallengesDone(const Orca::UX::GuestMemory& memory)
{
  for (u32 offset = CHALLENGES; offset < CHALLENGES_END; offset += 4)
  {
    if (!memory.Valid(RECORD + offset) || memory.Read32(RECORD + offset) != CHALLENGES_DONE)
      return false;
  }
  return true;
}

// The last thing at a boundary: nothing of ours looks at memory again before the game runs on.
// `alone`: no session is open, not even one this boundary opened. `waiting`: no match is being set
// up, loaded or played. `in_match`: from the match scene or the countdown on, where nothing may be
// written.
void KeepOwnUnlocks(const Core::CPUThreadGuard& guard, const Guest& g, bool alone, bool waiting,
                    bool in_match)
{
  auto* const writes = Orca::ProgressWrites();
  if (!writes)
    return;
  Orca::UX::GuardMemory memory(guard);
  const std::string scene = Orca::UX::ReadSceneName(memory);
  // gfSceneManager's process step, readable whenever its scene has a name.
  const u32 step = scene.empty() ? 0 : memory.Read32(memory.Read32(0x805A0060) + 0x288);
  if (scene != "scMemoryChange")
    s_from_controls = scene == "scButton";
  // Also in a room that opened on the boot scene, as every start straight into one does: the save
  // still loads, and it must load over the player's own values. No match can begin there.
  const bool own = scene == "scBoot" ?
                       !in_match :
                       OwnValuesMayReturn(alone, waiting, in_match) &&
                           OwnValuesBelong(scene, step, PendingScene(g), s_from_controls);
  if (own)
    s_own_unlocks.Restore(memory);
  else if (scene == "scBoot")
    s_own_unlocks.LoseTrack();
  if (s_own_unlocks.Uncertain())
    writes->Refuse("the player's own unlocks are uncertain");
  // Must not happen. The two games would differ, so it has to be in the log.
  if (in_match && !alone && !s_unlocks_missing && s_own_unlocks.Loose(memory))
  {
    s_unlocks_missing = true;
    ERROR_LOG_FMT(ROLLBACK, "omc: the player's own unlocks are in a match");
    writes->Refuse("own unlocks in a match");
  }
  auto& system = guard.GetSystem();
  const bool held = s_own_unlocks.Held();
  writes->Unlocks(!held, system.GetCoreTiming().GetTicks(),
                  system.GetSystemTimers().GetTicksPerSecond(), scene == "muMenuMain",
                  !held && AllChallengesDone(memory));
  // Never on the boot scene: the first save can pause there halfway. Nor with a session open: the
  // copy takes a moment, and that session is about to close or to leave the menu.
  const bool can_check = own && alone && scene == "muMenuMain";
  if (can_check)
    Core::CheckpointSessionSave();
  // Taking the initial refusal only consumes its pending text. Never checkpoint
  // on character select or in a room. Other notices keep their usual timing.
  if (can_check || FirstSave::CanShowRefusal(*writes, scene, step, in_match,
                                             Orca::HiddenStart::Active()))
  {
    if (std::string line = Core::TakeSaveNotice(); !line.empty())
      Orca::UX::ShowNotice(std::move(line));
  }
  // The checkpoint above can turn a complete first write into a verified save this frame.
  // Never infer that from a successful write to just one of the session's files.
  if (s_disk_full && !writes->Seeded() && scene == "muMenuMain")
  {
    if (const auto line = s_first_save.MenuNotice(*writes, system.GetCoreTiming().GetTicks(),
                                                 *s_disk_full, Core::WiiSessionWriteFailed(),
                                                 can_check))
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: first start: {}", line->empty() ? "save made" : "no save made");
      if (!line->empty())
        Orca::UX::ShowNotice(std::string(*line));
    }
  }
}

// Whether both places the first save goes to have room for it. One that can't be asked does.
bool DiskFull()
{
  for (const auto root : {Common::FromWhichRoot::Session, Common::FromWhichRoot::Configured})
  {
    std::error_code ec;
    const auto available = Orca::SaveAvailable(StringToPath(Common::RootUserPath(root)), ec);
    if (!ec && available < FirstSave::NEEDED)
      return true;
  }
  return false;
}

// The first start makes the save there is nothing to keep without, out of the player's sight. True:
// this boot is one, so the game's question must stay. Also while a friend's room is already open.
bool MakeFirstSave(const Core::CPUThreadGuard& guard, bool answering)
{
  // Seeded: any file at all was in the player's save folder, or the folder could not be read. Then
  // nothing is created.
  const auto* const writes = Orca::ProgressWrites();
  if (!writes || writes->Seeded())
    return false;
  const Orca::UX::GuardMemory memory(guard);
  const std::string scene = Orca::UX::ReadSceneName(memory);
  if (!s_disk_full)
    s_disk_full = DiskFull();
  const auto now = std::chrono::steady_clock::now();
  if (*s_disk_full)
  {
    // The game's own "continue without saving", as for a run that keeps nothing.
    Orca::UX::ApplyProjectPlusBootSkip(guard);
    Orca::HiddenStart::End();
  }
  else if (s_first_save.Frame(memory, scene, writes->Written(),
                              writes->Writing(guard.GetSystem().GetCoreTiming().GetTicks()),
                              Core::WiiSessionWriteFailed()))
  {
    if (!s_hidden_since)
      s_hidden_since = now;
    Orca::HiddenStart::Begin(*s_hidden_since);
  }
  else
  {
    Orca::HiddenStart::End();
  }
  if (!Orca::HiddenStart::Active() && !s_first_save_over.exchange(true, std::memory_order_relaxed) &&
      s_hidden_since)
  {
    NOTICE_LOG_FMT(ROLLBACK, "omc: first start: visible after {} ms, at {}",
                   std::chrono::duration_cast<std::chrono::milliseconds>(now - *s_hidden_since)
                       .count(),
                   scene);
  }
  if (!answering && s_first_save.Input().value_or(false))
    NOTICE_LOG_FMT(ROLLBACK, "omc: first start: answering the game's save question");
  return true;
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
  s_game_online_entry = false;
  s_own_unlocks = {};
  s_first_save = {};
  s_disk_full.reset();
  s_hidden_since.reset();
  SetFirstSavePending(false);
  s_from_controls = s_unlocks_missing = false;
  LoadWait::Reset();
}

void UnlockBrawl(Orca::UX::GuestMemory& memory, bool stages, OwnUnlocks* own)
{
  // Wait for Project+'s gmCheckChKindUseEnable and Brawl's GameGlobal::record. A save
  // loaded after the first frame can put the old flags back, so check again whenever no
  // session is open. This is Orca's own Brawl save: all challenges done, as P+ players have it.
  const u32 global = memory.Read32(0x805A00E0);
  if (memory.Read32(0x8004F4A0) != 0x38600001 || !memory.Valid(global + 0x24) ||
      memory.Read32(global + 0x24) != RECORD || !memory.Valid(RECORD + 0x15A7))
    return;

  const auto force = [&](u32 offset, u32 mask, u32 forced) {
    const u32 word = memory.Read32(RECORD + offset);
    if ((word & mask) == forced)
      return;
    if (own)
      own->Replace(RECORD + offset, word, mask, forced);
    memory.Write32(RECORD + offset, (word & ~mask) | forced);
  };
  const auto unlock = [&](u32 offset, u32 mask) { force(offset, mask, mask); };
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
  for (u32 offset = CHALLENGES; offset < CHALLENGES_END; offset += 4)
    force(offset, 0xFFFFFFFF, CHALLENGES_DONE);
}

void EnableForTests(bool enabled)
{
  s_enabled_for_tests = enabled;
}

bool MakeFirstSaveForTests(const Core::CPUThreadGuard& guard)
{
  return MakeFirstSave(guard, false) && !s_disk_full.value_or(true);
}

FirstSave& FirstSaveForTests()
{
  return s_first_save;
}

std::optional<bool> FirstSaveInput()
{
  const auto input = s_first_save.Input();
  if (!input || !Orca::HiddenStart::CanAnswer() || Core::WiiSessionWriteFailed())
    return std::nullopt;
  return input;
}

void SetFirstSavePending(bool pending)
{
  s_first_save_over.store(!pending, std::memory_order_relaxed);
  if (!pending)
    Orca::HiddenStart::End();
}

bool FirstSaveAhead()
{
  // The host thread cannot dereference the CPU thread's save tracker during teardown.
  return !s_first_save_over.load(std::memory_order_relaxed) && !Orca::HiddenStart::TimedOut();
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

bool GameHasOnlineEntry()
{
  return s_game_online_entry;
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
  // Run skips an unloaded guest. Release the previous frame's answer even then.
  const bool answering = s_first_save.Input().value_or(false);
  s_first_save.Release();
  bool visited = false;
  Run(guard, [&](Match& match, const Guest& g) {
    visited = true;
    const bool own_game =
        match.HasMenu() && !match.DrivesPacing() && !Rollback::IsResimulating();
    const bool first_save = own_game && MakeFirstSave(guard, answering);
    if (!first_save)
      Orca::HiddenStart::End();
    // Before the first save is written, so that it holds them too.
    if (own_game && !InMatchScene(g))
      Orca::UX::ApplyItemsOffDefault(guard);
    auto* const writes = Orca::ProgressWrites();
    if (writes && (CurrentScene(g, "muMenuMain") || CurrentScene(g, "scSelctCharacter")))
      writes->Menu();
    if (writes && !match.Offline() && !match.DrivesPacing() && !Rollback::IsResimulating() &&
        !InMatchScene(g))
    {
      // A room that opened on the boot scene finds the player's own values there (below). From the
      // next scene on everything is open again, as in every other room.
      Orca::UX::GuardMemory memory(guard);
      UnlockBrawl(memory, true, &s_own_unlocks);
    }
    // Only while no session is open: the other player's game makes no such write.
    if (match.Offline() && !match.DrivesPacing() && !InMatchScene(g))
    {
      Orca::UX::GuardMemory memory(guard);
      UnlockBrawl(memory, true, writes ? &s_own_unlocks : nullptr);
      // Only live menu boots bypass the drop-in save skip. Replays have no menu or offline
      // phase. Finish the boot edits before OnBoundary can open a session.
      if (match.HasMenu() && !Rollback::IsResimulating() && !first_save)
        Orca::UX::ApplyProjectPlusBootSkip(guard);
    }
    if (match.HasMenu() && YouGame::StartedByApp() && !match.DrivesPacing() && match.Offline())
      UpdatePlayOnline(guard, g);
    match.OnBoundary(guard.GetSystem(), g);
    SetMatchCode(guard.GetSystem(), g, match.DrivesPacing());
    KeepOwnUnlocks(guard, g, match.Offline() && !match.DrivesPacing(), match.BetweenMatches(),
                   match.DrivesPacing() || Rollback::IsResimulating() || InMatchScene(g));
  });
  const Match* const match = ActiveMatch();
  if (!visited || !match || match->Finished() || match->DrivesPacing())
  {
    s_first_save.Release();
    Orca::HiddenStart::End();
  }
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
