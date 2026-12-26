// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Types.h"
#include "Core/Orca/BrawlOnline/ProtoTicket.h"

#include <gtest/gtest.h>

namespace Orca::BoProto
{
TEST(BoModeProperties, CurrentWireModes)
{
  for (int id : {0, 1, 2, 3, 5})
  {
    SCOPED_TRACE(id);
    const auto mode = PropertiesFor(id);
    const bool singles = id <= 2;
    EXPECT_EQ(mode.ranked, id == 0);
    EXPECT_EQ(mode.report, singles ? ReportShape::Singles :
                           id == 3 ? ReportShape::RoomPorts : ReportShape::TeamPorts);
    EXPECT_EQ(mode.roster, singles ? RosterKind::Duel :
                           id == 3 ? RosterKind::Room : RosterKind::TicketSplits);
    for (unsigned n = 0; n <= 5; ++n)
      EXPECT_EQ(mode.AcceptsSeats(n), singles ? n == 2 : id == 3 ? n >= 2 && n <= 4 : n == 4);
    EXPECT_EQ(mode.order, singles ? PortOrder::HostFirst : PortOrder::Server);
    EXPECT_EQ(GameSlot(id, 3, true, true), singles ? 0 : 3);
    EXPECT_EQ(GameSlot(id, 2, false, true), singles ? 1 : 2);
    EXPECT_EQ(mode.set, id == 0 ? SetSource::FixedPorts :
                        id == 3 ? SetSource::TicketSides : SetSource::None);
    EXPECT_EQ(mode.best_of, id == 0 ? 3 : 0);
    EXPECT_EQ(mode.stage, id == 0 || id == 3 ? StagePolicy::Strikes :
                          id == 2 ? StagePolicy::Anyone : StagePolicy::Pickers);
    EXPECT_EQ(mode.recovery == RecoveryPolicy::ReplaySet, id == 0 || id == 3);
    EXPECT_EQ(mode.use_stock_desync_limit, id == 0);
    EXPECT_EQ(mode.waiting_room_fighter, id == 0 || id == 5);
    EXPECT_EQ(mode.duel_forfeit, id == 0);
    EXPECT_EQ(mode.ChecksQuality(2), id == 0);
    EXPECT_FALSE(mode.ChecksQuality(3));
    EXPECT_FALSE(mode.ChecksQuality(4));
    EXPECT_EQ(mode.twos_group, id == 5);
    EXPECT_EQ(mode.rotate_splits, id == 5);
    EXPECT_EQ(mode.standalone, id != 0);
    EXPECT_EQ(mode.code, id == 1 ? CodePolicy::Empty :
                         id == 2 || id == 3 ? CodePolicy::Required : CodePolicy::Optional);
  }
  for (int id : {-1, 4, 6, 255})
  {
    const auto mode = PropertiesFor(id);
    EXPECT_FALSE(mode.standalone);
    EXPECT_EQ(mode.report, ReportShape::None);
    for (unsigned n = 2; n <= 4; ++n)
      EXPECT_FALSE(mode.AcceptsSeats(n));
  }
}

TEST(BoModeProperties, RoomTicketResolvesStrikesSeparatelyFromRecovery)
{
  ::Online::Match ticket;
  ticket.mode = 3;
  ticket.room_host_port = 1;
  ticket.local_player_index = 0;
  for (int port : {1, 2})
  {
    auto& p = ticket.players.emplace_back();
    p.port = port;
    p.is_local = port == 1;
  }
  for (int best_of : {-1, 0, 3, 5, 7})
  {
    if (best_of >= 0)
      ticket.set.emplace().format.best_of = best_of;
    const auto match = Backend::MatchForTicket(ticket, "");
    ASSERT_TRUE(match);
    const auto mode = match->Rules();
    EXPECT_EQ(mode.set == SetSource::TicketSides, best_of >= 0);
    EXPECT_EQ(mode.stage == StagePolicy::Strikes, best_of >= 0);
    EXPECT_EQ(mode.best_of, best_of < 0 ? 0 : best_of);
    EXPECT_EQ(mode.recovery == RecoveryPolicy::ReplaySet, best_of > 0);
    EXPECT_FALSE(mode.use_stock_desync_limit);
  }
  ticket.pair_room = true;
  Backend::ValidateSet(ticket);
  EXPECT_FALSE(ticket.set);
}
}  // namespace Orca::BoProto
