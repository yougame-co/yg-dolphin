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
//   OMC_WIRE=OMC1       trusted launcher mesh handoff (OMC_MESH, OMC_TICKET, OMC_IDENTITY)
//   OMC_MENU=1             asks the player which, in the game (JoinPanel.h); Escape opens it again
//   OMC_OUT=<out.omr>      this build's record of the match. Unset in a copy the YouGame app started
//                          (YOUGAME_STDIO=1): every match's record, under the app's data folder
//                          (Records.h)
//   OMC_FP=<folder>        writes the folder's gameplay fingerprint to OMC_OUT (kit test C8)
//
// Replays only:
//   OMC_PROOF=1            also every frame's fighter memory, to name the first thing that differs
// Live matches only:
//   OMC_RECORD=<in.omr>    plays the inputs recorded there (kit test C4), not a person's
//   OMC_PORT=<n>           which recorded port, from 0
//   OMC_DELAY=<frames>     a person's input delay; unset, it is picked from the round trip as
//                          the match starts (OMC1: the slowest peer's)
//
// --omc-replay=<in.omr> (MainNoGUI, Records.h) plays a record as OMC_REPLAY does, with no variable.
//
// A match starts at the next Versus match the game sets up.

#pragma once

#include <atomic>
#include <memory>
#include <optional>
#include <string>

#include "Common/CommonTypes.h"
#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/OnlineModes.h"
#include "Core/Orca/Perf.h"

namespace Core
{
class System;
}

namespace Omc
{
class Guest;
struct MatchState;
struct MeshDeclaration;

// What a boundary knows about the frame that just ended, for this machine's speed (Orca/Perf.h).
struct SpeedFacts
{
  // From the match (Match::Speed).
  bool live = false;     // played in real time against another build; a replay only plays back
  bool over = false;     // its end is under way: the result is in, or the other side is gone
  int peers = 0;         // remote players still in it
  u64 rerun_total = 0;   // rollback re-run frames so far
  // From Match::OnBoundary.
  bool waiting = false;  // Phase::Waiting, before setup or countdown
  bool running = false;  // Phase::Running: the frames with inputs
  bool finished = false;
  // From the core.
  bool resimulating = false;  // Rollback::IsResimulating: a rollback's re-run
  bool unthrottled = false;   // Core::GetIsThrottlerTempDisabled
  bool hidden = false;        // the page hid the game
  bool held = false;          // the game held the shown frame past one video frame (a load)
  int held_frames = 0;
};
// Only live, running frames count toward match work. Waiting frames can report menu fps.
Orca::Perf::Boundary SpeedBoundary(const SpeedFacts& facts);

class Match
{
public:
  // What the environment asks for; nullptr when nothing. Any thread, always the same answer.
  static Match* Active();
  // What Active() made, once it has been asked (the boot asks: HLE's PatchFixedFunctions); nullptr
  // before then, or when it makes none. Never constructs a match. Any thread.
  static Match* Made();
  // CPU thread, even when no further frame will run. Never constructs a match.
  static void OnEmulationStop();

  virtual ~Match() = default;
  virtual void StopReplay() {}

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
  u64 ReadL1(const Guest& g, omc_bpp0_l1* l1) const;
  u64 ReadL1(const Guest& g, MatchState* state) const;
  // The embedded frontend may reject a busy request immediately. Only Idle can accept it.
  bool BetweenMatches() const { return !m_preparing && Waiting(); }
  virtual bool GuestLost() const { return false; }
  bool Running() const { return m_phase == Phase::Running; }
  bool StartingGameplay(const Guest& g) const
  {
    return m_phase == Phase::Countdown && GameFrame(g) + 1 >= m_setup.start_frame;
  }
  // Nothing more to do: the emulator closes.
  bool Finished() const { return m_finished; }
  // The online menu (JoinPanel) is this copy's way into a match.
  virtual bool HasMenu() const { return false; }
  // A mode picked in the game's Online menu, in a copy with the menu: Find a match in it, as if
  // pressed. The default is Online -> Casual (UNRANKED). Any thread.
  virtual void FindFromMenu(OnlineSearch search = {}) {}
  // No online session is open, so this copy's memory may differ from another player's.
  virtual bool Offline() const { return false; }
  // The player's own game runs while the live menu waits for an opponent. CPU thread only.
  bool LocalGame() const { return HasMenu() && Offline() && BetweenMatches() && !Finished(); }

protected:
  // Fills m_setup with the match to play. False: leave this match alone.
  virtual bool Prepare(Core::System& system, const Guest& g, u32 stage_kind) = 0;
  virtual void LayoutWriteFailed() {}
  // The match is at its start: apply the start values. False: gives the match up.
  virtual bool AtStart(Core::System& system, const Guest& g) = 0;
  // Before every frame from the first with inputs: the frame before it has run. Sets m_pads.
  virtual void NextFrame(Core::System& system, const Guest& g) = 0;
  // Also outside a match. `boundary`: between two frames, as for NextFrame.
  virtual void Idle(Core::System&, const Guest&, bool /*boundary*/) {}
  // The game left the match.
  virtual void Left() = 0;
  // Fills SpeedFacts' match fields; by default not live (a replay, a fingerprint).
  virtual SpeedFacts Speed() const { return {}; }

  // A new boot has its own guest memory, selections and frame sequence.
  void ResetForBoot();
  void RestoreOwnSettings(const Guest& g, bool keep_menu = false);
  // A pairing that is still deciding or playing the next game keeps its agreement.
  virtual bool KeepMatchMenu() const { return false; }
  void BeginCountdown() { m_phase = Phase::Countdown; }
  void End() { m_phase = Phase::Waiting; }
  // A voided one-shot attempt cannot return to play on a later boundary.
  void AbortAttempt()
  {
    End();
    m_finished = true;
  }
  // No match is loading or running.
  bool Waiting() const { return m_phase == Phase::Waiting; }

  omc_bpp0_setup m_setup{};
  // Unversioned replays hash at most the two original bpp0 fighter slots.
  u8 m_l1_limit = 4;
  Pads m_pads{};
  bool m_start_memory = false;  // OMC0 HELLO agreement or the recording, before stage creation
  bool m_seed_failed = false;
  bool m_no_quit = false;  // Ranked disables the quit chord too.
  bool m_no_pause = false;  // OMC0 only, decided at START from the two builds' HELLOs
  bool m_finished = false;

private:
  static Match* CreateLive();
  enum class Phase
  {
    Waiting,
    SetUp,
    Started,
    Countdown,
    Running,
  };
  std::atomic<Phase> m_phase{Phase::Waiting};
  std::atomic<bool> m_preparing = false;
  CostumeTables m_own_costumes;
  std::optional<SelectedPlayers> m_own_players;  // until the match and its results are over
  std::optional<OwnRules> m_own_rules;  // the same; kept from before the first of back-to-back matches
  std::optional<OwnMatchMenu> m_own_menu;
  bool m_no_pause_applied = false;  // the game holds ApplyNoPause's words
  bool m_results_shown = false;
  bool m_feeds_gpu = false;
};

std::string EnvVar(const char* name);
// OMC0 test seats only. Zero means no offer.
u32 TestEndFrame();
// Plays `in` as OMC_REPLAY would, its result to `out`, before any variable. Main thread, before the
// first Match::Active().
void UseReplay(std::string in, std::string out);
// This run plays a record back (UseReplay or OMC_REPLAY), never a match.
bool ReplayAsked();
// The player opened that record (UseReplay): they watch it, and can pause it.
bool ReplayOpenedByPlayer();
// A live OMC caster still owns the product replay sink, but never joins the drop-in session.
bool FollowRequested();
std::unique_ptr<Match> MakeFollow();
// A mode declaration also requests four controller ports before a room has committed.
bool MeshRequested();
// Direct match or menu requested by the launch, before Match::Active constructs anything.
bool LiveRequested();
enum class LivePath
{
  Standard,
  HostedMesh,
  DirectMesh,
  Script,
};
LivePath SelectLivePath(bool script);
MeshDeclaration LaunchDeclaration();

std::unique_ptr<Match> MakeReplay(const std::string& in, const std::string& out);
std::unique_ptr<Match> MakeFolderFingerprint(const std::string& folder, const std::string& out);
}  // namespace Omc
