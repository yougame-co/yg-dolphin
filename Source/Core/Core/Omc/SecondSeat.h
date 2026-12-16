// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The character select starts a match only for two players, and the other one is on another machine.
// While connected, the opponent's port joins and shows the other player's pick as it comes
// (their SELECTs during the select, libomc 0.2, and their PROPOSAL): the hand goes to that
// character's square holding the token, so the panel previews their fighter. Once this player's own
// token is down it puts the token down there and turns its costume, as a player's own controller
// would. Only this machine's menus see it. The match is still set up from the picks both sides send as the select
// ends (Picks.h), which replace whatever the second seat shows.
//
// A build that sends no picks during the select gets the old stand-in: once this player's own token
// is down, the second seat puts its token down where its hand is. A pick that comes later still
// replaces it. The results wait for the second seat too.

#pragma once

#include <optional>
#include <utility>

#include "Common/CommonTypes.h"
#include "Core/Omc/BrawlMatch.h"
#include "Core/Orca/Games/Brawl/Queue.h"
#include "InputCommon/GCPadStatus.h"

namespace Omc
{
class Guest;
struct Picks;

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

// Once a frame, outside a match. CPU thread, as Pad. `played`: the last match was against them.
// `theirs`: the other player's last pick, from their SELECTs and PROPOSALs.
void Frame(const Guest& g, bool connected, bool played, Ports ports,
           const std::optional<Picks>& theirs);
// Only a connected character select moves the local controller off P1.
int LocalPort();
std::optional<GCPadStatus> Pad(int port);
}  // namespace SecondSeat
}  // namespace Omc
