// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "Core/Omc/Match.h"

using Omc::SpeedBoundary;
using Omc::SpeedFacts;

namespace
{
// A live match's forward frame with inputs, against one other build.
SpeedFacts LiveFrame()
{
  SpeedFacts facts;
  facts.live = true;
  facts.running = true;
  facts.peers = 1;
  facts.rerun_total = 12;
  return facts;
}
}  // namespace

TEST(OmcSpeedBoundary, ALiveForwardFrameCounts)
{
  const Orca::Perf::Boundary boundary = SpeedBoundary(LiveFrame());
  EXPECT_TRUE(boundary.first_run);
  EXPECT_FALSE(boundary.excluded);
  EXPECT_FALSE(boundary.menu);
  EXPECT_FALSE(boundary.hidden);
  EXPECT_FALSE(boundary.held);
  EXPECT_EQ(boundary.peers, 1);
  EXPECT_EQ(boundary.rerun_total, 12u);
  EXPECT_EQ(boundary.paused_total.count(), 0);
}

TEST(OmcSpeedBoundary, OnlyLiveWaitingFramesCanReportMenuProgress)
{
  SpeedFacts facts;
  facts.live = true;
  EXPECT_FALSE(SpeedBoundary(facts).menu);  // Setup and countdown.
  facts.waiting = true;
  EXPECT_TRUE(SpeedBoundary(facts).menu);
  EXPECT_TRUE(SpeedBoundary(facts).excluded);
  facts.unthrottled = true;
  EXPECT_FALSE(SpeedBoundary(facts).menu);
  facts.unthrottled = false;
  facts.over = true;
  EXPECT_FALSE(SpeedBoundary(facts).menu);
  facts.over = false;
  facts.live = false;
  EXPECT_FALSE(SpeedBoundary(facts).menu);  // Replay.
}

TEST(OmcSpeedBoundary, AReRunIsNeverAForwardFrame)
{
  SpeedFacts facts = LiveFrame();
  facts.resimulating = true;
  const Orca::Perf::Boundary boundary = SpeedBoundary(facts);
  EXPECT_FALSE(boundary.first_run);
  // Its time goes to the next forward frame, which still counts.
  EXPECT_FALSE(boundary.excluded);
}

TEST(OmcSpeedBoundary, FramesThatAreNotThisMachinesRateAreExcluded)
{
  const auto excluded = [](void (*change)(SpeedFacts&)) {
    SpeedFacts facts = LiveFrame();
    change(facts);
    return SpeedBoundary(facts).excluded;
  };
  EXPECT_TRUE(excluded([](SpeedFacts& f) { f.live = false; }));  // a replay
  EXPECT_TRUE(excluded([](SpeedFacts& f) { f.running = false; }));  // the start, the countdown
  EXPECT_TRUE(excluded([](SpeedFacts& f) { f.over = true; }));
  EXPECT_TRUE(excluded([](SpeedFacts& f) { f.finished = true; }));
  EXPECT_TRUE(excluded([](SpeedFacts& f) { f.unthrottled = true; }));
}

TEST(OmcSpeedBoundary, HiddenAndHeldPassThrough)
{
  SpeedFacts facts = LiveFrame();
  facts.hidden = true;
  facts.held = true;
  facts.held_frames = 3;
  const Orca::Perf::Boundary boundary = SpeedBoundary(facts);
  EXPECT_TRUE(boundary.hidden);
  EXPECT_TRUE(boundary.held);
  EXPECT_EQ(boundary.held_frames, 3);
  // The meter itself drops hidden and held frames from the valid ones; they are not excluded.
  EXPECT_FALSE(boundary.excluded);
}
