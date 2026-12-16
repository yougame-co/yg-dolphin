// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cmath>
#include <limits>
#include <type_traits>

#include <gtest/gtest.h>

#include "Core/Omc/TimeTrim.h"

using Omc::TimeTrim;
using Omc::TimeTrimLog;

namespace
{
constexpr double FRAME = 16683;
}

// Within half a millisecond either way: no change, so sides in step aren't nudged back and forth.
TEST(OmcTimeTrim, LeavesASmallPhaseAlone)
{
  EXPECT_EQ(TimeTrim::PerFrameUs(0, FRAME), 0);
  EXPECT_EQ(TimeTrim::PerFrameUs(0.02, FRAME), 0);   // 334 us ahead
  EXPECT_EQ(TimeTrim::PerFrameUs(-0.02, FRAME), 0);  // 334 us behind
}

// A few milliseconds ahead: slower by half the gap beyond the dead band, spread over one window.
TEST(OmcTimeTrim, SlowsDownWhenAheadAndSpeedsUpWhenBehind)
{
  const double ahead = TimeTrim::PerFrameUs(0.1, FRAME);  // 1668 us ahead
  EXPECT_NEAR(ahead, (1668.3 - 500) / 2 / 30, 0.1);
  EXPECT_GT(ahead, 0);
  EXPECT_NEAR(TimeTrim::PerFrameUs(-0.1, FRAME), -ahead, 1e-9);
}

// Never more than 0.5% slower or 1% faster, however far apart.
TEST(OmcTimeTrim, StaysWithinItsLimits)
{
  EXPECT_NEAR(TimeTrim::PerFrameUs(3, FRAME), 0.005 * FRAME, 1e-9);
  EXPECT_NEAR(TimeTrim::PerFrameUs(-3, FRAME), -0.010 * FRAME, 1e-9);
  EXPECT_EQ(TimeTrim::PerFrameUs(std::numeric_limits<double>::quiet_NaN(), FRAME), 0);
  EXPECT_EQ(TimeTrim::PerFrameUs(1, 0), 0);
}

// Two sides a few milliseconds out of phase, each trimming from the lead it sees, come into step
// within a couple of windows and never swing past each other (the case libomc's whole-frame waits
// never fixed: Orca .37s at 60 ms, 967 rollbacks on one seat and 197 on the other).
TEST(OmcTimeTrim, TwoSidesComeIntoStepWithoutOvershoot)
{
  for (const double start_us : {1200.0, 4000.0, 8000.0, 16000.0, 30000.0})
  {
    double lead_us = start_us;  // side A's lead over side B
    int windows = 0;
    while (std::abs(lead_us) > TimeTrim::DEAD_US + 1 && windows < 100)
    {
      const double a = TimeTrim::PerFrameUs(lead_us / FRAME, FRAME);
      const double b = TimeTrim::PerFrameUs(-lead_us / FRAME, FRAME);
      // A's frames get a longer, B's b shorter: the lead shrinks by both, every frame of a window.
      const double next = lead_us - (a - b) * TimeTrim::WINDOW;
      EXPECT_GE(next, TimeTrim::DEAD_US - 1) << "swung past at start " << start_us;
      lead_us = next;
      ++windows;
    }
    EXPECT_LE(std::abs(lead_us), TimeTrim::DEAD_US + 1) << start_us;
    EXPECT_LE(windows, start_us <= 8000 ? 2 : 6) << start_us;
  }
}

TEST(OmcTimeTrim, LogSumsWhatItDid)
{
  TimeTrimLog log;
  EXPECT_EQ(log.MeanUs(), 0);
  log.Add(0.3, 40);
  log.Add(-0.2, -30);
  log.Add(0.01, 0);
  EXPECT_EQ(log.windows, 3);
  EXPECT_EQ(log.slower, 1);
  EXPECT_EQ(log.faster, 1);
  EXPECT_NEAR(log.MeanUs(), 10.0 / 3, 1e-9);
  EXPECT_NEAR(log.min_ahead, -0.2, 1e-9);
  EXPECT_NEAR(log.max_ahead, 0.3, 1e-9);
}

// Pacing only: the trim is a pure function of the lead it is told about, with no state of its own,
// and its only output is how much longer or shorter the next frames take. It never touches inputs,
// frames or saves, and nothing crosses the wire, so copies with and without it still pair and stay
// in step (orca-lead #121451).
TEST(OmcTimeTrim, IsPurePacingWithNoStateOfItsOwn)
{
  static_assert(std::is_same_v<decltype(&TimeTrim::PerFrameUs), double (*)(double, double)>);
  static_assert(std::is_empty_v<TimeTrim>);
  for (const double lead : {-3.0, -0.4, -0.01, 0.0, 0.02, 0.25, 1.0, 5.0})
  {
    const double first = TimeTrim::PerFrameUs(lead, FRAME);
    for (int i = 0; i < 3; ++i)
      EXPECT_EQ(TimeTrim::PerFrameUs(lead, FRAME), first) << lead;
    // Never so large that a frame would run backwards or double.
    EXPECT_LT(std::abs(first), 0.02 * FRAME) << lead;
  }
}
