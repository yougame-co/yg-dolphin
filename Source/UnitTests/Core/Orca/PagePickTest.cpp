// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <optional>
#include <vector>

#include <gtest/gtest.h>

#include "Core/Orca/UX/PagePick.h"

namespace
{
namespace PagePick = Orca::UX::PagePick;
using Orca::UX::OnlinePick;
using Outcome = PagePick::Outcome;

std::vector<OnlinePick> s_started;
void RecordStart(OnlinePick pick)
{
  s_started.push_back(pick);
}

// A fresh run each time: nothing kept, before "ready", the queues the test says, starts recorded
// in place of AnnounceOnlinePick.
class OrcaPagePick : public testing::Test
{
protected:
  void SetUp() override
  {
    PagePick::Clear();
    s_started.clear();
    PagePick::SetStartForTests(RecordStart);
  }
  void TearDown() override
  {
    PagePick::Clear();
    PagePick::SetStartForTests(nullptr);
    PagePick::SetQueuesForTests(std::nullopt);
  }
  static void Has(bool casual, bool ranked)
  {
    PagePick::SetQueuesForTests(PagePick::Queues{.casual = casual, .ranked = ranked});
  }
};
}  // namespace

TEST_F(OrcaPagePick, ParsesTheTwoQueueWordsOnly)
{
  EXPECT_EQ(PagePick::ParseWord("casual"), OnlinePick::Casual);
  EXPECT_EQ(PagePick::ParseWord("ranked"), OnlinePick::Ranked);
  for (const char* bad : {"", "Casual", "RANKED", "casual ", " casual", "unranked", "friends",
                          "doubles", "rating", "pick-casual", "brawlonline"})
  {
    EXPECT_EQ(PagePick::ParseWord(bad), std::nullopt) << bad;
  }
  EXPECT_EQ(PagePick::Word(OnlinePick::Casual), "casual");
  EXPECT_EQ(PagePick::Word(OnlinePick::Ranked), "ranked");
  EXPECT_EQ(PagePick::CapWord(OnlinePick::Casual), "pick-casual");
  EXPECT_EQ(PagePick::CapWord(OnlinePick::Ranked), "pick-ranked");
}

TEST_F(OrcaPagePick, OffersACapForEachQueueThisRunHas)
{
  Has(false, false);
  EXPECT_EQ(PagePick::OfferedCaps(), "");
  Has(true, false);
  EXPECT_EQ(PagePick::OfferedCaps(), " pick-casual");
  Has(false, true);
  EXPECT_EQ(PagePick::OfferedCaps(), " pick-ranked");
  Has(true, true);
  EXPECT_EQ(PagePick::OfferedCaps(), " pick-casual pick-ranked");
  EXPECT_FALSE(PagePick::Queues{.casual = true}.Has(OnlinePick::Friends));
  EXPECT_FALSE(PagePick::Queues{.casual = true}.Has(OnlinePick::BrawlOnline));
}

TEST_F(OrcaPagePick, APickBeforeTheBootIsKeptThenStartedOnceTheBackendCanSearch)
{
  Has(true, false);
  EXPECT_EQ(PagePick::Request(OnlinePick::Casual), Outcome::Kept);
  EXPECT_EQ(PagePick::Pending(), OnlinePick::Casual);
  // Before "ready" nothing starts, whatever the backend says.
  EXPECT_EQ(PagePick::Boundary(true, false), Outcome::Waiting);
  EXPECT_EQ(PagePick::Ready(), Outcome::Kept);
  // The game isn't on its menus yet.
  EXPECT_EQ(PagePick::Boundary(false, false), Outcome::Waiting);
  EXPECT_TRUE(s_started.empty());
  EXPECT_EQ(PagePick::Boundary(true, false), Outcome::Started);
  EXPECT_EQ(s_started, std::vector{OnlinePick::Casual});
  EXPECT_EQ(PagePick::Pending(), std::nullopt);
  // Once.
  EXPECT_EQ(PagePick::Boundary(true, false), Outcome::Waiting);
  EXPECT_EQ(s_started.size(), 1u);
}

TEST_F(OrcaPagePick, APickAfterTheBootWaitsForTheBackendToo)
{
  Has(true, true);
  EXPECT_EQ(PagePick::Ready(), Outcome::Waiting);
  EXPECT_EQ(PagePick::Request(OnlinePick::Ranked), Outcome::Kept);
  EXPECT_EQ(PagePick::Boundary(false, false), Outcome::Waiting);
  EXPECT_TRUE(s_started.empty());
  EXPECT_EQ(PagePick::Boundary(true, false), Outcome::Started);
  EXPECT_EQ(s_started, std::vector{OnlinePick::Ranked});
}

TEST_F(OrcaPagePick, APickForAQueueThisGameLacksDoesNothing)
{
  // A hosted pool today: casual only.
  Has(true, false);
  // After the boot: dropped at once.
  PagePick::Ready();
  EXPECT_EQ(PagePick::Request(OnlinePick::Ranked), Outcome::NoQueue);
  EXPECT_EQ(PagePick::Pending(), std::nullopt);
  EXPECT_EQ(PagePick::Boundary(true, false), Outcome::Waiting);
  // Before it: kept until the boot is done, then dropped.
  PagePick::Clear();
  EXPECT_EQ(PagePick::Request(OnlinePick::Ranked), Outcome::Kept);
  EXPECT_EQ(PagePick::Ready(), Outcome::NoQueue);
  EXPECT_EQ(PagePick::Pending(), std::nullopt);
  EXPECT_EQ(PagePick::Boundary(true, false), Outcome::Waiting);
  // A game with neither (a profile whose page runs the queue itself).
  Has(false, false);
  EXPECT_EQ(PagePick::Request(OnlinePick::Casual), Outcome::NoQueue);
  EXPECT_EQ(PagePick::Boundary(true, false), Outcome::Waiting);
  // Only the two queue picks are picks at all.
  Has(true, true);
  EXPECT_EQ(PagePick::Request(OnlinePick::Friends), Outcome::NoQueue);
  EXPECT_EQ(PagePick::Pending(), std::nullopt);
  EXPECT_TRUE(s_started.empty());
  EXPECT_EQ(PagePick::Describe(OnlinePick::Ranked, Outcome::NoQueue),
            "queue pick ranked: this game has no ranked queue");
  EXPECT_EQ(PagePick::Describe(OnlinePick::Casual, Outcome::NoQueue),
            "queue pick casual: this game has no casual queue");
}

TEST_F(OrcaPagePick, ADuplicateOrAPickDuringASearchOrMatchIsIgnored)
{
  Has(true, true);
  PagePick::Ready();
  EXPECT_EQ(PagePick::Request(OnlinePick::Casual), Outcome::Kept);
  // A second while one is kept, the same queue or the other.
  EXPECT_EQ(PagePick::Request(OnlinePick::Casual), Outcome::Duplicate);
  EXPECT_EQ(PagePick::Request(OnlinePick::Ranked), Outcome::Duplicate);
  EXPECT_EQ(PagePick::Pending(), OnlinePick::Casual);
  EXPECT_EQ(PagePick::Boundary(true, false), Outcome::Started);
  // Again while the search it started runs: the backend says busy, and the pick is dropped, never
  // kept to start later.
  EXPECT_EQ(PagePick::Request(OnlinePick::Casual), Outcome::Kept);
  EXPECT_EQ(PagePick::Boundary(true, true), Outcome::Busy);
  EXPECT_EQ(PagePick::Pending(), std::nullopt);
  EXPECT_EQ(PagePick::Boundary(true, false), Outcome::Waiting);
  // In a match, where the game isn't on its menus either.
  EXPECT_EQ(PagePick::Request(OnlinePick::Ranked), Outcome::Kept);
  EXPECT_EQ(PagePick::Boundary(false, true), Outcome::Busy);
  EXPECT_EQ(PagePick::Boundary(true, false), Outcome::Waiting);
  EXPECT_EQ(s_started, std::vector{OnlinePick::Casual});
  EXPECT_EQ(PagePick::Describe(OnlinePick::Casual, Outcome::Busy),
            "queue pick casual: a search or match is already under way: ignored");
}

TEST_F(OrcaPagePick, QuitOrTheRunsEndDropsAKeptPick)
{
  Has(true, false);
  EXPECT_EQ(PagePick::Request(OnlinePick::Casual), Outcome::Kept);
  PagePick::Clear();
  EXPECT_EQ(PagePick::Pending(), std::nullopt);
  // The next pick waits for "ready" again.
  EXPECT_EQ(PagePick::Request(OnlinePick::Casual), Outcome::Kept);
  EXPECT_EQ(PagePick::Boundary(true, false), Outcome::Waiting);
  PagePick::Clear();
  PagePick::Ready();
  EXPECT_EQ(PagePick::Boundary(true, false), Outcome::Waiting);
  EXPECT_TRUE(s_started.empty());
}

// Each pick the page sends says what became of it in the game's log, an accepted one too (logged
// under ROLLBACK, which every embedded run has on).
TEST_F(OrcaPagePick, AnAcceptedPickSaysSo)
{
  EXPECT_EQ(PagePick::Describe(OnlinePick::Casual, Outcome::Kept),
            "queue pick casual: accepted, starting at the menus");
  EXPECT_EQ(PagePick::Describe(OnlinePick::Ranked, Outcome::Kept),
            "queue pick ranked: accepted, starting at the menus");
}
