// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cmath>
#include <limits>
#include <type_traits>

#include <gtest/gtest.h>

#include "Core/Rollback/CatchUp.h"

using Rollback::CatchUp;

// A re-run that leaves the next frame only a little late: made up at once, as before, and nothing owed.
TEST(OmcCatchUp, MakesUpASmallLatenessAtOnce)
{
  CatchUp c;
  EXPECT_EQ(c.AfterRerun(0), 0);
  EXPECT_EQ(c.AfterRerun(1.5), 0);
  EXPECT_EQ(c.AfterRerun(CatchUp::FREE_MS), 0);
  EXPECT_EQ(c.AfterRerun(-3), 0);
  EXPECT_EQ(c.AfterRerun(std::numeric_limits<double>::quiet_NaN()), 0);
  EXPECT_EQ(c.Owed(), 0);
  EXPECT_EQ(c.Take(), 0);
  EXPECT_EQ(c.Bursts(), 0);
}

// A 9 ms re-run: the schedule moves 9 ms later now (no burst of fast frames), and the 9 ms come back
// 2 ms a frame over the next five frames.
TEST(OmcCatchUp, SpreadsABigLatenessOverTheNextFrames)
{
  CatchUp c;
  EXPECT_DOUBLE_EQ(c.AfterRerun(9), 9);
  EXPECT_DOUBLE_EQ(c.Owed(), 9);
  double back = 0;
  int frames = 0;
  while (const double t = c.Take())
  {
    EXPECT_LE(t, CatchUp::STEP_MS);
    back += t;
    ++frames;
  }
  EXPECT_DOUBLE_EQ(back, 9);
  EXPECT_EQ(frames, 5);
  EXPECT_EQ(c.Owed(), 0);
  EXPECT_EQ(c.Bursts(), 1);
  EXPECT_EQ(c.Frames(), 5);
  EXPECT_DOUBLE_EQ(c.MeanMs(), 1.8);
  EXPECT_DOUBLE_EQ(c.MaxLateMs(), 9);
}

// Owed time adds up across re-runs, never past MAX_DEBT_MS; the rest is dropped and counted.
TEST(OmcCatchUp, CapsWhatIsOwedAndCountsTheRestAsDropped)
{
  CatchUp c;
  EXPECT_DOUBLE_EQ(c.AfterRerun(60), 60);
  EXPECT_DOUBLE_EQ(c.AfterRerun(70), 70);
  EXPECT_DOUBLE_EQ(c.Owed(), CatchUp::MAX_DEBT_MS);
  EXPECT_DOUBLE_EQ(c.DroppedMs(), 30);
  EXPECT_EQ(c.Bursts(), 2);
  EXPECT_DOUBLE_EQ(c.MaxLateMs(), 70);
}

// A stall or wait gives the time back: nothing stays owed, the counts stay for the match's log line.
TEST(OmcCatchUp, AStallClearsWhatIsOwed)
{
  CatchUp c;
  c.AfterRerun(12);
  c.Take();
  c.Clear();
  EXPECT_EQ(c.Owed(), 0);
  EXPECT_EQ(c.Take(), 0);
  EXPECT_EQ(c.Bursts(), 1);
  EXPECT_EQ(c.Frames(), 1);
}

// Pacing only: the policy holds nothing but its own numbers, so it can't reach game state, and over
// a match it never takes back more than the lateness it was given (net schedule unchanged or later).
TEST(OmcCatchUp, IsPacingOnlyAndNeverTakesBackMoreThanItWasGiven)
{
  static_assert(std::is_trivially_copyable_v<CatchUp>);
  static_assert(sizeof(CatchUp) <= 6 * sizeof(double));
  CatchUp c;
  double given = 0, taken = 0;
  const double lates[] = {0.5, 3, 18, 1, 40, 2.5, 120, 7};
  for (const double late : lates)
  {
    given += c.AfterRerun(late);
    for (int i = 0; i < 4; ++i)
      taken += c.Take();
  }
  while (const double t = c.Take())
    taken += t;
  EXPECT_LE(taken, given);
  EXPECT_NEAR(given - taken, c.DroppedMs(), 1e-9);
}

// More than a frame owed (deep re-runs at a high round trip): repaid faster, up to STEP_MAX_MS at
// two frames owed; at most a frame owed, as before.
TEST(OmcCatchUp, RepaysFasterWhenFramesBehind)
{
  EXPECT_DOUBLE_EQ(CatchUp::StepFor(0), CatchUp::STEP_MS);
  EXPECT_DOUBLE_EQ(CatchUp::StepFor(CatchUp::FRAME_MS), CatchUp::STEP_MS);
  EXPECT_DOUBLE_EQ(CatchUp::StepFor(2 * CatchUp::FRAME_MS), CatchUp::STEP_MAX_MS);
  EXPECT_DOUBLE_EQ(CatchUp::StepFor(90), CatchUp::STEP_MAX_MS);
  const double mid = CatchUp::StepFor(1.5 * CatchUp::FRAME_MS);
  EXPECT_GT(mid, CatchUp::STEP_MS);
  EXPECT_LT(mid, CatchUp::STEP_MAX_MS);

  CatchUp c;
  EXPECT_DOUBLE_EQ(c.AfterRerun(50), 50);
  EXPECT_DOUBLE_EQ(c.Take(), CatchUp::STEP_MAX_MS);  // 50 ms owed: the fast step
  double back = CatchUp::STEP_MAX_MS;
  int frames = 1;
  while (const double t = c.Take())
  {
    EXPECT_LE(t, CatchUp::STEP_MAX_MS);
    back += t;
    ++frames;
  }
  EXPECT_DOUBLE_EQ(back, 50);
  EXPECT_LT(frames, 25);  // the fixed 2 ms step took 25
}
