// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The online modes a player can pick, in one table. A menu page names a mode (and a typed code);
// the finder turns it into the ticket, and the match reads its set length from here. A mode is
// offered only while its row is `on`: the app and YouGame must both take its ticket first.

#pragma once

#include <array>
#include <string>
#include <string_view>

#include "Common/CommonTypes.h"

namespace Omc
{
enum class OnlineMode : u8
{
  Unranked,
  Ranked,
  Teams,         // 2v2, four computers, anyone
  PrivateTeams,  // 2v2 in a friend's room
  Direct,        // 1v1 against the player whose code (NAME#123) was typed
  Room,          // 1v1 in a room made or joined by its code
  RoomTeams,
  RoomFreeForAll,
};

// What the player types before the search.
enum class ModeCode : u8
{
  None,
  Friend,  // NAME#123
  Room,    // a room's code. Empty: make a room and show its code
};

struct OnlineModeInfo
{
  OnlineMode mode;
  std::string_view name;  // for the log. The menu has its own words
  // The ticket's `mode`. Never a name ending in "ranked" for a set without a rating: YouGame rates
  // or refuses those.
  std::string_view ticket_mode;
  // The pool is this run's own (OMC_POOL "omc-0:pplus") with another protocol and an ending.
  // Both empty: the run's pool exactly as it is.
  std::string_view protocol;
  std::string_view pool_ending;
  u8 players;
  u8 wins_needed;  // games to win the set: 1 is a single match, 2 is best of 3, 0 has no end
  bool teams;
  ModeCode code;
  bool on;
};

// Off until a match in it was seen working through YouGame's own service. Turning one on is its line
// here and nothing else; a site that doesn't take its ticket yet still gets the player a plain
// sentence (YouGameMatch.cpp, NotHere).
inline constexpr bool DIRECT_ON = false;
inline constexpr bool ROOMS_ON = false;          // 1v1 rooms
inline constexpr bool PRIVATE_TEAMS_ON = false;  // 2v2 with a room's code

inline constexpr std::array<OnlineModeInfo, 8> ONLINE_MODES{{
    {OnlineMode::Unranked, "unranked", "unranked", "", "", 2, 1, false, ModeCode::None, true},
    {OnlineMode::Ranked, "ranked", "bo3", "omc-0:", "-bo3", 2, 2, false, ModeCode::None, true},
    {OnlineMode::Teams, "2v2", "2v2", "omc-1:", "-2v2", 4, 1, true, ModeCode::None, true},
    {OnlineMode::PrivateTeams, "private 2v2", "2v2", "omc-1:", "-2v2", 4, 0, true, ModeCode::Room,
     PRIVATE_TEAMS_ON},
    {OnlineMode::Direct, "direct", "unranked", "", "", 2, 0, false, ModeCode::Friend, DIRECT_ON},
    {OnlineMode::Room, "room", "unranked", "", "", 2, 0, false, ModeCode::Room, ROOMS_ON},
    {OnlineMode::RoomTeams, "room teams", "2v2", "omc-1:", "-2v2", 4, 0, true, ModeCode::Room, false},
    {OnlineMode::RoomFreeForAll, "room free-for-all", "ffa", "omc-1:", "-ffa", 4, 0, false,
     ModeCode::Room, false},
}};

constexpr const OnlineModeInfo& Info(OnlineMode mode)
{
  return ONLINE_MODES[static_cast<size_t>(mode)];
}

// Whether this build plays the mode. A menu asks YouGame::ModeReady, which also wants the app's pool.
constexpr bool ModeOn(OnlineMode mode)
{
  return Info(mode).on;
}

// One search, from the menu to the match. The default is UNRANKED.
struct OnlineSearch
{
  OnlineMode mode = OnlineMode::Unranked;
  std::string code = {};  // as typed; see ModeCode
  bool operator==(const OnlineSearch&) const = default;
};

// `run_pool`: the pool this run was started with.
inline std::string PoolFor(OnlineMode mode, std::string_view run_pool)
{
  const auto& info = Info(mode);
  if (info.protocol.empty())
    return std::string(run_pool);
  const size_t colon = run_pool.find(':');
  const auto game = colon == run_pool.npos ? run_pool : run_pool.substr(colon + 1);
  return std::string(info.protocol) + std::string(game) + std::string(info.pool_ending);
}

namespace Detail
{
constexpr bool TableInOrder()
{
  for (size_t i = 0; i < ONLINE_MODES.size(); ++i)
    if (ONLINE_MODES[i].mode != static_cast<OnlineMode>(i))
      return false;
  return true;
}
}  // namespace Detail
static_assert(Detail::TableInOrder());
}  // namespace Omc

// How a menu page uses it (CPU thread):
//   if (Omc::YouGame::ModeReady(mode))
//     Omc::Hooks::FindFromMenu({mode, typed_code});
//   else
//     say "Not ready yet"
