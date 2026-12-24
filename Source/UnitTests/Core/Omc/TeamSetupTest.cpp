// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <memory>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/SecondSeat.h"
#include "Core/Omc/TeamSetup.h"
#include "RosterVectors.h"
#include "TeamFixture.h"

namespace Omc::Test
{
namespace
{
TEST(OmcTeamSetup, GoldenRosters)
{
  for (const char* name : {"2+2", "2+1+1", "4x1"})
  {
    SCOPED_TRACE(name);
    const auto receipt = ReadReceipt(name, "COMPLETE ");
    const auto agreement = Field(receipt, 1);
    const auto roster = Field(agreement, 4);
    const auto policy = Field(agreement, 5);
    ASSERT_FALSE(roster.empty());
    std::optional<SetupDigest> expected;
    std::vector<u8> host;
    for (u8 local = 0; local < roster[0]; ++local)
    {
      const auto peers = Peers::Parse(roster, policy, local);
      ASSERT_TRUE(peers);
      SecondSeat::TeamSelect select(*peers);
      TeamSetup setup(*peers);
      for (u8 i = 0; i < peers->PeerCount(); ++i)
      {
        const u8 peer = (local + i) % peers->PeerCount();
        EXPECT_FALSE(setup.Complete());
        EXPECT_FALSE(setup.Freeze(0, 7, {}));
        auto partial = Proposal(*peers, peer);
        if (partial.size() > 1)
        {
          partial.erase(partial.begin());
          EXPECT_FALSE(setup.Commit(peer, partial));
        }
        ASSERT_TRUE(setup.Commit(peer, Proposal(*peers, peer)));
      }
      EXPECT_TRUE(setup.Complete());
      EXPECT_FALSE(setup.Freeze(1, 7, {}));
      ASSERT_TRUE(setup.Freeze(0, 7, {}, host));
      if (!local)
        host = setup.SetupBytes();
      EXPECT_FALSE(setup.Freeze(0, 8, {}));
      EXPECT_FALSE(setup.Commit(local, Proposal(*peers, local)));
      EXPECT_TRUE(std::ranges::equal(Field(setup.SetupBytes(), 1), roster));
      EXPECT_TRUE(std::ranges::equal(Field(setup.SetupBytes(), 2), policy));
      EXPECT_TRUE(std::ranges::equal(Field(setup.SetupBytes(), 5), setup.Record()));
      const auto hash = setup.BarrierHash(Loaded(setup));
      ASSERT_TRUE(hash);
      if (!expected)
        expected = hash;
      EXPECT_EQ(hash, expected);
      auto match = std::make_unique<omc_bpp0_setup>();
      ASSERT_EQ(omc_bpp0_setup_decode(match.get(), setup.Record().data(), setup.Record().size()), 0);
      EXPECT_EQ(StageKind(*match), 2u);
      EXPECT_EQ(match->session_seed, 7u);
      for (u8 port = 0; port < 4; ++port)
      {
        const auto& row = *peers->Port(port);
        EXPECT_EQ(select.LocalSeat(port), row.peer_id == local ? std::optional(row.local_seat) :
                                                               std::nullopt);
        EXPECT_EQ(match->ports[port].team, row.team_id);
        EXPECT_EQ(match->ports[port].character, port);
        EXPECT_EQ(match->ports[port].costume, row.local_seat);
        EXPECT_EQ(match->ports[port].state, 0);
        EXPECT_EQ(match->player_pad[port], port);
        EXPECT_EQ(match->pad_layout[port][0], port);
      }
    }
  }
}

std::optional<Peers> Four(u8 local)
{
  const auto receipt = ReadReceipt("4x1", "COMPLETE ");
  const auto a = Field(receipt, 1);
  return Peers::Parse(Field(a, 4), Field(a, 5), local);
}

TEST(OmcTeamSetup, OnlyExactProposalsAndBalancedTeams)
{
  auto peers = *Four(0);
  TeamSetup setup(peers);
  EXPECT_FALSE(setup.Commit(0, {}));
  EXPECT_FALSE(setup.Commit(0, Proposal(peers, 1)));
  auto pick = Proposal(peers, 0);
  pick[0].ready = false;
  EXPECT_FALSE(setup.Commit(0, pick));
  pick[0].ready = true;
  pick[0].character = 0xff;
  EXPECT_FALSE(setup.Commit(0, pick));
  ASSERT_TRUE(setup.Commit(0, Proposal(peers, 0)));
  EXPECT_FALSE(setup.Commit(0, Proposal(peers, 0)));
  for (u8 team : {u8{1}, u8{2}, u8{OMC_TEAM_NONE}})
  {
    auto roster = peers.Roster();
    roster.ports[0].team_id = team;
    TeamSetup invalid(*Peers::FromRoster(roster, 0));
    for (u8 peer = 0; peer < 4; ++peer)
      invalid.Commit(peer, Proposal(peers, peer));
    EXPECT_FALSE(invalid.Freeze(0, 7, {}));
  }
}

TEST(OmcTeamSetup, SetupAndBarrierCoverOwnershipTeamsAndRules)
{
  auto peers = *Four(0);
  const auto collect = [](const Peers& lineup) {
    TeamSetup setup(lineup);
    for (u8 id = 0; id < lineup.PeerCount(); ++id)
      EXPECT_TRUE(setup.Commit(id, Proposal(lineup, id)));
    return setup;
  };
  auto host = collect(peers);
  const SetupContext context{{1}, {2}, 1800000000};
  ASSERT_TRUE(host.Freeze(0, 7, context));
  const auto hash = host.BarrierHash(Loaded(host));
  ASSERT_TRUE(hash);
  auto guest = collect(*Four(1));
  auto tampered = host.SetupBytes();
  tampered[5] ^= 1;  // peer count in R
  EXPECT_FALSE(guest.Freeze(0, 7, context, tampered));
  EXPECT_FALSE(guest.Freeze(0, 8, context, host.SetupBytes()));
  EXPECT_FALSE(guest.Freeze(0, 7, {}, host.SetupBytes()));

  auto roster = peers.Roster();
  std::swap(roster.ports[1].peer_id, roster.ports[2].peer_id);
  std::swap(roster.port_mask[1], roster.port_mask[2]);
  auto moved = collect(*Peers::FromRoster(roster, 0));
  ASSERT_TRUE(moved.Freeze(0, 7, context));
  EXPECT_EQ(moved.Record(), host.Record());
  EXPECT_NE(moved.BarrierHash(Loaded(moved)), hash);
  roster = peers.Roster();
  std::swap(roster.ports[1].team_id, roster.ports[2].team_id);
  auto changed = collect(*Peers::FromRoster(roster, 0));
  ASSERT_TRUE(changed.Freeze(0, 7, context));
  EXPECT_NE(changed.BarrierHash(Loaded(changed)), hash);
  EXPECT_FALSE(host.BarrierHash(Loaded(changed)));

  const auto rejected = [&](auto mutate) {
    EXPECT_FALSE(host.BarrierHash(Loaded(host, mutate)));
  };
  rejected([](auto& match) { ++match.session_seed; });
  rejected([](auto& match) { ++match.pad_layout[3][0]; });
  rejected([](auto& match) { ++match.ports[2].costume; });
  rejected([](auto& match) { ++match.set_rule[9]; });
  rejected([](auto& match) {
    for (auto& v : std::span{match.start, match.n_start})
      if (std::string_view(v.name) == "stage_buttons")
        v.value = 1;
  });
}

TEST(OmcTeamSetup, OnlyCompleteCanonicalBarriersAreAdmitted)
{
  std::vector<u8> host;
  for (u8 local = 0; local < 4; ++local)
  {
    const auto peers = *Four(local);
    TeamSetup setup(peers);
    for (u8 id = 0; id < 4; ++id)
      ASSERT_TRUE(setup.Commit(id, Proposal(peers, id)));
    ASSERT_TRUE(setup.Freeze(0, 7, {}, host));
    if (!local)
      host = setup.SetupBytes();
    EXPECT_FALSE(setup.BarrierHash(setup.Record()));
    ASSERT_TRUE(setup.BarrierHash(Loaded(setup)));
    for (u32 i = 0; i < 18; ++i)
    {
      const auto partial = Loaded(setup, [i](auto& s) { s.start[i] = s.start[--s.n_start]; });
      EXPECT_FALSE(setup.BarrierHash(partial)) << i;
    }
    EXPECT_FALSE(setup.BarrierHash(Loaded(setup, [](auto& s) { s.n_start -= 2; })));
    for (const char* name : {"start_point.4", "alt_costume.00", "rng.3", "task_order.71.x",
                             "task_order.01.x", "task_order.1.", "task_order.1.fighter#3"})
    {
      const auto malformed = Loaded(setup, [name](auto& s) {
        const std::string_view key(name);
        const auto prefix = key.substr(0, key.find('.') + 1);
        const auto entries = std::span{s.start, s.n_start};
        const auto it = std::ranges::find_if(entries, [&](const auto& v) {
          return std::string_view(v.name).starts_with(prefix);
        });
        const u32 value = it->value;
        *it = s.start[--s.n_start];
        omc_bpp0_add_value(s.start, &s.n_start, name, value);
      });
      EXPECT_FALSE(setup.BarrierHash(malformed)) << name;
    }
    for (u32 place : {0u, 2u, 512u})
      EXPECT_FALSE(setup.BarrierHash(Loaded(setup, [place](auto& s) {
        s.start[s.n_start - 1].value = place;
      })));
  }
}

TEST(OmcTeamSetup, ReadyNeedsEveryPeerAndHostGo)
{
  const Ready ready{123, {1}, {2}};
  for (u8 local = 0; local < 4; ++local)
  {
    ReadyBarrier barrier(*Four(local), ready);
    if (local != 0)
      barrier.ReceiveGo(0, ready);
    for (u8 peer = 0; peer < 4; ++peer)
    {
      if (peer == local)
        continue;
      EXPECT_FALSE(barrier.TakeGo());
      EXPECT_EQ(barrier.Status(), Admission::Waiting);
      barrier.ReceiveReady(peer, ready);
      barrier.ReceiveReady(peer, ready);
    }
    if (local == 0)
      EXPECT_EQ(barrier.TakeGo(), ready);
    EXPECT_FALSE(barrier.TakeGo());
    EXPECT_EQ(barrier.Status(), Admission::Started);
  }
}

TEST(OmcTeamSetup, OneDifferentRulesHashRefusesEveryone)
{
  std::array<Ready, 4> votes{};
  votes[2].setup[0] ^= 1;
  for (u8 local = 0; local < 4; ++local)
  {
    ReadyBarrier barrier(*Four(local), votes[local]);
    for (u8 peer = 0; peer < 4; ++peer)
      if (peer != local)
        barrier.ReceiveReady(peer, votes[peer]);
    EXPECT_EQ(barrier.Status(), Admission::UpdateRequired);
    if (local != 0)
      barrier.ReceiveGo(0, votes[0]);
    EXPECT_EQ(barrier.Status(), Admission::UpdateRequired);
    EXPECT_FALSE(barrier.TakeGo());
  }
  ReadyBarrier conflict(*Four(0), votes[0]);
  conflict.ReceiveReady(1, votes[1]);
  conflict.ReceiveReady(1, votes[2]);
  EXPECT_EQ(conflict.Status(), Admission::UpdateRequired);

  ReadyBarrier late(*Four(1), votes[1]);
  for (u8 peer : {0, 2, 3})
    late.ReceiveReady(peer, votes[1]);
  EXPECT_EQ(late.Status(), Admission::Waiting);
  late.ReceiveGo(0, votes[2]);
  EXPECT_EQ(late.Status(), Admission::UpdateRequired);

  ReadyBarrier guest(*Four(1), votes[1]);
  guest.ReceiveGo(3, votes[1]);
  EXPECT_EQ(guest.Status(), Admission::UpdateRequired);
  ReadyBarrier host(*Four(0), votes[0]);
  host.ReceiveReady(1, {42, {}, {}});
  EXPECT_EQ(host.Status(), Admission::Desync);
}
}  // namespace
}  // namespace Omc::Test
