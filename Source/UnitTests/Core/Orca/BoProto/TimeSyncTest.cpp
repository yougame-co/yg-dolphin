// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/TimeSync.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include <gtest/gtest.h>

namespace Orca::BoProto
{
namespace
{
// Her UpdateTimeSync (GameplaySession.cpp), written out independently: Slippi's dead band of
// -250 us .. 8 ms, 0.5% at most slower, 1% at most faster, over a 3-frame window.
double HerSpeed(double frames_ahead)
{
  constexpr double FRAME_US = 1e6 * 1001.0 / 60000.0;
  const double offset_us = frames_ahead * FRAME_US;
  if (offset_us > -250 && offset_us < 8000)
    return 1.0;
  if (offset_us < 0)
    return 1.0 + std::min(-offset_us / (3 * FRAME_US), 1.0) * 0.01;
  return 1.0 - std::min(offset_us / (3 * FRAME_US), 1.0) * 0.005;
}

// The pairs stock 0.2.49 itself logged in the m2c full3 rerun ("gprb net start: frame N: G frames
// ahead, speed S"), and the gaps our seat logged: the trim is hers to four places.
TEST(BoProtoTimeSync, TrimMatchesHersOnLoggedGaps)
{
  const std::pair<double, double> stock[] = {{5.73, 0.9950}, {-3.12, 1.0100}, {-2.90, 1.0097},
                                             {1.83, 0.9970},  {0.02, 1.0000},  {1.21, 0.9980},
                                             {0.38, 1.0000}};
  for (const auto& [gap, logged] : stock)
  {
    SCOPED_TRACE(gap);
    EXPECT_NEAR(TimeSync::Speed(gap), logged, 0.00006);  // logged to 4 places
    EXPECT_DOUBLE_EQ(TimeSync::Speed(gap), HerSpeed(gap));
  }
  for (const double gap : {-0.98, -1.46, -0.02, -0.06, -1.00, 0.04, -0.23, -1.12, 0.47, 0.49})
  {
    SCOPED_TRACE(gap);
    EXPECT_DOUBLE_EQ(TimeSync::Speed(gap), HerSpeed(gap));
  }
}

// GekkoNet's AdvantageHistory: 26 samples of each side's advantage, the gap halved
// ((avg_local - avg_remote) / 2), each advantage counting its own side's delay once.
TEST(BoProtoTimeSync, FramesAheadIsGekkoNetsHalvedAverage)
{
  TimeSync sync;
  // Our advantage 3 (1 frame of gap plus our delay 2), hers 1 (her delay 2, 1 frame behind):
  // a 1-frame lead, as GekkoNet reads it.
  for (int frame = 0; frame < 26; ++frame)
    sync.Sample(1, frame, 3, 1);
  EXPECT_DOUBLE_EQ(sync.AverageLocal(), 3.0);
  EXPECT_DOUBLE_EQ(sync.AverageRemote(), 1.0);
  EXPECT_DOUBLE_EQ(sync.FramesAhead(), 1.0);
  // Half the history moves: half the change.
  for (int frame = 26; frame < 39; ++frame)
    sync.Sample(1, frame, 2, 2);
  EXPECT_DOUBLE_EQ(sync.AverageLocal(), 2.5);
  EXPECT_DOUBLE_EQ(sync.AverageRemote(), 1.5);
  EXPECT_DOUBLE_EQ(sync.FramesAhead(), 0.5);
  // The same gap read from the other side has the other sign (her convention as ours).
  TimeSync other;
  for (int frame = 0; frame < 26; ++frame)
    other.Sample(0, frame, 1, 3);
  EXPECT_DOUBLE_EQ(other.FramesAhead(), -1.0);
}
TEST(BoProtoTimeSync, FollowsOnlyTheSlowestOfThree)
{
  TimeSync sync;
  const auto start = TimeSync::Clock::time_point{};
  const LinkTiming timing{32, 1, true, true};
  for (int frame = 0; frame <= 180; ++frame)
  {
    sync.Sample(0, frame, 2, 4);
    sync.Sample(1, frame, 2, 2);
    sync.Sample(3, frame, 5, -1);
    const auto now = start + std::chrono::milliseconds(20 * frame);
    auto pace = sync.Update(frame, now, 2, timing, false);
    if (frame == 150)
    {
      EXPECT_DOUBLE_EQ(sync.FramesAhead(), 3);
      EXPECT_DOUBLE_EQ(sync.AverageLocal(), 5);
      EXPECT_DOUBLE_EQ(sync.AverageRemote(), -1);
      EXPECT_TRUE(sync.Following());
      EXPECT_NEAR(sync.PeerFps(), 50, 0.001);
      EXPECT_DOUBLE_EQ(pace.speed, 0.95);
    }
  }
  sync.Remove(3);
  EXPECT_DOUBLE_EQ(sync.FramesAhead(), -1);
  for (int frame = 181; frame <= 206; ++frame)
    sync.Sample(3, frame, 3, 2);
  EXPECT_DOUBLE_EQ(sync.FramesAhead(), -1);  // exactly +0.5 is below the cutoff
  sync.Sample(3, 207, 4, 2);
  EXPECT_GT(sync.FramesAhead(), 0.5);
  sync.Remove(3);
  sync.Remove(0);
  sync.Remove(1);
  EXPECT_EQ(sync.FramesAhead(), 0);
}

TEST(BoProtoTimeSync, SleepPollCorrectsFollowThreshold)
{
  for (bool sleep_poll : {false, true})
  {
    TimeSync sync;
    for (int frame = 0; frame <= 150; ++frame)
    {
      sync.Sample(1, frame, 4, 0);
      sync.Sample(2, frame, 2, 2);
      sync.Sample(3, frame, 2, 2);
      const auto now = TimeSync::Clock::time_point{} + std::chrono::milliseconds(20 * frame);
      sync.Update(frame, now, 2, {96, 0, true, sleep_poll}, false);
    }
    EXPECT_EQ(sync.Following(), !sleep_poll);
  }
}
}  // namespace
}  // namespace Orca::BoProto
