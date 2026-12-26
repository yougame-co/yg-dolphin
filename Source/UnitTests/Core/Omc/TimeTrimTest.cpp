// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <limits>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>

#include "Core/Omc/TimeTrim.h"
#include "Core/Rollback/CatchUp.h"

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
// in step (the project [reference]).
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

namespace
{
// A model of two sides at a high round trip (r120: 120 ms, so the other side's phase is seen ~6
// frames late). Each frame each side rolls back with probability 0.15, and the re-run leaves it
// late by an exponential 4 ms on average; the catch-up repays that on later frames. Phase = side
// 0's lead in frames. Measured as libomc does: a 1/30 moving average of the delayed phase. Time
// sync runs every WINDOW frames, as Live does. `fixed`: the 12-16 .37t behaviour (catch-up a fixed
// 2 ms a frame); otherwise CatchUp::StepFor. Deterministic: its own generator.
struct Swing
{
  double sd = 0, share_over_2 = 0, mean_trim_us = 0;
};

Swing Model(unsigned seed, bool fixed)
{
  constexpr int FRAMES = 8200, DELAY = 6;
  unsigned long long x = seed * 2654435761ULL + 1;
  const auto uniform = [&x] {
    x = x * 6364136223846793005ULL + 1442695040888963407ULL;
    return static_cast<double>(x >> 11) * (1.0 / 9007199254740992.0);
  };
  double late[2] = {}, stretched[2] = {}, seen_avg[2] = {}, trim[2] = {};
  int left[2] = {};
  std::vector<double> phase;
  phase.reserve(FRAMES);
  double s1 = 0, s2 = 0, trim_sum = 0;
  int trims = 0;
  for (int f = 0; f < FRAMES; ++f)
  {
    for (int s = 0; s < 2; ++s)
    {
      if (uniform() < 0.15)
        late[s] = std::min(100000.0, late[s] - std::log(1.0 - uniform()) * 4000.0);
      else if (late[s] > 0)
        late[s] = std::max(0.0, late[s] - (fixed ? Rollback::CatchUp::STEP_MS :
                                                   Rollback::CatchUp::StepFor(late[s] / 1000)) *
                                              1000);
      if (left[s] > 0)
      {
        if (trim[s] >= 0 || late[s] <= 4000)  // shortening only while on schedule, as RingPort
          stretched[s] += trim[s];
        --left[s];
      }
    }
    const double p = ((late[1] + stretched[1]) - (late[0] + stretched[0])) / FRAME;
    phase.push_back(p);
    s1 += p;
    s2 += p * p;
    for (int s = 0; s < 2; ++s)
    {
      const double seen = phase.size() > DELAY ? phase[phase.size() - 1 - DELAY] : 0.0;
      seen_avg[s] += ((s == 0 ? seen : -seen) - seen_avg[s]) / 30;
    }
    if (f % TimeTrim::WINDOW == TimeTrim::WINDOW - 1)
    {
      for (int s = 0; s < 2; ++s)
      {
        trim[s] = TimeTrim::PerFrameUs(seen_avg[s], FRAME);
        left[s] = TimeTrim::WINDOW;
        trim_sum += trim[s];
        ++trims;
      }
    }
  }
  const double mean = s1 / FRAMES;
  Swing out;
  out.sd = std::sqrt(std::max(0.0, s2 / FRAMES - mean * mean));
  int over = 0;
  for (const double p : phase)
    over += std::abs(p - mean) > 2.0;
  out.share_over_2 = static_cast<double>(over) / FRAMES;
  out.mean_trim_us = trims ? trim_sum / trims : 0;
  return out;
}
}  // namespace

// The model reproduces what was measured at r120 (phase sd ~0.5-0.7, a few frames' swing). Repaying
// owed lateness faster when frames behind makes the swing smaller and keeps the phase more than two
// frames off (5-6 deep rollbacks) for far less of the match. And the trim stays centred: both sides
// slowing down together is wasted speed (a037a3f235 added owed lateness to the lead and ran ~0.4%
// slow on a test system, mean +61 us a frame), so the mean trim over a symmetric match is about zero.
TEST(OmcTimeTrim, HighRoundTripSwingIsSmaller)
{
  double old_sd = 0, new_sd = 0, old_over = 0, new_over = 0;
  for (unsigned seed = 1; seed <= 10; ++seed)
  {
    const Swing a = Model(seed, true), b = Model(seed, false);
    EXPECT_LT(b.sd, a.sd) << "seed " << seed;
    // Game speed within 0.1% of 60 fps over the match: neither side biased slow.
    EXPECT_LE(std::abs(b.mean_trim_us), 0.001 * FRAME) << "seed " << seed;
    old_sd += a.sd, new_sd += b.sd, old_over += a.share_over_2, new_over += b.share_over_2;
  }
  EXPECT_GT(old_sd / 10, 0.4);  // the model swings the way r120 did
  EXPECT_LE(new_sd, 0.9 * old_sd);
  EXPECT_LE(new_over, 0.6 * old_over);
}
