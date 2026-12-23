// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Peers.h"

#include <algorithm>
#include <array>
#include <cstddef>

namespace Omc
{
namespace
{
bool ValidCounts(std::uint8_t peers, std::uint8_t ports)
{
  return peers >= 2 && peers <= OMC_MAX_PEERS && ports >= peers && ports <= OMC_MAX_PORTS;
}
}  // namespace

std::optional<Peers> Peers::FromRoster(const omc_roster_v4& roster, std::uint8_t local_peer)
{
  if (roster.struct_size != sizeof(roster) || !ValidCounts(roster.n_peers, roster.n_ports) ||
      local_peer >= roster.n_peers)
    return std::nullopt;

  const auto& policy = roster.policy;
  if (policy.drop_policy != OMC_DROP_VOID_ALL || policy.queue > OMC_QUEUE_RANKED ||
      policy.friends > 1 || policy.share_replay > 1 ||
      (policy.friends && policy.queue == OMC_QUEUE_RANKED))
    return std::nullopt;

  std::array<std::uint8_t, OMC_MAX_PEERS> masks{};
  std::array<std::uint8_t, OMC_MAX_PEERS> seats{};
  for (std::size_t i = 0; i < roster.n_ports; ++i)
  {
    const auto& row = roster.ports[i];
    if (row.port >= OMC_MAX_PORTS || (i != 0 && row.port <= roster.ports[i - 1].port) ||
        row.peer_id >= roster.n_peers || row.local_seat != seats[row.peer_id])
      return std::nullopt;
    ++seats[row.peer_id];
    masks[row.peer_id] |= static_cast<std::uint8_t>(1u << row.port);
  }
  for (std::size_t peer = 0; peer < roster.n_peers; ++peer)
  {
    if (!masks[peer] || masks[peer] != roster.port_mask[peer])
      return std::nullopt;
  }
  return Peers(roster, local_peer);
}

std::optional<Peers> Peers::Parse(std::span<const std::uint8_t> roster,
                                  std::span<const std::uint8_t> policy, std::uint8_t local_peer)
{
  if (roster.size() < 2 || policy.size() != 4)
    return std::nullopt;

  omc_roster_v4 result{};
  result.struct_size = sizeof(result);
  result.n_peers = roster[0];
  result.n_ports = roster[1];
  if (!ValidCounts(result.n_peers, result.n_ports) ||
      roster.size() != 2u + result.n_peers + 4u * result.n_ports)
    return std::nullopt;

  std::copy_n(roster.begin() + 2, result.n_peers, result.port_mask);
  std::size_t pos = 2 + result.n_peers;
  for (auto& row : std::span{result.ports, result.n_ports})
  {
    row = {roster[pos], roster[pos + 1], roster[pos + 2], roster[pos + 3]};
    pos += 4;
  }
  result.policy = {policy[0], policy[1], policy[2], policy[3]};
  return FromRoster(result, local_peer);
}

const omc_port_v4* Peers::Port(std::uint8_t port) const
{
  for (const auto& row : std::span{m_roster.ports, m_roster.n_ports})
  {
    if (row.port == port)
      return &row;
  }
  return nullptr;
}

std::optional<std::uint8_t> Peers::TeamOf(std::uint8_t port) const
{
  if (const auto* row = Port(port))
    return row->team_id;
  return std::nullopt;
}
}  // namespace Omc
