// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// What a player is told when libomc ends the session with OMC_LEFT. The reasons are libomc's
// (session.c: omc_leave, omc_left_text): one this side gave, or the other side's from its T_LEAVE.

#pragma once

#include <string>
#include <string_view>

namespace Omc
{
// `them`: the other player's name. `mine_in` / `theirs_in`: this player's / the other player's
// picks are in (they pressed Start on the character select). Both are this select's Start, never the
// last match's: a rematch select starts with neither in (Live clears its own picks in MatchOver).
// `over_or_choosing`: a match is over (its panel shows) or this player is on the select screens
// with them; there a lost link means they went.
inline std::string LeftText(std::string_view why, const std::string& them, bool mine_in,
                            bool theirs_in, bool over_or_choosing)
{
  // libomc's lobby limit (LOBBY_US): 3 minutes from the first PROPOSAL with no SETUP. The one whose
  // picks never came is the one who didn't press Start, whichever side's clock ran out.
  if (why == "lobby")
  {
    if (mine_in && !theirs_in)
      return them + " didn't press Start in 3 minutes";
    if (theirs_in && !mine_in)
      return "You didn't press Start in 3 minutes";
    return "The match didn't start in 3 minutes. Try again";
  }
  // These say what happened wherever they come, the select screens included.
  if (why == "load")
    return them + "'s game didn't finish loading";
  if (why == "load-here")
    return "This game didn't finish loading in time";
  // It comes from whichever side's clock ran out first, so also from the one who was too slow.
  // Here `mine_in` and `theirs_in` mean the whole pick, a stage still to choose included (PickDone).
  if (why == "picks" && (!mine_in || theirs_in))
    return them + " stopped waiting for your pick";
  // libomc's start wait (PICK_US): this side was at the start 90 s and they never left the select screens.
  if (why == "picks" || why == "start")
    return them + " didn't finish picking in time";
  if (over_or_choosing)
    return them + " left";
  if (why == "unreachable")
    return "Couldn't connect to your opponent. Try again";
  if (why == "timeout")
    return "The connection to the other player was lost";
  if (why == "error")
    return "The match was ended: the two games don't agree on it";
  return them + " left";
}
}  // namespace Omc
