// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <ranges>
#include <span>

#include "omc/omc1.h"

namespace Omc
{
// One committed OMC1 lineup, in game-port order. The caller checks the mode's
// team rules and authenticates the commit before using it to start a match.
class Peers
{
public:
  static std::optional<Peers> FromRoster(const omc_roster_v4& roster, std::uint8_t local_peer);
  // Bare R and P fields from OMC1 section 2, without their enclosing list.
  static std::optional<Peers> Parse(std::span<const std::uint8_t> roster,
                                    std::span<const std::uint8_t> policy, std::uint8_t local_peer);

  const omc_roster_v4& Roster() const { return m_roster; }
  std::uint8_t PeerCount() const { return m_roster.n_peers; }
  std::uint8_t LocalPeer() const { return m_local_peer; }
  bool IsHost() const { return m_local_peer == 0; }

  const omc_policy_v4& Policy() const { return m_roster.policy; }
  std::uint8_t Queue() const { return Policy().queue; }
  bool IsFriends() const { return Policy().friends != 0; }
  bool IsRanked() const { return Queue() == OMC_QUEUE_RANKED; }

  // A peer's rows are already ordered by local seat, even with interleaved ports.
  auto PortsOf(std::uint8_t peer) const
  {
    return std::span{m_roster.ports, m_roster.n_ports} |
           std::views::filter([peer](const omc_port_v4& row) { return row.peer_id == peer; });
  }
  auto LocalSeats() const { return PortsOf(m_local_peer); }

  const omc_port_v4* Port(std::uint8_t port) const;
  // An unoccupied port has no value. An individual player has OMC_TEAM_NONE.
  std::optional<std::uint8_t> TeamOf(std::uint8_t port) const;

private:
  Peers(const omc_roster_v4& roster, std::uint8_t local_peer)
      : m_roster(roster), m_local_peer(local_peer)
  {
  }

  omc_roster_v4 m_roster;
  std::uint8_t m_local_peer;
};
}  // namespace Omc
