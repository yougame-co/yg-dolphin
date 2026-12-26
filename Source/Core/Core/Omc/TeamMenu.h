// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <span>
#include <string>
#include <string_view>

#include "Core/Omc/Peers.h"
#include "Core/Omc/SetMenu.h"

namespace Omc::JoinPanel
{
inline std::string_view TeamStageName(u32 stage)
{
  if (stage == 6)
    return "Bowser's Castle";
  return stage <= 0xff ? StageLabel(static_cast<u8>(stage)) : std::string_view{};
}

// TeamRules::Build takes the first stage in peer and local-seat order. An outstanding
// proposal still has priority over a later peer who already chose a stage.
inline std::string TeamStageLine(const Peers& peers, const PortPicks& final)
{
  for (u8 peer = 0; peer < peers.PeerCount(); ++peer)
  {
    for (const auto& seat : peers.PortsOf(peer))
    {
      const auto pick = final.find(seat.port);
      if (pick == final.end())
        return "P" + std::to_string(seat.port + 1) + " picks the stage";
      if (pick->second.stage != NO_STAGE)
        return std::string(TeamStageName(pick->second.stage));
    }
  }
  return std::string(TeamStageName(ChooseStage(NO_STAGE, NO_STAGE)));
}

// Only LiveResults::Verified can supply the result. A late void supersedes it.
inline std::string_view TeamResultLine(const omc_receipt_v4* verified, bool voided)
{
  if (voided)
    return "This match doesn't count";
  if (!verified || verified->result.n_ports != 4)
    return {};
  std::array<u8, 2> places{}, count{};
  for (const auto& row : std::span(verified->result.ports, 4))
  {
    const auto team = row.owner.team_id;
    if (team > 1 || row.placement < 1 || row.placement > 4 ||
        (places[team] && places[team] != row.placement))
      return {};
    ++count[team];
    places[team] = row.placement;
  }
  if (count[0] != 2 || count[1] != 2 || (places[0] != 1 && places[1] != 1))
    return {};
  if (places[0] == places[1])
    return "No contest";  // the words on the game's own results screen
  return places[0] == 1 ? "Red team wins" : "Blue team wins";
}
}  // namespace Omc::JoinPanel
