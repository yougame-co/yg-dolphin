// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string>
#include <tuple>

#include <gtest/gtest.h>

#include "BrawlOnline/Online/RoomMessages.h"
#include "Core/Orca/BoProto/Mm.h"

namespace
{
using namespace Online::Rooms;

// A room-state is sent to a member. Listing entries and join refusals must never yield a View
// that Rooms can pass on to GameBridge or RoomWatch.
std::string State(const std::string& visibility, int you = 1)
{
  return R"({"type":"room-state","code":"KFQB",)" + visibility +
         R"(,"teams":false,"mode":"1v1","status":"waiting","host":1,"you":)" +
         std::to_string(you) + R"(,"slots":[
    {"slot":1,"open":true,"host":true,"player":{"displayName":"Host","connectCode":"AB#1",
     "ready":false,"team":0,"character":null,"costume":null,"inGame":false}},
    {"slot":2,"open":true,"host":false,"player":null},
    {"slot":3,"open":false,"host":false,"player":null},
    {"slot":4,"open":false,"host":false,"player":null}],"statusText":"Waiting"})";
}

TEST(BoRoomPrivacy, MemberVisibility)
{
  for (const auto& [fields, listed, friends, invite] :
       {std::tuple{R"("public":true)", true, false, false},
        std::tuple{R"("public":false,"friends":true)", false, true, false},
        std::tuple{R"("public":false,"invite":true)", false, false, true},
        std::tuple{R"("public":false,"invite":true,"friends":true)", false, false, true},
        std::tuple{R"("public":false)", false, false, false}})
  {
    SCOPED_TRACE(fields);
    const Message state = Parse(State(fields));
    ASSERT_EQ(state.kind, Message::Kind::RoomState) << state.why;
    ASSERT_TRUE(state.view);
    EXPECT_EQ(state.view->is_public, listed);
    EXPECT_EQ(state.view->friends, friends);
    EXPECT_EQ(state.view->invite, invite);
  }
}

TEST(BoRoomPrivacy, NoMembershipFromListEmptySlotOrRefusal)
{
  const auto list = Parse(R"({"type":"room-list","rooms":[{"code":"KFQB","invite":true}]})");
  EXPECT_FALSE(list.view);
  for (const char* fields : {R"("public":false,"invite":true)", R"("public":false)"})
  {
    const Message empty_slot = Parse(State(fields, 2));
    EXPECT_EQ(empty_slot.kind, Message::Kind::Invalid);
    EXPECT_FALSE(empty_slot.view);
  }
  const auto denied = Parse(R"({"type":"room-error","op":"join","error":"Invite only"})");
  EXPECT_EQ(denied.kind, Message::Kind::RoomError);
  EXPECT_FALSE(denied.view);
}

TEST(BoRoomPrivacy, InviteOnlyNeverRequestsPublicOrFriendsListing)
{
  Request request;
  request.op = Op::Public;
  request.invite = true;
  request.friends = true;
  EXPECT_EQ(RequestJson(request), R"({"invite":true,"public":false,"type":"room-public"})");
}

TEST(BoRoomPrivacy, SkinOnlyTravelsWithTheCostume)
{
  Request request;
  request.op = Op::Ready;
  request.flag = true;
  request.skin = "012345abcdef";
  const auto hidden = RequestJson(request);
  ASSERT_TRUE(hidden);
  EXPECT_EQ(hidden->find("skin"), std::string::npos);
  request.character = 7;
  request.costume = 0;
  const auto shown = RequestJson(request);
  ASSERT_TRUE(shown);
  EXPECT_NE(shown->find(request.skin), std::string::npos);
}

TEST(BoRoomPrivacy, ProbeRequiresAnAdmittedSeat)
{
  using Orca::BoProto::Mm::ParseReply;
  for (const char* fields : {R"("public":false,"invite":true)", R"("public":false)"})
  {
    const auto member = ParseReply(State(fields), 3, 0);
    ASSERT_TRUE(member);
    EXPECT_FALSE(member->rejected);
    EXPECT_EQ(member->room_code, "KFQB");
    const auto empty = ParseReply(State(fields, 2), 3, 0);
    ASSERT_TRUE(empty);
    EXPECT_TRUE(empty->rejected);
    EXPECT_TRUE(empty->room_code.empty());
  }
  const auto refusal =
      ParseReply(R"({"type":"room-error","op":"join","error":"Invite only"})", 3, 0);
  ASSERT_TRUE(refusal);
  EXPECT_TRUE(refusal->rejected);
  EXPECT_TRUE(refusal->room_code.empty());
}
}  // namespace
