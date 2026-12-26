// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BrawlOnline/Refusal.h"

#include <gtest/gtest.h>

namespace Orca::BrawlOnline::Refusal
{
namespace
{
// Her matchmaker's answer to 0.2.49 on 12-16 ("Rooms: hello refused: ..."): the player only heard
// the game's error sound.
TEST(OrcaBrawlOnlineRefusal, AnUpdateRefusalNamesTheVersionItNeeds)
{
  EXPECT_EQ(NoticeFor("Close Dolphin and update to 0.2.53"),
            "Brawl Online needs an update (needs 0.2.53). YouGame is getting it.");
  EXPECT_EQ(NoticeFor("Please UPDATE your client"),
            "Brawl Online needs an update. YouGame is getting it.");
}

TEST(OrcaBrawlOnlineRefusal, OtherRefusalsShowHerText)
{
  EXPECT_EQ(NoticeFor("Couldn't connect to bob."), "Brawl Online: Couldn't connect to bob.");
  EXPECT_EQ(NoticeFor(""), std::nullopt);
}
}  // namespace
}  // namespace Orca::BrawlOnline::Refusal
