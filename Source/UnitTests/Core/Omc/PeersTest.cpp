// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Peers.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "RosterVectors.h"

namespace
{
using Omc::Peers;
using Omc::Test::Bytes;
using Omc::Test::Field;
using Omc::Test::ReadReceipt;

TEST(OmcPeers, GoldenRosters)
{
  struct Case
  {
    const char* name;
    std::uint8_t peers;
    std::string_view owners, teams, seats;
    bool ranked, friends, share;
  };
  constexpr Case cases[] = {
      {"1+1", 2, "01", "--", "00", false, false, true},
      {"2+1", 2, "010", "---", "001", false, true, false},
      {"2+2", 2, "0101", "0101", "0011", false, true, true},
      {"2+1+1", 3, "0120", "0011", "0001", false, false, false},
      {"4x1", 4, "0123", "0101", "0000", true, false, true},
      {"receipt-cases", 4, "0123", "0101", "0000", false, true, false},
  };
  for (const auto& test : cases)
  {
    SCOPED_TRACE(test.name);
    const bool room = std::string_view(test.name) == "receipt-cases";
    const auto receipt = ReadReceipt(test.name, room ? "ACCEPT private_room " : "COMPLETE ");
    const auto agreement = Field(receipt, 1);
    const auto peers = Peers::Parse(Field(agreement, 4), Field(agreement, 5), 0);
    ASSERT_TRUE(peers);
    EXPECT_EQ(peers->PeerCount(), test.peers);
    EXPECT_EQ(peers->Roster().n_ports, test.owners.size());
    EXPECT_EQ(peers->Queue(), test.ranked ? OMC_QUEUE_RANKED : OMC_QUEUE_UNRANKED);
    EXPECT_EQ(peers->IsRanked(), test.ranked);
    EXPECT_EQ(peers->IsFriends(), test.friends);
    EXPECT_EQ(peers->Policy().share_replay, test.share);

    for (std::uint8_t port = 0; port < test.owners.size(); ++port)
    {
      const auto* row = peers->Port(port);
      ASSERT_NE(row, nullptr);
      EXPECT_EQ(row->peer_id, test.owners[port] - '0');
      EXPECT_EQ(row->local_seat, test.seats[port] - '0');
      const int team = test.teams[port] == '-' ? OMC_TEAM_NONE : test.teams[port] - '0';
      EXPECT_EQ(peers->TeamOf(port), team);
    }
    for (std::uint8_t id = 0; id < test.peers; ++id)
    {
      const auto local = Peers::FromRoster(peers->Roster(), id);
      ASSERT_TRUE(local);
      EXPECT_EQ(local->IsHost(), id == 0);
      EXPECT_EQ(local->LocalPeer(), id);
      unsigned mask = 0;
      for (const auto& row : local->LocalSeats())
      {
        EXPECT_EQ(row.peer_id, id);
        mask |= 1u << row.port;
      }
      EXPECT_EQ(mask, peers->Roster().port_mask[id]);
    }
  }
}

TEST(OmcPeers, SparsePorts)
{
  constexpr std::uint8_t roster[] = {2, 3, 0x82, 0x10, 1, 0, 0, 2, 4, 1, 0, 2, 7, 0, 1, 9};
  constexpr std::uint8_t policy[] = {0, 0, 0, 1};
  const auto peers = Peers::Parse(roster, policy, 1);
  ASSERT_TRUE(peers);
  EXPECT_EQ(peers->Port(0), nullptr);
  EXPECT_FALSE(peers->TeamOf(3));
  EXPECT_EQ(peers->TeamOf(7), 9);
  std::vector<int> ports;
  for (const auto& row : peers->PortsOf(0))
    ports.push_back(row.port);
  EXPECT_EQ(ports, (std::vector<int>{1, 7}));
  EXPECT_TRUE(peers->PortsOf(OMC_NO_PEER).empty());
}

TEST(OmcPeers, RejectsInvalidLineupsAndPolicies)
{
  constexpr std::uint8_t roster[] = {2, 2, 1, 2, 0, 0, 0, 255, 1, 1, 0, 255};
  constexpr std::uint8_t policy[] = {0, 0, 0, 1};
  EXPECT_FALSE(Peers::Parse({}, policy, 0));
  EXPECT_FALSE(Peers::Parse(Bytes(roster).first(11), policy, 0));
  EXPECT_FALSE(Peers::Parse(roster, Bytes(policy).first(3), 0));
  EXPECT_FALSE(Peers::Parse(roster, policy, 2));
  const auto peers = Peers::Parse(roster, policy, 0);
  ASSERT_TRUE(peers);
  const auto invalid = [&](auto mutate) {
    auto bad = peers->Roster();
    mutate(bad);
    EXPECT_FALSE(Peers::FromRoster(bad, 0));
  };
  invalid([](auto& r) { r.struct_size = 0; });
  invalid([](auto& r) { r.n_peers = 0; });
  invalid([](auto& r) { r.n_peers = OMC_MAX_PEERS + 1; });
  invalid([](auto& r) { r.n_ports = OMC_MAX_PORTS + 1; });
  invalid([](auto& r) { r.port_mask[0] = 3; });
  invalid([](auto& r) {
    r.ports[1] = {1, 0, 1, OMC_TEAM_NONE};
    r.port_mask[0] = 3;
    r.port_mask[1] = 0;
  });
  invalid([](auto& r) { r.ports[1].port = 0; });
  invalid([](auto& r) { r.ports[1].port = OMC_MAX_PORTS; });
  invalid([](auto& r) { r.ports[1].peer_id = 2; });
  invalid([](auto& r) { r.ports[1].local_seat = 1; });
  invalid([](auto& r) { r.policy.drop_policy = 1; });
  invalid([](auto& r) { r.policy.queue = 2; });
  invalid([](auto& r) { r.policy.share_replay = 2; });
  invalid([](auto& r) { r.policy.friends = 2; });
  invalid([](auto& r) { r.policy.friends = r.policy.queue = 1; });
}
}  // namespace
