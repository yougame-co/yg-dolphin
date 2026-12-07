// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Takes one Project+ match through its start and its frames for the Open Match Contract: a record
// played alone (Replay.cpp) or a match against another build (Live.cpp). The environment says which:
//
//   OMC_REPLAY=<in.omr>    plays a record with no network and no rollback (kit tests C2 and C3)
//   OMC_JOIN=<code>        joins a match another build hosts
//   OMC_HOST=<udp port>    hosts one; the log has its code (0: any free port)
//   OMC_SECRET=<hex>       a matchmaker's go (omc-client -matchmade), with OMC_MACHINE,
//                          OMC_UDP_PORT, OMC_PEERS, OMC_RELAY, OMC_RELAY_KEY, OMC_TICKET_ID
//   OMC_MENU=1             asks the player which, in the game (JoinPanel.h); Escape opens it again
//   OMC_OUT=<out.omr>      this build's record of the match
//   OMC_FP=<folder>        writes the folder's gameplay fingerprint to OMC_OUT (kit test C8)
//
// Replays only:
//   OMC_PROOF=1            also every frame's fighter memory, to name the first thing that differs
// Live matches only:
//   OMC_RECORD=<in.omr>    plays the inputs recorded there (kit test C4), not a person's
//   OMC_PORT=<n>           which recorded port, from 0
//   OMC_DELAY=<frames>     a person's input delay
//
// A match starts at the next Versus match the game sets up.

#pragma once

#include <memory>
#include <optional>
#include <string>

#include "Common/CommonTypes.h"
#include "Core/Omc/BrawlMatch.h"

namespace Core
{
class System;
}

namespace Omc
{
class Guest;

class Match
{
public:
  // What the environment asks for; nullptr when nothing. Any thread, always the same answer.
  static Match* Active();

  virtual ~Match() = default;

  // The Versus setup is about to run; returns its stage kind (the function's second argument).
  u32 OnMatchSetup(Core::System& system, const Guest& g, u32 stage_kind);
  void OnStageFile(const Guest& g);
  void OnStageCreate(const Guest& g);
  // True: the game must wait for a load before it runs the frame (LoadWait.h).
  bool OnLoopTop(Core::System& system, const Guest& g);
  void OnPadThread(Core::System& system, const Guest& g);
  // Between two frames, where a rollback saves and loads.
  void OnBoundary(Core::System& system, const Guest& g);
  // One logic step per loop pass, from the barrier to the end.
  bool DrivesPacing() const { return m_phase == Phase::Countdown || m_phase == Phase::Running; }
  // Nothing more to do: the emulator closes.
  bool Finished() const { return m_finished; }

protected:
  // Fills m_setup with the match to play. False: leave this match alone.
  virtual bool Prepare(Core::System& system, const Guest& g, u32 stage_kind) = 0;
  // The match is at its start: apply the start values. False: gives the match up.
  virtual bool AtStart(Core::System& system, const Guest& g) = 0;
  // Before every frame from the first with inputs: the frame before it has run. Sets m_pads.
  virtual void NextFrame(Core::System& system, const Guest& g) = 0;
  // Also outside a match. `boundary`: between two frames, as for NextFrame.
  virtual void Idle(Core::System&, const Guest&, bool /*boundary*/) {}
  // The game left the match.
  virtual void Left() = 0;

  void End() { m_phase = Phase::Waiting; }
  // No match is loading or running.
  bool Waiting() const { return m_phase == Phase::Waiting; }
  u64 ReadL1(const Guest& g, omc_bpp0_l1* l1) const;

  omc_bpp0_setup m_setup{};
  Pads m_pads{};
  bool m_finished = false;

private:
  enum class Phase
  {
    Waiting,
    SetUp,
    Started,
    Countdown,
    Running,
  };
  Phase m_phase = Phase::Waiting;
  std::optional<SelectedPlayers> m_own_players;  // until the match and its results are over
  bool m_results_shown = false;
  bool m_feeds_gpu = false;
};

std::string EnvVar(const char* name);

std::unique_ptr<Match> MakeReplay(const std::string& in, const std::string& out);
std::unique_ptr<Match> MakeLive();
std::unique_ptr<Match> MakeFolderFingerprint(const std::string& folder, const std::string& out);
}  // namespace Omc
