// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "BrawlOnline/Online/ConnectOrder.h"
#include "BrawlOnline/Online/MatchRules.h"
#include "BrawlOnline/Online/SetFormat.h"
#include "Core/Orca/BoProto/Mm.h"

#include <gtest/gtest.h>
#include <picojson.h>

namespace Orca::BoProto
{
TEST(BoConnectOrder, RetryAlternatesThenUsesTheSameMatchIdOnBothSeats)
{
  ::Online::PlayerInfo a{}, b{};
  a.connect_code = "Z#1";
  b.connect_code = "A#1";
  a.ip_address = "192.0.2.1:1000";
  b.ip_address = "192.0.2.2:2000";
  a.ip_address_lan = b.ip_address_lan = "192.168.1.1:1000";
  using ::Online::LetsPeerSendFirst;
  EXPECT_FALSE(LetsPeerSendFirst("m", a, b, 0));
  EXPECT_FALSE(LetsPeerSendFirst("m", b, a, 0));
  EXPECT_TRUE(LetsPeerSendFirst("m", a, b, 1));
  EXPECT_FALSE(LetsPeerSendFirst("m", a, b, 2));
  for (const char* id : {"one", "two", "three"})
    EXPECT_NE(LetsPeerSendFirst(id, a, b, 3), LetsPeerSendFirst(id, b, a, 7));
  b.ip_address_lan.clear();
  EXPECT_TRUE(LetsPeerSendFirst("m", b, a, 1));
}

TEST(BoRules, VanillaAssignmentRoundTripsWhileInvalidLimitsAreRefused)
{
  using picojson::value;
  picojson::object rules{{"icsFdClause", value(true)}, {"ledgeGrabLimit", value(30.0)}};
  const auto parse = [&] { return ::Online::ParseRules({{"rules", value(rules)}}); };
  const auto parsed = parse();
  ASSERT_TRUE(parsed.rules) << parsed.detail;
  EXPECT_TRUE(parsed.rules->ics_fd_clause);
  EXPECT_EQ(parsed.rules->ledge_grab_limit, 30);
  const auto saved = ::Online::ToJson(*parsed.rules);
  EXPECT_EQ(saved.at("icsFdClause"), value(true));
  EXPECT_EQ(saved.at("ledgeGrabLimit"), value(30.0));
  for (double invalid : {-1.0, 2.5, 256.0})
  {
    rules["ledgeGrabLimit"] = value(invalid);
    EXPECT_FALSE(parse().rules);
  }
  rules.clear();
  rules["icsFdClause"] = value(1.0);
  EXPECT_FALSE(parse().rules);
  rules.clear();
  const auto defaults = parse();
  ASSERT_TRUE(defaults.rules);
  EXPECT_FALSE(defaults.rules->ics_fd_clause);
  EXPECT_EQ(defaults.rules->ledge_grab_limit, 0);
}

TEST(BoRules, IceClimbersSpendTheFirstStrikeAndCancelMetaKnightsFreePick)
{
  using namespace ::Online::GameSetup;
  auto format = RankedFormat({1, 2, 33, 13, 19}, {46, 12, 14, 3, 1, 2, 33, 13, 19});
  format.ics_clause = format.mk_clause = true;
  const std::array<std::vector<u8>, 2> sides{{{KIND_ICE_CLIMBERS}, {KIND_META_KNIGHT}}};
  const auto clauses = CharacterClauses(format, sides);
  EXPECT_EQ(clauses.free_picker, -1);
  ASSERT_EQ(clauses.fd_side, 0);
  const auto steps = EvaluateSteps(format, {}, 1, {nullptr, nullptr}, clauses);
  ASSERT_EQ(steps.steps.size(), 2u);
  EXPECT_EQ(steps.steps.front().player, 1);
  EXPECT_EQ(steps.steps.front().count, 2);
  EXPECT_EQ(CharacterClauses(format, {{sides[0], sides[0]}}).fd_side, -1);
}

TEST(BoProtoMm, HelloAndTicketMeetTheNewFloorAndSurfaceOldClientRefusal)
{
  using picojson::value;
  const Mm::User user{};
  const Mm::Search search{};
  for (const auto& request : {Mm::Hello(user, search),
                              Mm::CreateTicket(user, search, "127.0.0.1:41000")})
  {
    value message;
    ASSERT_TRUE(picojson::parse(message, request).empty());
    const auto type = message.get("type").get<std::string>() + "-resp";
    const auto stand_in = [&](const value& app) {
      picojson::object response{{"type", value(type)}};
      if (app != value(BRAWL_ONLINE_APP_VERSION))
        response["error"] = value("Update required");
      return Mm::ParseReply(value(response).serialize(), search.mode, 41000);
    };
    const auto current = stand_in(message.get("appVersion"));
    ASSERT_TRUE(current);
    EXPECT_FALSE(current->rejected);
    const auto old = stand_in(value("0.2.65"));
    ASSERT_TRUE(old);
    EXPECT_TRUE(old->rejected);
    EXPECT_FALSE(old->match);
  }
}
}  // namespace Orca::BoProto
