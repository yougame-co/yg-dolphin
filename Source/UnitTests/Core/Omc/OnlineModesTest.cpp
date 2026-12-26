// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include <string>

#include "Core/Omc/JoinPanel.h"
#include "Core/Omc/OnlineModes.h"
#include "Core/Omc/RoomSwitch.h"
#include "Core/Omc/YouGameMatch.h"

namespace
{
using namespace Omc;
constexpr char POOL[] = "omc-0:pplus";

// The text 0.9.93 asked for, hosted by the app or not, with no card read and no session key.
TEST(OmcOnlineModes, UnrankedTicketIsThe0993Text)
{
  EXPECT_EQ(YouGame::TicketTextForTests(OnlineMode::Unranked, POOL, true),
            R"({"ask_sign_in":false,"lobby":{"compatibility":"omc-0:pplus","maxLocalPlayers":1,)"
            R"("minPlayers":2,"version":1},"mode":"unranked","players":2,"ranked":false})");
  EXPECT_EQ(YouGame::TicketTextForTests(OnlineMode::Unranked, POOL, false),
            R"({"lobby":{"compatibility":"omc-0:pplus","maxLocalPlayers":1,"minPlayers":2,)"
            R"("version":1},"mode":"unranked","players":2,"ranked":false})");
}

TEST(OmcOnlineModes, BothSinglesQueuesShowHowToSearchBeforePairing)
{
  EXPECT_EQ(JoinPanel::SearchHint(OnlineMode::Ranked), "RANKED   Best of 3   START to search");
  EXPECT_EQ(JoinPanel::SearchHint(OnlineMode::Unranked), "UNRANKED   START to search");
  for (const auto mode : {OnlineMode::Teams, OnlineMode::Direct, OnlineMode::Room})
    EXPECT_TRUE(JoinPanel::SearchHint(mode).empty());
}

TEST(OmcOnlineModes, TournamentTicketNeverAcceptsAnOrdinarySearch)
{
  constexpr auto mode = OnlineMode::Cup;
  EXPECT_EQ(YouGame::TicketTextForTests(mode, POOL, true, "kfq-btx"),
            R"({"ask_sign_in":false,"cup":"KFQBTX","lobby":{"compatibility":"omc-0:pplus-cup",)"
            R"("maxLocalPlayers":1,"minPlayers":2,"version":1},"mode":"cup","players":2,)"
            R"("queue":"casual","ranked":false})");
  for (const std::string code : {"KFQBTXWZ", "KFQBTXWZBCDF"})
  {
    EXPECT_NE(YouGame::TicketTextForTests(mode, POOL, true, code).find("\"cup\":\"" + code + "\""),
              std::string::npos);
  }
  for (const auto* refused : {R"({"mode":"unranked"})", R"({"mode":"cup"})",
                              R"({"cup":{"match":"m","bestOf":3}})",
                              R"({"mode":"cup","cup":{"match":"m","bestOf":4}})"})
    EXPECT_FALSE(YouGame::MeetsForTests(mode, "KFQBTX", refused));
  EXPECT_TRUE(YouGame::MeetsForTests(mode, "KFQBTX",
                                    R"({"mode":"cup","cup":{"match":"m","bestOf":5}})"));
}

TEST(OmcOnlineModes, RankedIsAnUnratedBestOfThreeInItsOwnPool)
{
  EXPECT_EQ(YouGame::TicketTextForTests(OnlineMode::Ranked, POOL, true),
            R"({"ask_sign_in":false,"lobby":{"compatibility":"omc-0:pplus-bo3","maxLocalPlayers":1,)"
            R"("minPlayers":2,"version":1},"mode":"bo3","players":2,"ranked":false})");
  EXPECT_EQ(Info(OnlineMode::Ranked).wins_needed, 2);
}

// Direct and a 1v1 room are UNRANKED's ticket plus the one field that says who meets.
TEST(OmcOnlineModes, ACodeAddsOneFieldToTheTicket)
{
  const auto text = [](OnlineMode mode, std::string code) {
    return YouGame::TicketTextForTests(mode, POOL, true, std::move(code));
  };
  const std::string plain = text(OnlineMode::Unranked, {});
  const auto with = [&](std::string field, size_t at) { return std::string(plain).insert(at, field); };
  EXPECT_EQ(text(OnlineMode::Direct, "PLAY#314"),
            with(R"("direct":"PLAY#314",)", plain.find(R"("lobby")")));
  EXPECT_EQ(text(OnlineMode::Room, {}),
            with(R"("create_room":true,)", plain.find(R"("lobby")")));
  EXPECT_EQ(text(OnlineMode::Room, "KF7B"), with(R"(,"room":"KF7B")", plain.size() - 1));
  // A code no mode asked for goes nowhere.
  EXPECT_EQ(text(OnlineMode::Unranked, "KF7B"), plain);
}

TEST(OmcOnlineModes, OrdinaryPrivateTeamsTicketBytesStayUnchanged)
{
  EXPECT_EQ(YouGame::TicketTextForTests(OnlineMode::PrivateTeams, POOL, true, "FAKE"),
            R"({"ask_sign_in":false,"lobby":{"compatibility":"omc-1:pplus-2v2","maxLocalPlayers":1,)"
            R"("minPlayers":4,"version":1},"mode":"2v2","players":4,"queue":"private",)"
            R"("ranked":false,"room":"FAKE"})");
}

TEST(OmcOnlineModes, OnlyRandomTeamsAdvertisesTheLinkProtocol)
{
  for (const auto& row : ONLINE_MODES)
  {
    const auto ticket = YouGame::TicketTextForTests(row.mode, POOL, true, {}, R"({"omc_link":1})");
    EXPECT_EQ(ticket.find(R"("omc_link":1)") != std::string::npos, row.mode == OnlineMode::Teams)
        << row.name;
  }
}

TEST(OmcOnlineModes, SoloAndPairedTicketsRequireAnExplicitLinkAnnouncement)
{
  for (const bool paired : {false, true})
  {
    const auto ticket = [paired](std::string_view hello) {
      return YouGame::TicketTextForTests(OnlineMode::Teams, POOL, true, {}, hello, paired);
    };
    const auto old = ticket("{}");
    EXPECT_EQ(old.find("omc_link"), std::string::npos);
    EXPECT_EQ(old.find("omc_pair") != std::string::npos, paired);
    for (const auto* hello : {R"({"omc_link":true})", R"({"omc_link":"1"})", R"({"omc_link":2})",
                              R"({"omc_link":0})", R"({"netBroker":{"omc_link":1}})"})
      EXPECT_EQ(ticket(hello), old);
    const auto current = ticket(R"({"omc_link":1})");
    EXPECT_NE(current.find(R"("omc_link":1)"), std::string::npos);
    EXPECT_EQ(current.find("omc_pair") != std::string::npos, paired);
  }
}

TEST(OmcOnlineModes, FindPairIsAnnouncedOnlyForCodeDoublesAndOnlyWithAppSupport)
{
  for (const auto& row : ONLINE_MODES)
  {
    for (const auto* code : {"", "YBCF", "a123456789bc"})
    {
      const auto ticket = [&](std::string_view hello) {
        return YouGame::TicketTextForTests(row.mode, POOL, true, code, hello);
      };
      const auto old = ticket("{}");
      EXPECT_EQ(old.find("omc_find_pair"), std::string::npos);
      for (const auto* hello : {R"({"omc_find_pair":true})", R"({"omc_find_pair":"1"})",
                                R"({"omc_find_pair":2})", R"({"omc_find_pair":0})"})
        EXPECT_EQ(ticket(hello), old);
      const auto current = ticket(R"({"omc_find_pair":1,"omc_link":1})");
      EXPECT_EQ(current.find(R"("omc_find_pair":1)") != std::string::npos,
                row.mode == OnlineMode::PrivateTeams) << row.name;
      EXPECT_EQ(current.find(R"("omc_link":1)") != std::string::npos,
                row.mode == OnlineMode::Teams) << row.name;
    }
  }
}

// An older site ignores the field and answers for the open queue: that ticket is never used.
TEST(OmcOnlineModes, ATicketForSomethingElseIsDropped)
{
  using YouGame::MeetsForTests;
  constexpr auto DIRECT = OnlineMode::Direct, ROOM = OnlineMode::Room;
  EXPECT_TRUE(MeetsForTests(DIRECT, "PLAY#314",
                            R"({"mode":"unranked","room":"abcdef123456","direct_code":true})"));
  EXPECT_FALSE(MeetsForTests(DIRECT, "PLAY#314", R"({"room":"abcdef123456","direct_code":true})"));
  EXPECT_FALSE(MeetsForTests(DIRECT, "PLAY#314", R"({"ticket":"t"})"));
  // "direct" is only about a link between the two computers.
  EXPECT_FALSE(MeetsForTests(DIRECT, "PLAY#314",
                             R"({"mode":"unranked","room":"abcdef123456","direct":true})"));
  EXPECT_TRUE(MeetsForTests(
      DIRECT, "PLAY#314",
      R"({"mode":"unranked","room":"abcdef123456","direct_code":true,"direct":false})"));
  EXPECT_FALSE(MeetsForTests(DIRECT, "PLAY#314", R"({"ticket":"t","room":"abcdef123456"})"));
  EXPECT_FALSE(MeetsForTests(DIRECT, "PLAY#314", R"({"mode":"unranked","direct_code":true})"));
  EXPECT_FALSE(MeetsForTests(DIRECT, "PLAY#314",
                             R"({"mode":"unranked","room":"abcdef123456","direct_code":"true"})"));

  EXPECT_TRUE(MeetsForTests(
      ROOM, {}, R"({"ticket":"t","room":"abcdef123456","room_code":"KF7B","create_room":true})"));
  EXPECT_FALSE(MeetsForTests(ROOM, {}, R"({"ticket":"t"})"));
  EXPECT_FALSE(MeetsForTests(ROOM, {}, R"({"room":"abcdef123456","room_code":"KF7B"})"));
  EXPECT_FALSE(MeetsForTests(ROOM, {}, R"({"room":"abcdef123456","create_room":true})"));
  EXPECT_FALSE(MeetsForTests(ROOM, {}, R"({"room_code":"KF7B","create_room":true})"));

  EXPECT_TRUE(MeetsForTests(ROOM, "KF7B", R"({"room":"abcdef123456","room_code":"KF7B"})"));
  EXPECT_FALSE(MeetsForTests(ROOM, "KF7B", R"({"room":"abcdef123456","room_code":"KF8B"})"));
  EXPECT_FALSE(MeetsForTests(ROOM, "KF7B", R"({"room":"abcdef123456"})"));
  EXPECT_FALSE(MeetsForTests(ROOM, "KF7B", R"({"room_code":"KF7B"})"));
  EXPECT_FALSE(MeetsForTests(ROOM, "KF7B", R"({"ticket":"t"})"));
  // A queue's ticket must say its own mode; another mode's never fits a code's either.
  EXPECT_TRUE(MeetsForTests(OnlineMode::Ranked, {}, R"({"ticket":"t","mode":"bo3","bo3":true})"));
  EXPECT_FALSE(MeetsForTests(OnlineMode::Ranked, {}, R"({"ticket":"t","mode":"bo3"})"));
  EXPECT_FALSE(MeetsForTests(OnlineMode::Ranked, {}, R"({"ticket":"t","bo3":true})"));
  EXPECT_FALSE(MeetsForTests(OnlineMode::Ranked, {}, R"({"ticket":"t","mode":"unranked"})"));
  EXPECT_FALSE(MeetsForTests(OnlineMode::Ranked, {}, R"({"ticket":"t"})"));
  EXPECT_TRUE(MeetsForTests(OnlineMode::Teams, {}, R"({"ticket":"t","mode":"2v2"})"));
  EXPECT_FALSE(MeetsForTests(OnlineMode::Teams, {}, R"({"ticket":"t"})"));
  EXPECT_FALSE(MeetsForTests(DIRECT, "PLAY#314",
                             R"({"mode":"bo3","room":"abcdef123456","direct_code":true})"));
  // Back into the same room by its long code.
  EXPECT_TRUE(MeetsForTests(ROOM, "abcdef123456", R"({"room":"abcdef123456"})"));
}

TEST(OmcOnlineModes, FreeForAllNeedsThePrivateRoomEcho)
{
  constexpr auto mode = OnlineMode::RoomFreeForAll;
  using YouGame::MeetsForTests;
  EXPECT_TRUE(MeetsForTests(mode, "YKFB", R"({"mode":"ffa","room":"abcdef","room_code":"YKFB"})"));
  EXPECT_FALSE(MeetsForTests(mode, "YKFB", R"({"room":"abcdef","room_code":"YKFB"})"));
  EXPECT_FALSE(MeetsForTests(mode, "YKFB", R"({"mode":"2v2","room":"abcdef","room_code":"YKFB"})"));
  EXPECT_FALSE(MeetsForTests(mode, "YKFB", R"({"mode":"ffa","room":"abcdef"})"));
  EXPECT_FALSE(MeetsForTests(mode, "YKFB", R"({"mode":"ffa","room_code":"YKFB"})"));
  EXPECT_FALSE(MeetsForTests(mode, {}, R"({"mode":"ffa","room":"abcdef","room_code":"YKFB"})"));
  EXPECT_TRUE(MeetsForTests(mode, {},
                            R"({"mode":"ffa","room":"abcdef","room_code":"YKFB","create_room":true})"));
}

TEST(OmcOnlineModes, RoomEchoMustMatchTheRequestedField)
{
  for (auto mode : {OnlineMode::Room, OnlineMode::PrivateTeams})
  {
    EXPECT_FALSE(YouGame::MeetsForTests(mode, {}, R"({"room":"longroom","room_code":"KFQB"})"));
    EXPECT_FALSE(YouGame::MeetsForTests(mode, "KFQB", R"({"room":"longroom"})"));
    EXPECT_FALSE(YouGame::MeetsForTests(mode, "KFQB", R"({"room":"KFQB","room_code":"YKFB"})"));
    EXPECT_FALSE(YouGame::MeetsForTests(mode, "longroom",
                                       R"({"room":"other","room_code":"longroom"})"));
  }
}

TEST(OmcOnlineModes, TableHoldsTogether)
{
  // This run's own pool, untouched, whatever it is called.
  for (const std::string pool : {"omc-0:pplus", "omc-1:pplus", "omc-0:a.b-c_d:1"})
  {
    EXPECT_EQ(PoolFor(OnlineMode::Unranked, pool), pool);
    EXPECT_EQ(PoolFor(OnlineMode::Direct, pool), pool);
    EXPECT_EQ(PoolFor(OnlineMode::Room, pool), pool);
  }
  EXPECT_EQ(PoolFor(OnlineMode::Teams, POOL), "omc-1:pplus-2v2");
  EXPECT_EQ(PoolFor(OnlineMode::RoomFreeForAll, POOL), "omc-1:pplus-ffa");
  for (const auto& row : ONLINE_MODES)
  {
    EXPECT_TRUE(ValidPool(PoolFor(row.mode, POOL))) << row.name;
    // YouGame rates or refuses such names.
    EXPECT_FALSE(row.ticket_mode.ends_with("ranked") && row.ticket_mode != "unranked") << row.name;
    // Four players need the many-player protocol, two the other.
    EXPECT_EQ(row.players > 2, row.protocol == "omc-1:") << row.name;
  }
  // The default search is UNRANKED, and it is on.
  EXPECT_EQ(OnlineSearch{}.mode, OnlineMode::Unranked);
  EXPECT_TRUE(ModeOn(OnlineMode::Unranked));
  // What this build plays once the app's list has it. The rest stays off whatever the app says.
  for (const auto& row : ONLINE_MODES)
  {
    EXPECT_EQ(row.on, row.mode == OnlineMode::Unranked || row.mode == OnlineMode::Ranked ||
                          row.mode == OnlineMode::Cup ||
                          row.mode == OnlineMode::Teams ||
                          (row.mode == OnlineMode::Direct && DIRECT_ON) ||
                          (row.mode == OnlineMode::Room && ROOMS_ON) ||
                          (row.mode == OnlineMode::PrivateTeams && PRIVATE_TEAMS_ON) ||
                          (row.mode == OnlineMode::LocalTeams && PRIVATE_TEAMS_ON) ||
                          (row.mode == OnlineMode::RoomFreeForAll && FFA_ON))
        << row.name;
  }
  EXPECT_TRUE(YouGame::ModeReady(OnlineMode::Unranked));
}
}  // namespace
