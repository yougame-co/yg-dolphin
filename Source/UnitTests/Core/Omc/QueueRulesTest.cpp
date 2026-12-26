// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "Core/Omc/QueueRules.h"

using namespace Omc::QueueRules;

namespace
{
constexpr const char* PROPOSAL = "0123456789abcdef0123456789abcdef";
}

TEST(OmcQueueRules, BeforeTheFirstCheckpointFromFindAMatchItSearchesAgain)
{
  for (const Cause cause : {Cause::TheyLeft, Cause::GaveUp})
  {
    const End end = After(0, true, cause);
    EXPECT_FALSE(end.receipt);
    EXPECT_TRUE(end.requeue);
  }
  // This player chose to leave: the menu, not the queue.
  EXPECT_FALSE(After(0, true, Cause::Quit).requeue);
}

TEST(OmcQueueRules, ByJoinCodeItGoesBackToTheMenu)
{
  for (const Cause cause : {Cause::TheyLeft, Cause::GaveUp, Cause::Quit})
  {
    const End end = After(0, false, cause);
    EXPECT_FALSE(end.receipt);
    EXPECT_FALSE(end.requeue);
  }
}

TEST(OmcQueueRules, AfterTheFirstCheckpointItEndsAsAMatch)
{
  for (const bool queued : {true, false})
  {
    for (const Cause cause : {Cause::TheyLeft, Cause::GaveUp, Cause::Quit})
    {
      const End end = After(1, queued, cause);
      EXPECT_TRUE(end.receipt);
      EXPECT_FALSE(end.requeue);
      EXPECT_FALSE(end.didnt_start);
    }
  }
}

// They quit a shared-queue match in play: it ends as any other, and the one who stayed searches again.
TEST(OmcQueueRules, WhoStayedAfterAQuitSearchesAgain)
{
  for (const bool queued : {true, false})
  {
    const End played = After(3, queued, Cause::TheyQuit);
    EXPECT_TRUE(played.receipt);
    EXPECT_EQ(played.requeue, queued);
    EXPECT_FALSE(played.didnt_start);
    EXPECT_EQ(OnClose(false, Cause::TheyQuit, played),
              queued ? FollowUp::Requeue : FollowUp::AfterResults);
    const End early = After(0, queued, Cause::TheyQuit);
    EXPECT_FALSE(early.receipt);
    EXPECT_EQ(early.requeue, queued);
    EXPECT_FALSE(early.didnt_start);
  }
}

// The other player's game can't play this one ("engine-release", before the first checkpoint): the search ends
// with that said, never searching again into the same game; after a checkpoint it is a match as any other.
TEST(OmcQueueRules, AnIncompatibleGameEndsTheSearch)
{
  for (const bool queued : {true, false})
  {
    const End end = After(0, queued, Cause::Incompatible);
    EXPECT_FALSE(end.receipt);
    EXPECT_FALSE(end.requeue);
    EXPECT_FALSE(end.didnt_start);
    EXPECT_EQ(OnClose(false, Cause::Incompatible, end), FollowUp::AfterResults);
    EXPECT_TRUE(After(1, queued, Cause::Incompatible).receipt);
  }
}

TEST(OmcQueueRules, DidntStartOnlyFromTheSideThatEndedIt)
{
  EXPECT_TRUE(After(0, true, Cause::GaveUp).didnt_start);
  EXPECT_TRUE(After(0, false, Cause::Quit).didnt_start);
  // The side the other player left never says it: the matchmaker puts it back itself.
  EXPECT_FALSE(After(0, true, Cause::TheyLeft).didnt_start);
}

TEST(OmcQueueRules, TheMessageSaysItSearchesAgain)
{
  EXPECT_EQ(RequeueText("Couldn't reach the other player. Try again"),
            "Couldn't reach the other player. Searching again...");
  EXPECT_EQ(RequeueText("YouGame couldn't connect you to your opponent. Please try again."),
            "YouGame couldn't connect you to your opponent. Searching again...");
  EXPECT_EQ(RequeueText("Your opponent left."), "Your opponent left. Searching again...");
  EXPECT_EQ(RequeueText("Ann left"), "Ann left. Searching again...");
  EXPECT_EQ(RequeueText(""), "Searching again...");
}

TEST(OmcQueueRules, ABrokenOffCupMatchNamesTheWayBack)
{
  EXPECT_EQ(ComeBackText("Time to pick ran out", 5),
            "Time to pick ran out. Come back within 5 minutes to play on.");
  EXPECT_EQ(ComeBackText("The match didn't start in 3 minutes. Try again", 5),
            "The match didn't start in 3 minutes. Come back within 5 minutes to play on.");
  EXPECT_EQ(ComeBackText("", 5), "The match stopped. Come back within 5 minutes to play on.");
}

TEST(OmcQueueRules, MessagesAreWhatRoomsReads)
{
  EXPECT_EQ(Accept(PROPOSAL), std::string("{\"type\":\"accept\",\"proposal\":\"") + PROPOSAL + "\"}");
  // With this seat's proof, as rooms reads it; anything but an object is left out.
  EXPECT_EQ(Accept(PROPOSAL, R"({"session":"AA=="})"),
            std::string("{\"type\":\"accept\",\"proposal\":\"") + PROPOSAL +
                R"(","identity":{"session":"AA=="}})");
  EXPECT_EQ(Accept(PROPOSAL, "null"), Accept(PROPOSAL));
  EXPECT_EQ(Accept("0123", R"({"session":"AA=="})"), "");
  EXPECT_EQ(DidntStart(PROPOSAL),
            std::string("{\"type\":\"didnt-start\",\"proposal\":\"") + PROPOSAL + "\"}");
  EXPECT_EQ(Ping(1500), "{\"t\":\"ping\",\"at\":1500}");
  // Not a proposal id: nothing goes out.
  EXPECT_EQ(Accept("0123"), "");
  EXPECT_EQ(Accept("0123456789ABCDEF0123456789ABCDEF"), "");
  EXPECT_EQ(DidntStart("\"},{\"t\":\"cancel"), "");
}

TEST(OmcQueueRules, AServerSentenceIsOnePlainLine)
{
  using Omc::QueueRules::PlainLine;
  EXPECT_EQ(PlainLine("You won this match."), "You won this match.");
  EXPECT_EQ(PlainLine(" You\r\n\t won\x01\x7f \xc2\xa0this  match.\n"), "You won this match.");
  EXPECT_EQ(PlainLine("Z\xc3\xbcrich \xf0\x9f\x8f\x86"), "Z\xc3\xbcrich \xf0\x9f\x8f\x86");
  // Broken bytes, an overlong slash, a surrogate, direction marks and a cut last character.
  EXPECT_EQ(PlainLine("a\xff\xc0\xaf\xed\xa0\x80" "b\xe2\x80\xae" "c\xe2\x81\xa6" "d\xc3"), "abcd");
  EXPECT_EQ(PlainLine(std::string("one\0two", 7)), "onetwo");
  EXPECT_EQ(PlainLine(" \n\t"), "");
  EXPECT_EQ(PlainLine(std::string(90, 'x')), std::string(90, 'x'));
  EXPECT_EQ(PlainLine(std::string(5000, 'x')), std::string(87, 'x') + "...");
}

TEST(OmcQueueRules, OnlyTwoExactSetRoomRefusalsAreFinal)
{
  for (const auto* answer : {"401", "401: expired", "404 [no_room]", "404 [no_room]: gone"})
  {
    const auto text = std::string("the rooms server answered ") + answer;
    EXPECT_TRUE(SetRoomRefused("refused", text));
    EXPECT_FALSE(SetRoomRefused("network", text));
  }
  for (const auto* answer : {"", "4010", "401 [busy]", "401: ", "401 extra", "404", "404 no_room",
                             "404 [no_room2]", "404 [no_room] unexpected", "404 [no_room",
                             "503 [busy]: retry", "503: the rooms server answered 401"})
    EXPECT_FALSE(SetRoomRefused("refused", std::string("the rooms server answered ") + answer));
  EXPECT_FALSE(SetRoomRefused("refused", "proxy: the rooms server answered 401"));
}

TEST(OmcQueueRules, FramesInEitherWire)
{
  EXPECT_EQ(Kind("matched", ""), "matched");
  EXPECT_EQ(Kind("", "go"), "go");
  EXPECT_EQ(Kind("", ""), "");
}

TEST(OmcQueueRules, DidntStartOnlyForAFailedLinkWithinTheGrace)
{
  EXPECT_TRUE(LinkFailed("close", "unreachable"));
  EXPECT_TRUE(LinkFailed("close", "peer_silent"));
  EXPECT_FALSE(LinkFailed("close", "closed"));
  EXPECT_FALSE(LinkFailed("path", "unreachable"));

  EXPECT_TRUE(MaySendDidntStart(PROPOSAL, 0, false));
  EXPECT_TRUE(MaySendDidntStart(PROPOSAL, GO_GRACE_MS - 1, false));
  EXPECT_FALSE(MaySendDidntStart(PROPOSAL, GO_GRACE_MS, false));
  // A match that connected is a match.
  EXPECT_FALSE(MaySendDidntStart(PROPOSAL, 1000, true));
  EXPECT_FALSE(MaySendDidntStart("", 1000, false));
}

// After a requeue and a new go, the new match's link doesn't exist yet: a late close from the
// previous match's link is not this match's.
TEST(OmcQueueRules, OnlyThisMatchsLinkCounts)
{
  EXPECT_TRUE(OurLink(7, u16{7}, std::nullopt));
  EXPECT_TRUE(OurLink(7, std::nullopt, u16{7}));
  EXPECT_TRUE(OurLink(7, u16{8}, u16{7}));
  EXPECT_FALSE(OurLink(7, u16{8}, std::nullopt));
  EXPECT_FALSE(OurLink(7, std::nullopt, std::nullopt));
}

// The link settled NO (LINK_WAIT, or no link at all) before the library's direct close: the failed
// start tells didnt-start itself. A start failed by the other side's NO leaves it to them.
TEST(OmcQueueRules, AFailedStartTellsDidntStartWhenOurLinkFailed)
{
  EXPECT_TRUE(DidntStartOnFail(true, PROPOSAL, 22'000, false));
  EXPECT_FALSE(DidntStartOnFail(false, PROPOSAL, 22'000, false));
  EXPECT_FALSE(DidntStartOnFail(true, PROPOSAL, GO_GRACE_MS, false));
  EXPECT_FALSE(DidntStartOnFail(true, "", 22'000, false));
  EXPECT_FALSE(DidntStartOnFail(true, PROPOSAL, 22'000, true));
}

// A dead other copy (it never came to the room, or the room closed first) gets didnt-start from
// this side too, within the grace; a start the other player failed is theirs to tell.
TEST(OmcQueueRules, ADeadOtherCopyGetsDidntStart)
{
  EXPECT_TRUE(DidntStartFor(StartFail::NoOpponent, PROPOSAL, 60'000, false));
  EXPECT_TRUE(DidntStartFor(StartFail::RoomClosed, PROPOSAL, 1'000, false));
  EXPECT_TRUE(DidntStartFor(StartFail::LinkFailed, PROPOSAL, 22'000, false));
  EXPECT_FALSE(DidntStartFor(StartFail::Other, PROPOSAL, 1'000, false));
  EXPECT_FALSE(DidntStartFor(StartFail::NoOpponent, PROPOSAL, GO_GRACE_MS, false));
  // Not an accept=1 search: no proposal from its go.
  EXPECT_FALSE(DidntStartFor(StartFail::RoomClosed, "", 1'000, false));
  EXPECT_EQ(PathName(StartFail::NoOpponent), "the other player didn't arrive");
  EXPECT_EQ(PathName(StartFail::RoomClosed), "the room closed before the match");
  EXPECT_NE(PathName(StartFail::LinkFailed), PathName(StartFail::NoOpponent));
}

// Under an app without netOpen accept, the search hears plain `t` frames and matched: never on the
// open protocol, so nothing is held for didnt-start. A `type` frame or a proposal opts it in.
TEST(OmcQueueRules, AnOlderAppStaysOnMatched)
{
  EXPECT_FALSE(OptedIn("waiting", ""));
  EXPECT_FALSE(OptedIn("matched", ""));
  EXPECT_FALSE(HoldAfter(false, "matched", ""));
  EXPECT_FALSE(HoldAfter(false, "go", PROPOSAL));

  EXPECT_TRUE(OptedIn("", "waiting"));
  EXPECT_TRUE(OptedIn("proposal", ""));
  EXPECT_TRUE(HoldAfter(true, "go", PROPOSAL));
  EXPECT_FALSE(HoldAfter(true, "matched", PROPOSAL));
  EXPECT_FALSE(HoldAfter(true, "go", ""));
}

TEST(OmcQueueRules, APeersRoomClosedIsTheyLeftWhileOurLobbyIsOpen)
{
  // The guest's Stop game: its bye says room_closed, the host's room is open and quiet.
  EXPECT_FALSE(LinkRoomClosedIsLobby(false, true));
  // The host closed the lobby: rooms said roomClosed first, or this side's socket is gone.
  EXPECT_TRUE(LinkRoomClosedIsLobby(true, true));
  EXPECT_TRUE(LinkRoomClosedIsLobby(false, false));

  EXPECT_TRUE(RoomEnding("roomClosed"));
  EXPECT_TRUE(RoomEnding("ended"));
  EXPECT_TRUE(RoomEnding("end"));
  EXPECT_FALSE(RoomEnding("leave"));
  EXPECT_FALSE(RoomEnding("away"));
}

TEST(OmcQueueRules, AClosedRoomIsNamedAsClosed)
{
  EXPECT_STREQ(RoomClosedLine(4001), "The host removed you from this room.");
  EXPECT_STREQ(RoomClosedLine(4012), "The host ended the room.");
  EXPECT_STREQ(RoomClosedLine(4013), "The lobby was closed.");
  // A finished match whose other player left, and a room the server reset.
  EXPECT_STREQ(RoomClosedLine(4004), "The room was closed.");
  EXPECT_STREQ(RoomClosedLine(4011), "The room was closed.");
  // The network, another window and an outdated version have words of their own.
  for (const int code : {0, 1000, 1006, 1008, 1012, 4000, 4003})
    EXPECT_EQ(RoomClosedLine(code), nullptr) << code;
}

TEST(OmcQueueRules, TimersAreRooms)
{
  EXPECT_EQ(ACCEPT_MS, 5'000u);
  EXPECT_EQ(GO_GRACE_MS, 90'000u);
  // Well inside rooms' 75 s of silence.
  EXPECT_LT(PING_MS * 4, 75'000u);
  EXPECT_EQ(REDIAL_MS, 60'000u);
}
