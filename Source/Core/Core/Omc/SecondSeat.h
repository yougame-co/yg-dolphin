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
  std::optional<u8> clear_x;  // the stick that takes its hand off this player's square
  u32 clear_frames = 0;       // how long it has pushed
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
// This player's stored pick (OwnPick), which a search between matches starts with. What P1 shows
// isn't always theirs: after a match as P2 it is the last opponent's. nullopt: nothing stored, or
// the select doesn't show the stored pick anywhere. The player picks again then.
std::optional<Choice> OwnToken(const Guest& g);
void RestoreSearchPick();
bool MatchesPick(const SelectPanel& panel, Choice pick);

// This player's own port on a 1v1's select. The game keeps the last token of each port, and a new
// pairing can seat a player where the last opponent sat: that opponent's fighter was then theirs,
// START alone entered with it. So the first select of each pairing starts from what this player last
// chose themselves: a token that isn't theirs goes back to the hand, and their own fighter and
// costume go down, by their own port's inputs (StepOwnPick). Their first input ends the steering.
// START is held back only while the token on their port isn't theirs. With nothing stored, their
// own START takes the fighter on their card, unless it can be the last opponent's. CPU thread.
//
// The choice is stored in one place, and only the player's own hand writes it: a token their A put
// down, a costume their own button turned to, or with nothing stored their START over a fighter no
// opponent had. What a port shows after a pairing never does by itself. Orca
// moves tokens too (the second seat, the way out of the select), and the select closing can show a
// token down that nobody placed: r162 played Ness, the last opponent's fighter, that way.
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
  // Puts back `pick`, the search's, without storing it.
  void Restore(Choice pick)
  {
    m_search = pick;
    ForgetPorts();
    Arm();
  }
  void ForgetSearch() { m_search.reset(); }

  // This player's controller, every time the game reads it for their port. Never a pad Orca presses.
  void Input(const GCPadStatus& player);
  // Orca drives the select, or a panel has the controller: what the player pressed or held before
  // doesn't explain what a port shows now.
  void ForgetInput()
  {
    m_placing = m_turning = m_lifting = 0;
    m_moved = m_in_hand = false;
    m_left.reset();
    m_lying.reset();
    m_held = 0xFFFF;
  }
  // A group's select: this player sits on `port`, which shows `own`.
  void Sit(u8 port, const SelectPanel& own);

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
  // Pad decides what the game reads: on a connected select, until it hands over, and while START
  // waits for a press of the player's own.
  bool Drives() const { return m_begun && (m_restoring || m_hold_start); }
  // On the select's last frame the token down on their port was another fighter than their pick, or
  // they have none stored. A Random pick and a costume the game changed are theirs.
  bool Wrong() const { return m_wrong; }
  void Trust() { m_wrong = false; }
  // The last opponent's port still shows the costume being put back, which the game gives out once.
  bool SeatBlocks() const { return m_seat_blocks; }
  // The stored pick.
  const std::optional<Choice>& Chosen() const { return m_choice; }
  // What goes back down for this pairing: the search's pick, else the stored one.
  const std::optional<Choice>& Back() const { return m_search ? m_search : m_choice; }
  // Where the choice's token lies, if that is known.
  const std::optional<u8>& Port() const { return m_port; }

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
  // Nothing is stored, and no opponent sat on `port` since this player last put a token down there:
  // what lies there waits for their START.
  bool Unclaimed(u8 port) const { return !Back() && !(m_theirs >> port & 1); }
  // The only writer of m_choice. `hand`: the input it came from, for the log.
  void Store(u8 port, Choice pick, const char* hand);
  void CountDown();

  std::optional<Choice> m_choice;  // the stored pick
  std::optional<Choice> m_search;  // Restore's
  std::optional<u8> m_port;  // where the choice's token lies
  u8 m_watched = 0;          // the port of the last frame watched
  u16 m_held = 0xFFFF;       // Input's last buttons
  u32 m_placing = 0;         // frames left in which a token going down is the player's A
  u32 m_turning = 0;         // frames left in which a new costume is the player's button
  u32 m_lifting = 0;         // frames left in which a token going up is the player's B, for the log
  bool m_moved = false;      // the player's stick or a button moved since the token went up
  // What says that a token going down is the player's: their A, their movement with it in the hand.
  struct Evidence
  {
    bool placing, moved;
  };
  // Every frame: evidence starts as the token comes into the hand and is frozen as it leaves it,
  // whatever the panel shows then. A press after that places nothing.
  void Look(const SelectPanel& own);
  bool m_in_hand = false;          // the token was in the hand last frame
  std::optional<Evidence> m_left;  // since it left the hand, until it lies there
  bool m_flying = false;     // the token flew last frame, for the log
  // For the log: a flight nobody's press began. `orca`: Orca drives the select.
  void NoteFlight(u8 port, const SelectPanel& own, bool orca);
  std::string InFlight(u8 port, const SelectPanel& own) const;
  u32 m_unseen = 0;          // tokens they moved for that went down on this select, no A seen
  u8 m_theirs = 0;           // ports whose token an opponent had last, as bits
  std::optional<std::pair<u8, Choice>> m_lying;  // Unclaimed: what START takes, and where
  bool m_restoring = true;
  bool m_begun = false;  // Frame has seen this pairing
  Stage m_stage = Stage::Settle;
  u32 m_frames = 0;    // on this select
  std::optional<u32> m_costume;  // of the token lying there last frame
  bool m_lift = false;
  bool m_hold_start = false;
  bool m_seat_blocks = false;
  u32 m_blocked_frames = 0;
  u32 m_nobody = 0;          // frames their card has been closed
  bool m_only_join = false;  // the same port, token up: open the card, steer nothing
  u32 m_colour_frames = 0;
  bool m_wrong = false;     // Wrong()
  bool m_touched = false;   // the player's first input came
  u16 m_buttons = 0xFFFF;   // held since before counts for nothing
  std::optional<GCPadStatus> m_pad;
  Orca::UX::Queue::OwnSteer m_steer;
};

// A on a panel's plate turns its player type round: a player, a CPU, nobody. The game rests each
// hand on its own plate as a select opens, so from a set's second game on, where the fighters lie
// ready, one A there would make this player a CPU. Their fighter then no longer counts as placed
// (OwnTokenDown), and the other player's next one would hang in the hand for good. So no A of this
// player's makes a CPU, on whoever's plate. It still opens their own empty card and turns a CPU's
// plate on. Everything else is as it was: the names and their lists, costumes, grid, BACK, B.
class PlateGuard
{
public:
  // Once a frame. `own`: this player's panel on `port`, on a select against somebody. `over`: the
  // panel whose button their hand is over.
  void Look(const SelectPanel& own, u8 port, const SelectPanel& over);
  // This player's controller, as the game may have it.
  GCPadStatus Read(GCPadStatus pad);
  // Whether Read can change anything: the hand is on a plate or a frame's travel from one.
  bool Near() const { return m_on || m_near || m_held; }

private:
  bool m_on = false;    // A would make a CPU
  bool m_near = false;  // over nothing, and the stick could take it onto a plate as A goes down
  bool m_held = false;  // an A kept back, until it is let go: it mustn't act where the hand goes
  u32 m_empty = 0;      // frames this player's card has been empty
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
  std::array<PlateGuard, 4> m_plates;  // the local ports'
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
           const std::optional<Picks>& theirs, u8 results = RESULTS_1V1,
           std::optional<Choice> agreed = std::nullopt);
// Only a connected character select moves the local controller off P1.
void ClearTeam();
void ClearSteering();
int LocalPort();
std::optional<GCPadStatus> Pad(int port);
// This player's token is down and theirs, so START goes on.
bool OwnTokenDown(const SelectPanel& own);
// OwnPick::Restoring: this player's port still gets its own pick back.
bool OwnRestoring();
// OwnPick::Input. Whoever gives the game this player's own controller calls it with the same read.
void OwnInput(const GCPadStatus& player);
// As on a fresh start of Orca: nothing stored, nobody sat anywhere.
void ForgetPickForTests();
// OwnPick::Wrong: the select ended with a fighter this player didn't pick. It must not be sent.
bool OwnWrong();
// The next select puts this player's own pick back before START works.
void OwnAgain();
// The fighter screen before a search opened (true) or closed. The game shows the last match's two
// tokens there. This player's own pick goes back on P1, whoever's lies there, and P2's comes up.
void PutBackBeforeSearch(bool on);
bool PuttingBack();
// The others are gone and one of them sat on P1: the same, once, without a search. This player's own
// fighter goes to P1, and the card it lay on empties. Every frame before Frame. It does nothing
// while they aren't sure of their pick, and the player's first input ends it.
void ReturnToP1(const Guest& g);
// OwnPick::Drives and Pad: what LocalPort gets, from what this player's controller reads.
bool OwnDrives();
GCPadStatus OwnPad(const GCPadStatus& player);
// The 1v1 select's PlateGuard. Whoever gives the game this player's controller reads it through
// OwnPlates before OwnInput and OwnPad. While NearPlates the game mustn't read it itself.
bool NearPlates();
GCPadStatus OwnPlates(const GCPadStatus& player);
// The stage screen's cursor is over a stage, not a gap or a page button.
bool OverStage(const Guest& g);
// StageWait's pad for the stage screen, instead of this player's controller; nullopt: theirs again.
void SetStagePad(std::optional<GCPadStatus> pad);
// Notes this player's pick on a group match's select (OMC1), which nothing else here touches.
// `others`: the ports of players on other machines, as bits. Their tokens come up afterwards.
void WatchOwn(const Guest& g, u8 port, u8 others = 0);
}  // namespace SecondSeat
}  // namespace Omc
