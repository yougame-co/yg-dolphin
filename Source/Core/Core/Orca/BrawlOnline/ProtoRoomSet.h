// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "BrawlOnline/Online/OnlineSession.h"
#include "Core/Orca/BoProto/Mode.h"

namespace Orca::BoProto::Backend
{
// Room sets are duels or two equal teams. A room FFA has no sides to score.
inline bool ValidSetSides(const ::Online::Match& ticket)
{
  if (!ticket.set)
    return false;

  unsigned remaining = 0;
  for (const auto& player : ticket.players)
  {
    if (player.port < 1 || player.port > 4 || (remaining & (1u << (player.port - 1))))
      return false;
    remaining |= 1u << (player.port - 1);
  }
  const auto& set = *ticket.set;
  for (size_t side = 0; side < set.members.size(); ++side)
  {
    const auto& members = set.members[side];
    if (members.empty() || members.size() != set.members.front().size() ||
        members.front() != set.side_ports[side])
      return false;
    for (const auto port : members)
    {
      if (port >= 4 || !(remaining & (1u << port)))
        return false;
      remaining &= ~(1u << port);
    }
  }
  return remaining == 0;
}

inline bool RoomSet(const ::Online::Match& ticket)
{
  return PropertiesFor(ticket.mode).set == SetSource::TicketSides && !ticket.pair_room &&
         (ticket.players.size() <= 2 || ticket.room_teams) && ValidSetSides(ticket);
}

inline void ValidateSet(::Online::Match& ticket)
{
  if (PropertiesFor(ticket.mode).set == SetSource::TicketSides && !RoomSet(ticket))
    ticket.set.reset();
}
}  // namespace Orca::BoProto::Backend
