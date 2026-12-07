// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Match.h"

#include <array>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/LoadWait.h"
#include "Core/System.h"
#include "VideoCommon/Fifo.h"
#include "omc/fingerprint.h"

namespace Omc
{
namespace
{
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

std::string EnvVar(const char* name)
{
  const char* value = std::getenv(name);
  return value ? value : "";
}

Match* Match::Active()
{
  // Lives as long as the process.
  static Match* const match = []() -> Match* {
    if (const std::string in = EnvVar("OMC_REPLAY"); !in.empty())
      return MakeReplay(in, EnvVar("OMC_OUT")).release();
    if (!EnvVar("OMC_JOIN").empty() || !EnvVar("OMC_HOST").empty() ||
        !EnvVar("OMC_SECRET").empty() || !EnvVar("OMC_MENU").empty())
    {
      return MakeLive().release();
    }
    if (const std::string folder = EnvVar("OMC_FP"); !folder.empty())
      return MakeFolderFingerprint(folder, EnvVar("OMC_OUT")).release();
    return nullptr;
  }();
  return match;
}

u32 Match::OnMatchSetup(Core::System& system, const Guest& g, u32 stage_kind)
{
  if (m_phase != Phase::Waiting || !Prepare(system, g, stage_kind))
    return stage_kind;
  for (omc_bpp0_port& port : m_setup.ports)
    port.costume = LoadableCostume(g, port.character, port.costume);
  m_own_players = ReadSelectedPlayers(g);
  m_results_shown = false;
  WriteMatchSetup(g, m_setup);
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
    WriteMatchStart(g, m_setup);
    m_phase = Phase::Started;
  }
  else if (m_phase == Phase::Started)
  {
    SeedMatch(g, m_setup);
    PinSubstage(g, m_setup, false);
  }
}

bool Match::OnLoopTop(Core::System& system, const Guest& g)
{
  if (m_phase == Phase::Waiting)
  {
    // Back to the player's own picks, after the results screen and before the character screen.
    if (!m_own_players)
      return false;
    if (CurrentScene(g, "scVsResult"))
      m_results_shown = true;
    else if (m_results_shown || CurrentScene(g, "scSelctCharacter"))
      WriteSelectedPlayers(g, *std::exchange(m_own_players, std::nullopt));
    return false;
  }
  const bool in_match = InMatchScene(g);
  if (m_phase == Phase::SetUp)
  {
    if (!in_match && !MatchScenePending(g))
      return false;
    WriteMatchStart(g, m_setup);
    m_phase = Phase::Started;
  }
  if (!in_match)
  {
    if (DrivesPacing())
    {
      End();
      Left();
    }
    return false;
  }
  if (m_phase == Phase::Started)
  {
    if (!AtBarrier(g))
      return false;
    if (!AtStart(system, g))
    {
      End();
      return false;
    }
    for (u32 port = 0; port < 4; ++port)
      std::memcpy(m_pads[port].data(), m_setup.countdown_pad[port], OMC_BPP0_PAD_BYTES);
    m_phase = Phase::Countdown;
    m_feeds_gpu = FeedsGpuEveryFrame(m_setup);
  }
  // Files the last frame asked for are there before the next one runs, on every build.
  if (m_phase == Phase::Running && LoadWait::Wait(system, g))
    return true;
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
  // Before the state is saved, re-run frames too.
  if (m_feeds_gpu && DrivesPacing())
    system.GetFifo().RunGpuAtFrameBoundary();
  if (m_phase == Phase::Countdown && GameFrame(g) + 1 >= m_setup.start_frame)
  {
    // Nobody plays these ports: unplugged.
    for (auto& pad : m_pads)
    {
      pad.fill(0);
      pad[0x38] = 0xFF;
    }
    m_phase = Phase::Running;
    NOTICE_LOG_FMT(ROLLBACK, "omc: game frame {}, first input", GameFrame(g));
  }
  if (m_phase == Phase::Running)
    NextFrame(system, g);
  else
    Idle(system, g, true);
}

u64 Match::ReadL1(const Guest& g, omc_bpp0_l1* l1) const
{
  if (omc_bpp0_l1_from_ram(l1, &m_setup, Guest::ReadFn, const_cast<Guest*>(&g)) != 0)
    ERROR_LOG_FMT(ROLLBACK, "omc: the game's state could not be read at {}", GameFrame(g));
  return omc_bpp0_l1_hash(l1);
}
}  // namespace Omc
