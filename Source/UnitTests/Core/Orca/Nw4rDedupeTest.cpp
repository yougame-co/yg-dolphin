// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "Core/Orca/Audio/Nw4rDedupe.h"

namespace
{
using Orca::Audio::Nw4rDedupe;

TEST(OrcaNw4r, ReattachesOneOccurrencePerStartAcrossCorrections)
{
  Nw4rDedupe history;
  history.Begin(4);
  history.Attached(7, 100, 10, false);
  history.Attached(7, 200, 20, false);
  history.End();
  history.Begin(4);
  EXPECT_TRUE(history.IgnoreStop(200));
  const auto same = history.Match(7, 20);
  ASSERT_TRUE(same);
  EXPECT_EQ(same->object, 200u);
  history.Reattaching(*same);
  history.Attached(7, 200, 20, false);
  EXPECT_FALSE(history.IgnoreStop(200));
  const auto moved = history.Match(7, 30);
  ASSERT_TRUE(moved);
  EXPECT_EQ(moved->object, 100u);
  history.Reattaching(*moved);
  history.Attached(7, 100, 30, false);
  EXPECT_FALSE(history.Match(7, 40));
  history.End();
  EXPECT_FALSE(history.NextStop());
  history.Begin(4);
  const auto again = history.Match(7, 30);
  ASSERT_TRUE(again);
  EXPECT_EQ(again->generation, moved->generation);
  EXPECT_EQ(again->object, moved->object);
  EXPECT_EQ(again->handle, 30u);
}

TEST(OrcaNw4r, StopsOnlyUnmatchedNonStreamsAndKeepsCorrectedStarts)
{
  Nw4rDedupe history;
  history.Begin(0);
  history.Attached(1, 100, 10, true);
  history.Attached(2, 200, 20, false);
  history.End();
  history.Begin(0);
  EXPECT_FALSE(history.Match(3, 30));
  history.Attached(3, 300, 30, false);
  EXPECT_FALSE(history.NextStop());
  history.End();
  const auto stop = history.NextStop();
  ASSERT_TRUE(stop);
  EXPECT_EQ(stop->object, 200u);
  EXPECT_TRUE(history.Current(*stop));
  EXPECT_FALSE(history.NextStop());
  history.Begin(0);
  EXPECT_TRUE(history.Match(3, 30));
  EXPECT_FALSE(history.Match(2, 20));
}

TEST(OrcaNw4r, ReusedPoolObjectsAndWrappedTags)
{
  Nw4rDedupe history;
  history.Begin(1);
  history.Attached(1, 100, 10, false);
  history.Attached(2, 200, 20, false);
  history.End();
  history.Begin(2);
  history.Attached(1, 100, 10, false);
  history.Attached(2, 200, 20, false);
  history.End();
  history.Begin(1);
  EXPECT_TRUE(history.IgnoreStop(100));  // Frame 2 owns it.
  const auto gone = history.Match(1, 10);
  ASSERT_TRUE(gone);
  EXPECT_FALSE(history.Current(*gone));
  history.End();
  const auto stale = history.NextStop();
  ASSERT_TRUE(stale);
  EXPECT_FALSE(history.Current(*stale));
  history.Begin(2 + Rollback::RegionRing::SLOTS);
  EXPECT_FALSE(history.Match(1, 10));
  EXPECT_FALSE(history.IgnoreStop(100));
  history.End();
  EXPECT_FALSE(history.NextStop());
}
}  // namespace
