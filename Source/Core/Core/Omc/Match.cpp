// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Match.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/ScopeGuard.h"
#include "Core/Core.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/LoadWait.h"
#include "Core/Omc/MatchState.h"
#include "Core/Omc/RoomSwitch.h"
#include "Core/Omc/TeamSetup.h"
#include "Core/Omc/YouGameMatch.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/PPlusSave.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Rollback/Harness.h"
#include "Core/Rollback/RegionFile.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"
#include "Core/WiiRoot.h"
#include "VideoCommon/Fifo.h"
#include "omc/brawl_pplus0_addr.h"
#include "omc/fingerprint.h"

namespace Omc
{
namespace
{
// Diagnostic only. The first successful barrier is shared by live matches and offline replays.
void DumpRegionsOnce(Core::System& system)
{
  static bool attempted = false;
  const std::string path = EnvVar("YG_REGION_DUMP");
  if (path.empty() || std::exchange(attempted, true))
    return;
  std::string error, dump;
  if (!Rollback::RegionFile::ResolveActive(system, &error, &dump))
    ERROR_LOG_FMT(ROLLBACK, "YG_REGION_DUMP: {}", error);
  else if (!File::WriteStringToFile(path, dump))
    ERROR_LOG_FMT(ROLLBACK, "YG_REGION_DUMP: could not write {}", path);
}

// No match: one file, and the emulator closes.
class FolderFingerprint final : public Match
{
public:
  FolderFingerprint(const std::string& folder, const std::string& out)
  {
    std::array<u8, 32> print;
    if (omc_fp_folder(OMC_BPP0_PROFILE, omc_bpp0_fp_rules, folder.c_str(), nullptr, nullptr,
                      print.data()) == 0)
    {
      File::WriteStringToFile(out, fmt::format("{:02x}", fmt::join(print, "")));
    }
    m_finished = true;
  }

private:
  bool Prepare(Core::System&, const Guest&, u32) override { return false; }
  bool AtStart(Core::System&, const Guest&) override { return false; }
  void NextFrame(Core::System&, const Guest&) override {}
  void Left() override {}
};
}  // namespace

std::unique_ptr<Match> MakeFolderFingerprint(const std::string& folder, const std::string& out)
{
  return std::make_unique<FolderFingerprint>(folder, out);
}

Orca::Perf::Boundary SpeedBoundary(const SpeedFacts& facts)
{
  Orca::Perf::Boundary boundary;
  // An omc rollback re-runs its frames with Rollback::IsResimulating (RingPort), and omc has no
  // catch-up: every other frame runs for the first time in real time.
  boundary.first_run = !facts.resimulating;
  // The waiting phase can report menu progress. Keep it excluded from match work and test
  // slowdowns. Setup and countdown still contribute neither work nor pictures to the meter.
  const bool realtime = facts.live && !facts.over && !facts.finished && !facts.unthrottled;
  boundary.excluded = !realtime || !facts.running;
  boundary.menu = realtime && facts.waiting;
  boundary.hidden = facts.hidden;
  boundary.held = facts.held;
  boundary.held_frames = facts.held_frames;
  boundary.peers = facts.peers;
  boundary.rerun_total = facts.rerun_total;
  // paused_total stays 0: an omc match has no pause of its own (the pause screen is a game frame
  // like any other, and Orca's solo pause is OnlineMatch's), so nothing keeps a paused total.
  return boundary;
}

std::string EnvVar(const char* name)
{
  const char* value = std::getenv(name);
  return value ? value : "";
}

u32 TestEndFrame()
{
  // Card kits may end a test early. This never overrides game rules or input.
  if (EnvVar("ORCA_TEST_COMMANDS") != "1")
    return 0;
  const std::string value = EnvVar("ORCA_TEST_END_AT_FRAME");
  int frame = 0;
  const auto end = value.data() + value.size();
  const auto [ptr, error] = std::from_chars(value.data(), end, frame);
  if (error != std::errc{} || ptr != end || frame < OMC_BPP0_START_FRAME)
    return 0;
  return static_cast<u32>(frame);
}

namespace
{
std::string s_replay_in, s_replay_out;
// What Active() made, once made (Made).
std::atomic<Match*> s_made{nullptr};
}

void UseReplay(std::string in, std::string out)
{
  s_replay_in = std::move(in);
  s_replay_out = std::move(out);
}

bool ReplayOpenedByPlayer()
{
  return !s_replay_in.empty();
}

bool ReplayAsked()
{
  return !s_replay_in.empty() || !EnvVar("OMC_REPLAY").empty();
}

static bool MeshMode(std::string_view mode)
{
  return mode == "teams" || mode == "2v2" || mode == "ffa";
}

bool MeshRequested()
{
  const char* mesh = std::getenv("OMC_MESH");
  return EnvVar("OMC_WIRE") == "OMC1" || (mesh && *mesh) || MeshMode(EnvVar("OMC_MODE"));
}

bool LiveRequested()
{
  return MeshRequested() || !EnvVar("OMC_JOIN").empty() || !EnvVar("OMC_HOST").empty() ||
         !EnvVar("OMC_SECRET").empty() || !EnvVar("OMC_MENU").empty();
}

LivePath SelectLivePath(bool script)
{
  if (script)
    return LivePath::Script;
  // Active() can run before the embedded frontend installs its writer.
  if (Orca::Bridge::Enabled() && EnvVar("OMC_POOL").starts_with("omc-1:") && YouGame::ArmedByBuild())
  {
    // Even a partial direct handoff must fail closed, never mint a replacement in the finder.
    for (const auto* name : {"OMC_MESH", "OMC_TICKET", "OMC_IDENTITY"})
    {
      if (const char* value = std::getenv(name); value && *value)
        return LivePath::DirectMesh;
    }
    return LivePath::HostedMesh;
  }
  return MeshRequested() ? LivePath::DirectMesh : LivePath::Standard;
}

unsigned DeclarationCount(std::string_view value)
{
  return value.size() == 1 && value[0] >= '1' && value[0] <= '4' ? value[0] - '0' : 0;
}

MeshDeclaration LaunchDeclaration()
{
  const auto mode = EnvVar("OMC_MODE");
  return {MeshMode(mode) ? mode : "", EnvVar("OMC_ENGINE_RELEASE"),
          DeclarationCount(EnvVar("OMC_K")), DeclarationCount(EnvVar("OMC_MIN")),
          DeclarationCount(EnvVar("OMC_MAX_LOCAL")), DeclarationCount(EnvVar("OMC_SEATS"))};
}

HostedRoom HostedRoom::Launch()
{
  return {EnvVar("ORCA_ROOM"), EnvVar("OMC_POOL"), LaunchDeclaration(), SelectLivePath(false)};
}

Match* Match::Active()
{
  // Lives as long as the process.
  static Match* const match = []() -> Match* {
    if (FollowRequested())
      return MakeFollow().release();
    if (!s_replay_in.empty())
      return MakeReplay(s_replay_in, s_replay_out).release();
    if (const std::string in = EnvVar("OMC_REPLAY"); !in.empty())
      return MakeReplay(in, EnvVar("OMC_OUT")).release();
    if (LiveRequested())
    {
      return CreateLive();
    }
    if (const std::string folder = EnvVar("OMC_FP"); !folder.empty())
      return MakeFolderFingerprint(folder, EnvVar("OMC_OUT")).release();
    // A build that declares the shared pool, however it was started: the menu, armed and closed.
    if (YouGame::ArmedByBuild())
      return CreateLive();
    return nullptr;
  }();
  if (match)
    s_made.store(match, std::memory_order_release);
  return match;
}

Match* Match::Made()
{
  return s_made.load(std::memory_order_acquire);
}

void Match::ResetForBoot()
{
  End();
  m_finished = false;
  m_feeds_gpu = false;
  m_no_pause_applied = false;
  m_start_memory = false;
  m_results_shown = false;
  m_own_costumes = {};
  m_own_players.reset();
  m_own_rules.reset();
  m_own_menu.reset();
  m_setup = {};
  m_pads = {};
}

u32 Match::OnMatchSetup(Core::System& system, const Guest& g, u32 stage_kind)
{
  // Prepare can wait for remote picks before the phase changes to SetUp.
  m_preparing = true;
  const Common::ScopeGuard prepared([this] { m_preparing = false; });
  if (m_phase != Phase::Waiting || !Prepare(system, g, stage_kind))
    return stage_kind;
  RestoreCostumes(g, m_own_costumes);
  const bool multi = m_setup.init_block[OMC_BPP0_MODE_TEAMS - OMC_BPP0_MODE_INIT] != 0 ||
                     std::popcount(PlayedPorts(m_setup)) > 2;
  // Only singles allow a local fallback. Team admission requires every agreed file.
  if (!multi)
  {
    for (omc_bpp0_port& port : m_setup.ports)
    {
      const u8 loadable = LoadableCostume(g, port.character, port.costume);
      // A costume this game doesn't list loads a different file than the other game does; say so.
      if (loadable != port.costume)
      {
        NOTICE_LOG_FMT(ROLLBACK, "omc: costume {} of character {:#x} isn't in this game's list; loading {}",
                       port.costume, port.character, loadable);
      }
      port.costume = loadable;
    }
  }
  m_own_players = ReadSelectedPlayers(g);
  // The last moment the session's save is only the player's.
  Core::CheckpointSessionSave();
  if (HasMenu() && !m_own_menu)
    m_own_menu = ReadOwnMatchMenu(g, m_setup);
  if (!m_own_rules)
    m_own_rules = ReadOwnRules(g, Orca::ProgressWrites() != nullptr);
  m_results_shown = false;
  if (auto* writes = Orca::ProgressWrites())
    writes->Setup(m_own_rules.has_value());
  if (!WriteMatchSetup(g, m_setup, &m_own_costumes) && multi)
  {
    Left();
    return stage_kind;
  }
  m_seed_failed = false;
  m_phase = Phase::SetUp;
  NOTICE_LOG_FMT(ROLLBACK, "omc: match set up (stage {:#x}, the game's own {:#x})",
                 StageKind(m_setup), stage_kind);
  return StageKind(m_setup);
}

void Match::OnStageFile(const Guest& g)
{
  if (m_phase == Phase::SetUp || m_phase == Phase::Started)
    PinSubstage(g, m_setup, true);
}

void Match::OnStageCreate(const Guest& g)
{
  if (m_phase == Phase::SetUp)
  {
    m_seed_failed = !WriteMatchStart(g, m_setup, m_start_memory, OMC_BPP0_STAGE_START);
    m_phase = Phase::Started;
  }
  else if (m_phase == Phase::Started)
  {
    if (!SeedMatch(g, m_setup, m_start_memory, OMC_BPP0_STAGE_RESEED))
      m_seed_failed = true;
    PinSubstage(g, m_setup, false);
  }
}

void Match::RestoreOwnSettings(const Guest& g, bool keep_menu)
{
  if (!keep_menu && m_own_menu)
  {
    WriteOwnMatchMenu(g, *m_own_menu);
    m_own_menu.reset();
  }
  RestoreCostumes(g, m_own_costumes);
  if (m_own_players)
    WriteSelectedPlayers(g, *std::exchange(m_own_players, std::nullopt));
  if (m_own_rules)
  {
    const OwnRules own = *std::exchange(m_own_rules, std::nullopt);
    WriteOwnRules(g, own);
    if (auto* writes = Orca::ProgressWrites())
    {
      const auto restored = ReadOwnRules(g, true);
      if (!restored || restored->rule != own.rule || restored->items != own.items ||
          restored->hazards_off != own.hazards_off || restored->screen != own.screen)
        writes->Refuse("failed to restore player settings");
      writes->Restored();
    }
    NOTICE_LOG_FMT(ROLLBACK, "omc: own rules back ({} stocks, {} min, items {}, hazards {})",
                   own.rule[0x04], own.rule[0x08], own.items, own.hazards_off ? "off" : "on");
  }
  m_results_shown = false;
}

bool Match::OnLoopTop(Core::System& system, const Guest& g)
{
  // Once, however the match ended. No rollback or rebuild runs after End, so nothing brings
  // the words back, and the game's next match sets its own rule.
  const auto clear_no_pause = [&] {
    if (!(m_no_pause && DrivesPacing()) && std::exchange(m_no_pause_applied, false))
      ClearNoPause(g);
  };
  clear_no_pause();
  // An abandoned load can return directly to a menu without a barrier or results.
  if (m_own_menu && (m_phase == Phase::SetUp || m_phase == Phase::Started) && !KeepMatchMenu() &&
      !MatchScenePending(g) && (CurrentScene(g, "scSelctCharacter") ||
                               CurrentScene(g, "muMenuMain") || CurrentScene(g, "scSelStage")))
    End();
  if (m_phase == Phase::Waiting)
  {
    if (auto* writes = Orca::ProgressWrites())
      writes->End();
    // Back to the player's own picks, after the results screen and before the character screen.
    const bool keep_menu = m_own_menu && KeepMatchMenu();
    if (!m_own_players && !m_own_rules && (!m_own_menu || keep_menu))
      return false;
    if (CurrentScene(g, "scVsResult"))
    {
      m_results_shown = true;
    }
    else if (m_results_shown || CurrentScene(g, "scSelctCharacter") ||
             CurrentScene(g, "muMenuMain") ||
             (m_own_menu && !keep_menu && CurrentScene(g, "scSelStage")))
    {
      RestoreOwnSettings(g, keep_menu);
    }
    return false;
  }
  const bool in_match = InMatchScene(g);
  if (m_phase == Phase::SetUp)
  {
    if (!in_match && !MatchScenePending(g))
      return false;
    m_seed_failed = !WriteMatchStart(g, m_setup, m_start_memory, OMC_BPP0_LOOP_START);
    m_phase = Phase::Started;
  }
  if (!in_match)
  {
    if (DrivesPacing())
    {
      End();
      Left();
      clear_no_pause();
    }
    return false;
  }
  if (m_phase == Phase::Started)
  {
    if (!AtBarrier(g))
      return false;
    // scMelee can reload the empty player records' defaults after WriteMatchStart.
    // Restore the agreed controls before either side samples the loaded match, every game.
    const bool layouts = WritePadLayouts(g, m_setup);
    if (!layouts || !AtStart(system, g))
    {
      if (!layouts)
        LayoutWriteFailed();
      End();
      return false;
    }
    DumpRegionsOnce(system);
    for (u32 port = 0; port < 4; ++port)
      std::memcpy(m_pads[port].data(), m_setup.countdown_pad[port], OMC_BPP0_PAD_BYTES);
    BeginCountdown();
    if (auto* writes = Orca::ProgressWrites())
      writes->Countdown();
    m_feeds_gpu = FeedsGpuEveryFrame(m_setup);
  }
  // Files the last frame asked for are there before the next one runs, on every build.
  if (m_phase == Phase::Running && LoadWait::Wait(system, g))
    return true;
  // After any rollback or Whole rebuild, before the first pad read. Keep the filtered copy
  // for OnPadThread too. The session and its recovery history retain the original inputs.
  if (m_no_pause)
  {
    ApplyNoPause(g, m_pads, Running() && !m_no_quit ? PlayedPorts(m_setup) : 0);
    m_no_pause_applied = true;
  }
  WritePads(g, m_pads);
  StopPadQueue(g);
  return false;
}

void Match::OnPadThread(Core::System& system, const Guest& g)
{
  if (DrivesPacing())
    WritePads(g, m_pads);
  if (m_phase != Phase::Running)
    Idle(system, g, false);
}

void Match::OnBoundary(Core::System& system, const Guest& g)
{
  if (m_finished)
    return;
  // This machine's speed: the frame that just ended, before anything steps (as OnlineMatch does).
  SpeedFacts facts = Speed();
  facts.waiting = Waiting();
  facts.running = m_phase == Phase::Running;
  facts.finished = m_finished;
  facts.resimulating = Rollback::IsResimulating();
  facts.unthrottled = Core::GetIsThrottlerTempDisabled();
  facts.hidden = !Orca::UX::HostVisible();
  facts.held = Rollback::LastFrameHeldMs() > 0;
  facts.held_frames = Rollback::LastFrameHeldFrames();
  Orca::Perf::Boundary boundary = SpeedBoundary(facts);
  boundary.local = boundary.menu && LocalGame();
  // The frame timing log's frame (test only): the harness's, which omc's own lines name too.
  boundary.frame = Rollback::Harness::ShownFrame();
  Orca::Perf::OnBoundary(boundary);
  // Before the state is saved, re-run frames too.
  if (m_feeds_gpu && DrivesPacing())
    system.GetFifo().RunGpuAtFrameBoundary();
  if (StartingGameplay(g))
  {
    // Nobody plays these ports: unplugged.
    for (auto& pad : m_pads)
    {
      pad.fill(0);
      pad[0x38] = 0xFF;
    }
    m_phase = Phase::Running;
    NOTICE_LOG_FMT(ROLLBACK, "omc: game frame {}, first input (harness frame {})", GameFrame(g),
                   Rollback::Harness::ShownFrame());
  }
  if (m_phase == Phase::Running)
    NextFrame(system, g);
  else
    Idle(system, g, true);
}

u64 Match::ReadL1(const Guest& g, omc_bpp0_l1* l1) const
{
  MatchState state;
  const u64 hash = ReadL1(g, &state);
  *l1 = state.base;
  return hash;
}

u64 Match::ReadL1(const Guest& g, MatchState* state) const
{
  *state = {};
  if (omc_bpp0_l1_from_ram(&state->base, &m_setup, Guest::ReadFn, const_cast<Guest*>(&g)) != 0)
    ERROR_LOG_FMT(ROLLBACK, "omc: the game's state could not be read at {}", GameFrame(g));
  const u32 mask = PlayedPorts(m_setup);
  state->count = std::min<u8>(m_l1_limit, static_cast<u8>(std::popcount(mask)));
  if (state->count <= 2)
    return state->Hash();

  // The frozen bpp0 reader stops at two slots. Use its same entry and
  // pointer rules for the remaining occupied ports, including gaps.
  for (auto& fighter : state->extra)
    fighter.instance = 0xff;
  const u32 entries = g.U32(OMC_BPP0_FT_ENTRIES);
  const u32 count = std::min<u32>(state->count, g.U32(OMC_BPP0_FT_ENTRIES + 4));
  for (u32 i = 0; i < count; ++i)
  {
    const u32 entry = entries + i * OMC_BPP0_FT_ENTRY_SIZE;
    const u32 port = g.U32(entry + 0x58);
    if (port >= 4 || !(mask & (1u << port)) || g.U32(entry + 4) == 0xffffffff)
      continue;
    const int slot = std::popcount(mask & ((1u << port) - 1));
    if (slot < 2 || state->Fighter(slot).found)
      continue;
    auto& f = state->Fighter(slot);
    f.found = 1;
    f.instance = g.U8(entry + 0x0a);
    const u32 data = g.U32(g.U32(entry + 0x28));
    f.damage = g.U32(data + 0x24);
    f.stocks = g.U32(data + 0x34);
    if (f.instance > 3)
      continue;
    const u32 modules = g.U32(g.U32(g.U32(entry + 0x34 + 8 * f.instance) + 0x60) + 0xd8);
    const u32 position = g.U32(modules + 0x0c);
    f.x = g.U32(position + 0x0c);
    f.y = g.U32(position + 0x10);
    f.status_kind = g.U32(g.U32(modules + 0x70) + 0x34);
  }
  return state->Hash();
}
}  // namespace Omc
