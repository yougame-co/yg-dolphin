// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Continuous time sync for a live match (Live.cpp). libomc estimates how far this side runs ahead
// of the other (omc_stats.frames_ahead, the lead the other side sees with the sign turned). Both
// sides run this, so each corrects half of it. Every WINDOW frames it turns that into a small
// change of the frame length for the next WINDOW frames, through RingPort::StretchPacing: a little
// slower when ahead, a little faster when behind, nothing inside a small dead band. libomc's
// whole-frame wait stays only as a last resort for a gap over two frames (session.c).
//
// Why: a side that samples a few milliseconds ahead of the other stays that far ahead for the whole
// match with whole-frame waits only, and it rolls back far more than the other side (Orca .37s at
// 60 ms: 967 rollbacks on one seat, 197 on the other, 12-16). Brawl Online trims the rate
// continuously and never drops a frame for sync. Pacing only: no game state changes, so the match
// stays deterministic.
//
// High round trips (12-16, r120 on Brawl Online's netsim): the phase then swings about +-3 frames
// (sd 0.65-0.7) and rollbacks go 5-6 deep. The controller isn't what swings: with re-runs that
// deep, each side is often late on its own schedule by what a re-run cost, and that lateness is the
// swing. CatchUp.h repays it faster when more than a frame is owed; this controller doesn't look at
// what is owed. (Adding this side's owed lateness to its lead looked right but biased both sides
// slow: when both are late the measured lead already cancels the shared part, so both slowed down,
// ~0.4% on a test system, a037a3f235. Model and numbers: TimeTrimTest.cpp, HighRoundTripSwingIsSmaller.)

#pragma once

#include <algorithm>
#include <cmath>

namespace Omc
{
struct TimeTrim
{
  static constexpr int WINDOW = 30;
  // A phase within half a millisecond either way is left alone.
  static constexpr double DEAD_US = 500;
  // At most 0.5% slower when ahead, 1% faster when behind (the side behind catches up rather than
  // the side ahead only waiting).
  static constexpr double SLOW_MAX = 0.005;
  static constexpr double FAST_MAX = 0.010;

  // `ahead_frames`: this side's lead (omc_stats.frames_ahead; negative when behind). `frame_us`:
  // one frame. Returns microseconds to add to each of the next WINDOW frames: positive slows down,
  // negative speeds up, 0 in the dead band. This side takes half of the gap beyond the dead band
  // (the other side takes the other half) within one window, capped by the limits above.
  static double PerFrameUs(double ahead_frames, double frame_us)
  {
    if (!std::isfinite(ahead_frames) || frame_us <= 0)
      return 0;
    const double ahead_us = ahead_frames * frame_us;
    if (std::abs(ahead_us) <= DEAD_US)
      return 0;
    const double want = (ahead_us - std::copysign(DEAD_US, ahead_us)) / 2 / WINDOW;
    return std::clamp(want, -FAST_MAX * frame_us, SLOW_MAX * frame_us);
  }
};

// What the match's time sync did, for its end-of-match log line.
struct TimeTrimLog
{
  int windows = 0, slower = 0, faster = 0;
  double sum_us = 0;
  double min_ahead = 0, max_ahead = 0;
  // The phase between the two sides (this side's lead), sampled each window: its mean, its spread
  // (standard deviation) and the last one, for the match-end line.
  double sum_ahead = 0, sum_ahead2 = 0, last_ahead = 0;

  void Add(double ahead_frames, double per_frame_us)
  {
    if (windows == 0)
      min_ahead = max_ahead = ahead_frames;
    min_ahead = std::min(min_ahead, ahead_frames);
    max_ahead = std::max(max_ahead, ahead_frames);
    ++windows;
    sum_ahead += ahead_frames;
    sum_ahead2 += ahead_frames * ahead_frames;
    last_ahead = ahead_frames;
    slower += per_frame_us > 0;
    faster += per_frame_us < 0;
    sum_us += per_frame_us;
  }
  double MeanUs() const { return windows ? sum_us / windows : 0; }
  double MeanAhead() const { return windows ? sum_ahead / windows : 0; }
  double SpreadAhead() const
  {
    if (windows < 2)
      return 0;
    const double mean = MeanAhead();
    return std::sqrt(std::max(0.0, sum_ahead2 / windows - mean * mean));
  }
};
}  // namespace Omc
