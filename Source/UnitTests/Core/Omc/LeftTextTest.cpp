// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "Core/Omc/LeftText.h"

using Omc::LeftText;

// libomc's lobby limit ran out: the one who didn't press Start is named, whichever side timed out
// ([reference]: the host had pressed Start and read "You didn't start the match").
TEST(OmcLeftText, LobbyNamesThemWhenTheirPicksNeverCame)
{
  EXPECT_EQ(LeftText("lobby", "Fleet 29", true, false, true),
            "Fleet 29 didn't press Start in 3 minutes");
}

TEST(OmcLeftText, LobbyNamesYouWhenYourPicksNeverCame)
{
  EXPECT_EQ(LeftText("lobby", "Fleet 29", false, true, true),
            "You didn't press Start in 3 minutes");
}

TEST(OmcLeftText, LobbyWithBothOrNeitherIn)
{
  EXPECT_EQ(LeftText("lobby", "Fleet 29", true, true, false),
            "The match didn't start in 3 minutes. Try again");
  EXPECT_EQ(LeftText("lobby", "Fleet 29", false, false, true),
            "The match didn't start in 3 minutes. Try again");
}

TEST(OmcLeftText, LoadOnSelectScreens)
{
  EXPECT_EQ(LeftText("load", "Fleet 29", true, false, true), "Fleet 29's game didn't finish loading");
}

TEST(OmcLeftText, LoadHereOnSelectScreens)
{
  EXPECT_EQ(LeftText("load-here", "Fleet 29", false, false, true),
            "This game didn't finish loading in time");
}

TEST(OmcLeftText, PicksWhileChoosing)
{
  EXPECT_EQ(LeftText("picks", "Fleet 29", false, false, true), "Fleet 29 stopped waiting for your pick");
  EXPECT_EQ(LeftText("start", "Fleet 29", true, false, true), "Fleet 29 didn't finish picking in time");
}

// Brawl Online sends "picks" from either side's clock, so also when its own player was too slow.
TEST(OmcLeftText, PicksNamesThemWhenOnlyTheirsIsMissing)
{
  EXPECT_EQ(LeftText("picks", "Fleet 29", true, false, true), "Fleet 29 didn't finish picking in time");
  EXPECT_EQ(LeftText("picks", "Fleet 29", false, true, true), "Fleet 29 stopped waiting for your pick");
  EXPECT_EQ(LeftText("picks", "Fleet 29", true, true, true), "Fleet 29 stopped waiting for your pick");
}

// After a match (or while choosing) a lost link still reads as them leaving.
TEST(OmcLeftText, TimeoutAndQuitAfterMatchSayLeft)
{
  EXPECT_EQ(LeftText("timeout", "Fleet 29", true, false, true), "Fleet 29 left");
  EXPECT_EQ(LeftText("quit", "Fleet 29", false, false, true), "Fleet 29 left");
}

TEST(OmcLeftText, BeforeMatchKeepsConnectionTexts)
{
  EXPECT_EQ(LeftText("unreachable", "Fleet 29", true, false, false),
            "Couldn't connect to your opponent. Try again");
  EXPECT_EQ(LeftText("timeout", "Fleet 29", true, false, false),
            "The connection to the other player was lost");
  EXPECT_EQ(LeftText("error", "Fleet 29", true, false, false),
            "The match was ended: the two games don't agree on it");
  EXPECT_EQ(LeftText("", "Fleet 29", true, false, false), "Fleet 29 left");
}
