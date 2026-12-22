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

// OMC1 has one independent cursor per remote port. Local controllers are
// looked up by their seat number, even for non-adjacent ports on one peer.
class TeamSelect
{
public:
  explicit TeamSelect(const Peers& peers) : m_peers(peers) {}
  std::optional<u8> LocalSeat(u8 port) const;
  using RemotePads = std::array<std::optional<GCPadStatus>, 4>;
  void Drive(const Guest& g, const PortPicks& previews, bool played);
  RemotePads Frame(const Guest& g, const PortPicks& previews, bool played);

private:
  Peers m_peers;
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
}  // namespace SecondSeat
}  // namespace Omc
