// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Menu-only previews of remote picks. TeamSelect has one cursor per remote
// port. The 1v1 entry points keep the original host/P1 and guest/P2 mapping.
// Until all local tokens are down, the remote hands preview their picks. If
// no preview arrives they place stand-ins. Only final proposals enter SETUP.

#pragma once

#include <array>
#include <optional>
#include <utility>

#include "Common/CommonTypes.h"
#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Peers.h"
#include "Core/Omc/Picks.h"
#include "Core/Orca/Games/Brawl/Queue.h"
#include "InputCommon/GCPadStatus.h"

namespace Omc
{
class Guest;

namespace SecondSeat
{
// Live 1v1 proposals and the host's setup put the host on P1 and the guest on P2. Each
// machine still reads its own controller from Dolphin's first mapping.
struct Ports
{
  u8 own = 0;
  u8 other = 1;
};

constexpr Ports SelectPorts(bool host)
{
  return host ? Ports{0, 1} : Ports{1, 0};
}

// The select's id for no character and for Random (Selch_SelectNone, Selch_Random).
constexpr u32 NO_CHARACTER = 0x28, RANDOM = 0x29;
// The old stand-in waits this long after this player's token is down, for a pick to come.
constexpr u32 STAND_IN_AFTER = 90;

// The other player's pick in the select's own terms: their character's square, the costume's place in
// its list, and where the square is.
struct Target
{
  u32 slot = NO_CHARACTER;
  u32 costume = 0;
  float x = 0, y = 0;
  bool operator==(const Target&) const = default;
};

struct State
{
  u32 frames = 0;           // on this select
  u32 own_down = 0;         // frames this player's token has been down
  std::optional<Target> target;  // the pick being shown
  bool steering = false;
  Orca::UX::Queue::OwnSteer steer;
};

// One frame of the second seat on the character select: its pad. `own_down`: this player's token is
// down. Pure.
GCPadStatus Step(const SelectPanel& seat, bool own_down, const std::optional<Target>& target,
                 State* state);

// Where a square is on Project+ 3.2.1's grid (hand coordinates), from the game's own hands where one
// was seen over it, else from a table measured once.
std::optional<std::pair<float, float>> SquarePlace(u32 slot);

// The character select's own ids: a square and the costume's place in its list.
struct Choice
{
  u32 slot = NO_CHARACTER;
  u32 costume = 0;
  bool operator==(const Choice&) const = default;
};

// The exact token at the search press, independent of the port assigned in the new match.
// CPU thread. Kept through the set for a timed-out fighter choice.
void SetSearchPick(std::optional<Choice> pick, bool ranked = false);
std::optional<Choice> SearchPick();
// This player's own token on the select between matches, which a search starts with. It isn't always
// P1's: after a match as P2 that is the last opponent's. nullopt: none is down, or whose isn't sure.
std::optional<Choice> OwnToken(const Guest& g);
void RestoreSearchPick();
bool MatchesPick(const SelectPanel& panel, Choice pick);

// This player's own port on a 1v1's select. The game keeps the last token of each port, and a new
// pairing can seat a player where the last opponent sat: that opponent's fighter was then theirs,
// START alone entered with it. So the first select of each pairing starts from what this player last
// chose themselves: a token that isn't theirs goes back to the hand, and their own fighter and
// costume go down, by their own port's inputs (StepOwnPick). Their first input ends the steering.
// START is held back only while the token on their port isn't theirs. CPU thread.
class OwnPick
{
public:
  // The next connected select is a new pairing's first.
  void Arm()
  {
    m_restoring = true;
    m_begun = false;
  }
  // The ports' tokens are nobody's any more (another room). The choice itself stays.
  void ForgetPorts() { m_port.reset(); }
  void StopRestoring()
  {
    m_restoring = m_lift = m_hold_start = m_seat_blocks = false;
    m_pad.reset();
  }
  void Restore(Choice pick)
  {
    m_choice = pick;
    ForgetPorts();
    Arm();
  }

  // One frame of a select on which nothing is put back: notes what this player puts down.
  void Watch(u8 port, const SelectPanel& own);
  // One frame of a connected select. `seat`: the other port. `theirs`: the pick shown there.
  // `place`: where the choice's square is. Returns true on the frame it hands over to the player.
  bool Frame(u8 port, const SelectPanel& own, const SelectPanel& seat,
             const std::optional<Target>& theirs,
             const std::optional<std::pair<float, float>>& place);

  // The own port's pad, from what the player's controller reads now. Any number of times a frame.
  GCPadStatus Pad(const GCPadStatus& player);
  // The token on the player's port may not be theirs yet: nothing about it is told to anyone.
  bool Restoring() const { return m_restoring; }
  // Pad decides what the game reads: on a connected select, until it hands over.
  bool Drives() const { return m_restoring && m_begun; }
  // The last opponent's port still shows the costume being put back, which the game gives out once.
  bool SeatBlocks() const { return m_seat_blocks; }
  const std::optional<Choice>& Chosen() const { return m_choice; }
  // Where the choice's token lies, if that is known.
  const std::optional<u8>& Port() const { return m_port; }
  // This player last sat elsewhere, and hasn't had P1's token in the hand since: it's an opponent's.
  bool P1IsTheirs() const { return m_p1_theirs; }

private:
  enum class Stage
  {
    Settle,  // the select's first frames, before its panels are filled in
    Lift,    // someone else's token is down
    Carry,   // to the player's own choice
  };
  void NewSelect();
  bool HandOver(u8 port, const SelectPanel& own);
  bool IsMine(u8 port, const SelectPanel& own) const;

  std::optional<Choice> m_choice;
  std::optional<u8> m_port;  // where the choice's token lies
  u8 m_watched = 0;          // the port of the last frame watched
  bool m_p1_theirs = false;
  bool m_restoring = true;
  bool m_begun = false;  // Frame has seen this pairing
  Stage m_stage = Stage::Settle;
  u32 m_frames = 0;    // on this select
  bool m_up = false;   // the token has been off the grid on this select
  std::optional<u32> m_costume;  // of the token lying there last frame
  bool m_lift = false;
  bool m_hold_start = false;
  bool m_seat_blocks = false;
  bool m_touched = false;   // the player's first input came
  u16 m_buttons = 0xFFFF;   // held since before counts for nothing
  std::optional<GCPadStatus> m_pad;
  Orca::UX::Queue::OwnSteer m_steer;
};

// OMC1 has one independent cursor per remote port. Local controllers are
// looked up by their seat number, even for non-adjacent ports on one peer.
class TeamSelect
{
public:
  explicit TeamSelect(const Peers& peers) : m_peers(peers)
  {
    if (const auto pick = SearchPick())
      m_restore.emplace().Restore(*pick);
  }
  bool Restoring() const { return m_restore.has_value(); }
  std::optional<u8> LocalSeat(u8 port) const;
  using RemotePads = std::array<std::optional<GCPadStatus>, 4>;
  void Drive(const Guest& g, const PortPicks& previews, bool played);
  RemotePads Frame(const Guest& g, const PortPicks& previews, bool played);

private:
  Peers m_peers;
  std::optional<OwnPick> m_restore;
  std::array<State, 4> m_state{};
  u32 m_result_frames = 0;
};

// The ports a 1v1's results wait on, as bits (bit n: port n).
constexpr u8 RESULTS_1V1 = 0b0011;

// Once a frame, outside a match. CPU thread, as Pad. `played`: the last match was against them.
// `theirs`: the other player's last pick, from their SELECTs and PROPOSALs. `results`: the ports
// that match's results wait on (SelectExit::ResultsPorts). Between matches this machine's
// controller is port 0's, so the second seat confirms each of the others: a 1v1's port 1, every
// other port a group match played.
void Frame(const Guest& g, bool connected, bool played, Ports ports,
           const std::optional<Picks>& theirs, u8 results = RESULTS_1V1);
// Only a connected character select moves the local controller off P1.
void ClearTeam();
void ClearSteering();
int LocalPort();
std::optional<GCPadStatus> Pad(int port);
// This player's token is down and theirs, so START goes on.
bool OwnTokenDown(const SelectPanel& own);
// OwnPick::Restoring: this player's port still gets its own pick back.
bool OwnRestoring();
// OwnPick::Drives and Pad: what LocalPort gets, from what this player's controller reads.
bool OwnDrives();
GCPadStatus OwnPad(const GCPadStatus& player);
// The stage screen's cursor is over a stage, not a gap or a page button.
bool OverStage(const Guest& g);
// StageWait's pad for the stage screen, instead of this player's controller; nullopt: theirs again.
void SetStagePad(std::optional<GCPadStatus> pad);
// Notes this player's pick on a group match's select (OMC1), which nothing else here touches.
void WatchOwn(const Guest& g, u8 port);
}  // namespace SecondSeat
}  // namespace Omc
