// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <type_traits>

#include <gtest/gtest.h>

#include "Common/PictureGap.h"

using namespace Common::PictureGap;
using namespace std::chrono_literals;

#ifndef ORCA_GAP_TIMING
static_assert(std::is_empty_v<Scope> && std::is_trivially_destructible_v<Scope>);
static_assert((Scope{Work::Draw}, true));  // Constant evaluation excludes timers and atomics.
#endif

namespace
{
void Fields(Meter& meter, int count)
{
  for (int i = 0; i < count; ++i)
    meter.Field();
}
}  // namespace

TEST(PictureGap, OnlyMoreThanTheLimitIsAGap)
{
  Meter meter;
  Gap gap;
  EXPECT_FALSE(meter.Presented(5s, &gap));  // the first picture ends no gap
  EXPECT_FALSE(meter.Presented(5s + 17ms, &gap));
  EXPECT_FALSE(meter.Presented(5s + 117ms, &gap));
  EXPECT_TRUE(meter.Presented(5s + 218ms, &gap));
  EXPECT_EQ(gap.length, Nanoseconds(101ms));
  EXPECT_EQ(Describe(gap), "101ms scene=unknown stalled fields=0");
  EXPECT_FALSE(meter.Presented(5s + 235ms, &gap));
}

TEST(PictureGap, NamesOnlyTheWorkInsideIt)
{
  Meter meter;
  Gap gap;
  meter.Begin(Work::Card, 900ms);
  meter.End(Work::Card, 900ms, 950ms);
  meter.Presented(1000ms, &gap);
  meter.Begin(Work::Compile, 1010ms);
  meter.End(Work::Compile, 1010ms, 1200ms);
  meter.Begin(Work::Compile, 1200ms);
  meter.End(Work::Compile, 1200ms, 1390ms);
  ASSERT_TRUE(meter.Presented(1400ms, &gap));
  gap.scene = "scSelctCharacter";
  EXPECT_EQ(Describe(gap), "400ms scene=scSelctCharacter stalled fields=0 compile=380ms/2");
}

TEST(PictureGap, WorkStillGoingCountsUpToNow)
{
  Meter meter;
  Gap gap;
  meter.Presented(1000ms, &gap);
  meter.Begin(Work::Disc, 1100ms);
  ASSERT_TRUE(meter.Presented(1300ms, &gap));
  EXPECT_EQ(Describe(gap), "300ms scene=unknown stalled fields=0 disc=200ms/1");
  // It ends in the next one, which it never exceeds.
  meter.End(Work::Disc, 1100ms, 1450ms);
  ASSERT_TRUE(meter.Presented(1500ms, &gap));
  EXPECT_EQ(Describe(gap), "200ms scene=unknown stalled fields=0 disc=200ms/1");
}

TEST(PictureGap, TheGameHoldingAPictureIsNotAStall)
{
  Meter meter;
  Gap gap;
  meter.Presented(1000ms, &gap);
  Fields(meter, 60);
  ASSERT_TRUE(meter.Presented(2000ms, &gap));
  EXPECT_TRUE(gap.Held());
  EXPECT_EQ(Describe(gap), "1000ms scene=unknown held fields=60");
  Fields(meter, 12);
  ASSERT_TRUE(meter.Presented(3000ms, &gap));
  EXPECT_FALSE(gap.Held());
}

TEST(PictureGap, SoundAndFocus)
{
  Meter meter;
  Gap gap;
  meter.Presented(1000ms, &gap);
  meter.Sound(1000ms);
  meter.Sound(1010ms);
  meter.Sound(1180ms);
  meter.Focus(false);
  meter.Focus(true);
  ASSERT_TRUE(meter.Presented(1200ms, &gap));
  EXPECT_EQ(Describe(gap), "200ms scene=unknown stalled fields=0 sound-gap=170ms unfocused");
  // The device asks no more: its silence so far. The focus came back before this one.
  ASSERT_TRUE(meter.Presented(1400ms, &gap));
  EXPECT_EQ(Describe(gap), "200ms scene=unknown stalled fields=0 sound-gap=220ms");
}

TEST(PictureGap, APauseIsNoGap)
{
  Meter meter;
  Gap gap;
  meter.Presented(1000ms, &gap);
  meter.Break();
  EXPECT_FALSE(meter.Presented(9000ms, &gap));
  EXPECT_TRUE(meter.Presented(9200ms, &gap));
}
