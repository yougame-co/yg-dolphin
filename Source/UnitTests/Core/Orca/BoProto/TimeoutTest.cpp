// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BrawlOnline/ProtoResult.h"

#include <gtest/gtest.h>

namespace Orca::BoProto
{
TEST(BoTimeout, OnlyAnUnresolvedStockTieGoesToSuddenDeath)
{
  Checksum state;
  state.fighters[0][2] = state.fighters[2][2] = 1;
  state.fighters[0][1] = std::bit_cast<u32>(45.0f);
  state.fighters[2][1] = std::bit_cast<u32>(45.0f);
  EXPECT_EQ(StockWinner(5, state, {}), -1);
  state.fighters[2][1] = std::bit_cast<u32>(44.0f);
  EXPECT_EQ(StockWinner(5, state, {}), 2);
  state.fighters[0][2] = state.fighters[2][2] = 0;
  EXPECT_EQ(StockWinner(5, state, {}), -1);
}

TEST(BoTimeout, StrictLimitOverridesStocksOnlyWhenOneSideExceedsIt)
{
  Checksum state;
  state.fighters[0][2] = 3;
  state.fighters[2][2] = 1;
  EXPECT_EQ(CheckLimit(5, 30, {30, 40, 30, 40}).over, 0);
  EXPECT_EQ(StockWinner(5, state, CheckLimit(5, 30, {31, 0, 30, 0})), 2);
  EXPECT_EQ(StockWinner(5, state, CheckLimit(5, 30, {31, 0, 31, 0})), 0);
  EXPECT_EQ(StockWinner(5, state, CheckLimit(5, 0, {31, 0, 0, 0})), 0);
}

TEST(BoTimeout, TeamsUseTheSameDecisionForSuddenDeathAndReporting)
{
  Gprb::Session::Lobby lobby{};
  lobby.teams = true;
  Checksum state;
  for (int i = 0; i < 4; ++i)
  {
    lobby.players[i].present = true;
    lobby.players[i].team = static_cast<u8>(i % 2);
    state.fighters[i][2] = i % 2 ? 1 : 2;
  }
  PortFinish finish;
  Outcome outcome{{}, 1045, 919, false, -1};
  outcome.ledge = CheckLimit(15, 30, {12, 8, 31, 30});
  EXPECT_EQ(PlacePorts(lobby, state, finish, outcome.ledge).winner, 1);
  const auto report = GameResultFor(lobby, outcome, state, -1, 0, false,
                                    PropertiesFor(3).Resolve({}), false, &finish);
  ASSERT_TRUE(report);
  EXPECT_EQ(report->winner, 1);
  EXPECT_EQ(report->ledge_grab_over, 4);
  EXPECT_EQ(report->ledge_grabs[2], 31u);
  EXPECT_EQ(report->ledge_grab_limit, 30);
  finish.quit_ports = 4;
  EXPECT_EQ(PlacePorts(lobby, state, finish, outcome.ledge).winner, 0xfe);
}
}  // namespace Orca::BoProto
