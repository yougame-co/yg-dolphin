// Minimal PPOM match-state fields used by the kit.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace picojson
{
using value = bool;
}
namespace Online
{
namespace Matchmaking
{
enum class Mode { Unranked = 1 };
enum class State { Idle, Matchmaking, ConnectionSuccess };
}
struct Player
{
  int port;
  bool is_local;
  std::string display_name;
};
struct Match
{
  int mode, local_player_index;
  bool is_host;
  std::vector<Player> players;
};
namespace Client
{
struct MatchState
{
  Matchmaking::State state = Matchmaking::State::Idle;
  std::string error, handoff;
  std::optional<Match> match;
  struct
  {
    std::string phase, error;
    std::map<std::string, bool> detail;
  } session;
};
}
}
