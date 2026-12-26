// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <enet_ipv6.h>

#include "BrawlOnline/Online/OnlineSession.h"
#include "Core/Orca/BoAllowlist.h"
#include "Core/Orca/BoProto/Control.h"
#include "Core/Orca/BoProto/Scheduler.h"
#include "Core/Orca/BrawlOnline/ProtoRoomSet.h"

namespace Orca::BoProto::Backend
{
// Matchmaking and punched tickets share the same room and emergency-switch rules.
inline const char* AdmissionError(const MatchFound& match, std::string_view four_player)
{
  if (const auto roster = MatchRoster(match); roster.error)
    return roster.error;
  for (const auto& seat : match.peers)
    if (seat.local != (seat.slot == match.local_slot))
      return "inconsistent local player";
  if (four_player == "0" && (match.peers.size() > 2 || match.pair_room))
    return "multi-player rooms and Twos are disabled";
  return nullptr;
}

inline std::optional<MatchFound> MatchForTicket(const ::Online::Match& ticket,
                                                std::string_view four_player,
                                                std::string* error = nullptr)
{
  const auto reject = [error](const char* reason) -> std::optional<MatchFound> {
    if (error)
      *error = reason;
    return {};
  };
  if (ticket.local_player_index < 0 || ticket.local_player_index >= 4 ||
      ticket.room_host_port < 0 || ticket.room_host_port > 4)
    return reject("invalid local or host port");

  MatchFound match;
  match.mode = ticket.mode;
  if (RoomSet(ticket))
    match.ticket_best_of = ticket.set->format.best_of;
  match.pair_room = ticket.pair_room;
  match.local_udp_port = ticket.local_port;
  match.match_id = ticket.match_id;
  match.is_host = ticket.room_host_port ? ticket.room_host_port - 1 == ticket.local_player_index :
                                         ticket.is_host;
  const auto mode = PropertiesFor(ticket.mode);
  if (mode.roster == RosterKind::TicketSplits)
    match.twos_splits = ticket.twos_splits;
  match.room_host = ticket.room_host_port - 1;
  match.room_teams = ticket.room_teams &&
                     (mode.roster != RosterKind::Room || ticket.players.size() > 2);
  match.room_team_colors = match.room_teams && ticket.room_team_colors;
  match.room_pickers = ticket.room_pickers;
  match.pick_from_stages = ticket.pick_from_stages;
  for (const auto& player : ticket.players)
  {
    if (player.port < 1 || player.port > 4 ||
        player.is_local != (player.port - 1 == ticket.local_player_index))
      return reject("invalid player port or local identity");
    const int slot = GameSlot(match.mode, player.port - 1, player.is_local, match.is_host);
    if (player.is_local)
      match.local_slot = slot;
    match.peers.push_back({slot, {}, 0, player.connect_code, player.display_name, player.is_local,
                           player.port - 1});
  }
  if (const auto* reason = AdmissionError(match, four_player))
    return reject(reason);
  return match;
}

// An IPv6 ENet host is a handle, never an IPv4 address. Check the
// underlying literal against the same LAN policy as matchmaking.
inline bool LocalPeer(const ENetAddress& peer)
{
  if (!enet_address_is_ipv6(&peer))
    return BoNet::IsLocalOrLanIPv4(peer.host);
  char text[ENET_IPV6_TEXT_MAX]{};
  return enet_address_get_host_ip(&peer, text, sizeof(text)) == 0 && BoNet::IsLocalOrLanHost(text);
}

struct Routes
{
  std::array<std::optional<ENetAddress>, 4> endpoints;

  int Find(const ENetAddress& source) const
  {
    for (int slot = 0; slot < 4; ++slot)
    {
      const auto& ep = endpoints[slot];
      if (ep && ep->host == source.host && ep->port == source.port)
        return slot;
    }
    return -1;
  }
};

inline bool SameEndpoint(const ENetAddress& a, const ENetAddress& b)
{
  return a.host == b.host && a.port == b.port &&
         bool(enet_address_is_ipv6(&a)) == bool(enet_address_is_ipv6(&b));
}

// Matchmaking keeps both outgoing attempts, even if only one connected. Its
// connected list names the winner for each row, in ticket order minus self.
struct PunchedPeers
{
  std::span<const ENetPeer> peers;
  std::span<ENetPeer* const> selected;

  const ENetPeer* Selected(size_t index) const
  {
    if (index >= selected.size())
      return nullptr;
    const auto peer = std::ranges::find_if(peers, [&](const ENetPeer& p) {
      return &p == selected[index];
    });
    return peer == peers.end() ? nullptr : &*peer;
  }

  // The route to row `index`. `expected`: where matchmaking says the row connected, when it says.
  std::optional<ENetAddress> Route(size_t index, const ENetAddress* expected = nullptr) const
  {
    const ENetPeer* chosen = Selected(index);
    if (!chosen)
      return {};
    if (chosen->state == ENET_PEER_STATE_CONNECTED)
      return chosen->address;
    // Both sides connected at once (Slippi's two-way connect): matchmaking logged "Overwriting
    // ENetPeer" and kept one of two ENetPeers to the same player; the other may be the one up.
    const ENetAddress& want = expected ? *expected : chosen->address;
    const auto survivor = std::ranges::find_if(peers, [&](const ENetPeer& p) {
      return p.state == ENET_PEER_STATE_CONNECTED && SameEndpoint(p.address, want);
    });
    if (survivor != peers.end())
      return survivor->address;
    // Matchmaking confirmed this connection, and her client releases its ENet host as its session
    // starts, a millisecond after matchmaking's settle (12-21: Orca then saw these peers
    // DISCONNECTED and refused the start). Her client routes to matchmaking's connected address
    // whatever the ENet state; so do we.
    if (expected)
      return *expected;
    return {};
  }
};

// Where matchmaking says a remote row connected (nullopt: it does not say, or not parseable).
inline std::optional<ENetAddress> ExpectedEndpoint(std::span<const ::Online::Endpoint> connected,
                                                   size_t index)
{
  if (index >= connected.size())
    return {};
  ENetAddress expected{};
  if (enet_address_set_host_ip(&expected, connected[index].ip.c_str()) != 0)
    return {};
  expected.port = connected[index].port;
  return expected;
}

inline std::optional<Routes> SelectRoutes(const MatchFound& match, PunchedPeers v4,
                                          PunchedPeers v6 = {},
                                          std::span<const ::Online::Endpoint> connected = {})
{
  const auto count = match.peers.size() - 1;
  if (v4.selected.size() != count || (!connected.empty() && connected.size() != count))
    return {};
  Routes routes;
  size_t index = 0;
  for (const auto& seat : match.peers)
  {
    if (seat.local)
      continue;
    if (index >= count || seat.slot < 0 || seat.slot >= 4 || routes.endpoints[seat.slot])
      return {};
    const bool ipv6 = !connected.empty() && connected[index].IsIpv6();
    const auto expected = ExpectedEndpoint(connected, index);
    if (!connected.empty() && !expected)
      return {};
    const auto address = (ipv6 ? v6 : v4).Route(index, expected ? &*expected : nullptr);
    if (!address || !address->port || bool(enet_address_is_ipv6(&*address)) != ipv6 ||
        routes.Find(*address) >= 0)
      return {};
    if (expected && (expected->host != address->host || expected->port != address->port))
      return {};
    routes.endpoints[seat.slot] = *address;
    ++index;
  }
  return routes;
}

// Where to tell the other players that this start is refused when SelectRoutes found no route: matchmaking's connected address for each row, else the selected ENetPeer's
// address whatever its state. A row with neither is left out.
inline Routes RefusalRoutes(const MatchFound& match, PunchedPeers v4,
                            std::span<const ::Online::Endpoint> connected = {})
{
  Routes routes;
  size_t index = 0;
  for (const auto& seat : match.peers)
  {
    if (seat.local)
      continue;
    const size_t row = index++;
    if (seat.slot < 0 || seat.slot >= 4)
      continue;
    if (const auto expected = ExpectedEndpoint(connected, row); expected && expected->port)
    {
      routes.endpoints[seat.slot] = *expected;
      continue;
    }
    if (const ENetPeer* peer = v4.Selected(row); peer && peer->address.port)
      routes.endpoints[seat.slot] = peer->address;
  }
  return routes;
}

// The refusal itself: the "leave" her client sends when its session gives up (GameplaySession's
// SendLeave: t "leave", our slot, why; three copies), on Orca's own Leave path before any
// handshake, for each remote seat. The others end the start at once instead of waiting 20 s.
inline std::vector<Mm::Client::Packet> RefusalPackets(const MatchFound& match, std::string_view why)
{
  std::vector<Mm::Client::Packet> packets;
  Control control(match, ControlOptions{});
  control.TakeMessages();  // nothing but the leave
  Transport transport(
      control, match,
      [&packets](int slot, const Wire::Bytes& bytes) {
        packets.push_back({slot, bytes});
        return true;
      },
      [] { return std::optional<Mm::Client::Packet>{}; });
  transport.Leave(why);
  return packets;
}
}  // namespace Orca::BoProto::Backend
