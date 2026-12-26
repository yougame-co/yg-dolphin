// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Time sync v2 for a live two-seat match (Live.cpp). Offered by default (OfferedFrom: ORCA_TIMESYNC_V2=0
// switches it off) and used only when both sides offer it (libomc's omc0_get_timesync2, HELLO field 10
// bit 2). Otherwise, with an older peer or either side's ORCA_TIMESYNC_V2=0, both sides run TimeTrim.h,
// CatchUp.h's repayment and libomc's whole-frame wait exactly as before.
//
// Why (timesync/DESIGN.md, the 12-18 tapes at 130 ms / delay 2): the side that rolls back at a frame
// boundary moves its schedule later by the whole re-run, 7 ms at depth 2 and 15 ms at depth 4, and paid it
// back at 2 to 4 ms a frame, so the other side ran ahead of it for many frames. TimeTrim then corrected
// toward an estimate 20 to 30 frames old, closing the whole gap in each window: wrong for 46% of its
// windows. At delay 2 a small phase only moves 3-deep rollbacks from one side to the other; a large one
// makes them 4 deep and more. So this controller leaves a small phase alone and ends a large one quickly.
//
// - Measure: libomc's lead over the other side's newest whole input, plus the input delay (GGPO's frame
//   advantage), a 32-frame mean on each side, theirs from SYNC. error = (ours - theirs) / 2 frames, + ahead.
// - Every WINDOW first runs, a gentle trim: nothing from BEHIND_DEAD_US behind to AHEAD_DEAD_US ahead;
//   beyond, in proportion to the error, at most FAST_MAX faster (reached FULL_FRAMES behind) or SLOW_MAX
//   slower (FULL_FRAMES ahead).
// - Behind by more than a frame and SKIP_EXTRA_US: up to MAX_SKIPS frames start without their wait, at
//   least SKIP_EVERY frames apart, never in the first NO_SKIP_BEFORE. One batch per lag episode: none again
//   until the error was back inside the dead band and REARM_FRAMES have passed since the last skip (a
//   batch shows in both means only about 46 frames later). A skip on a frame that is already late on its
//   own schedule is dropped (RingPort::SkipWait): a whole frame owed by a PC running flat out would only be
//   repaid later, in a burst. The trim (at most 1%) still applies there: a PC late now and then gains on
//   the peer ahead in the frames after.
// - The side ahead slows by SLOW_MAX at most, about 0.3 fps. A peer that can't keep full speed falls
//   further behind than that, so libomc keeps a backstop: the side more than BACKSTOP_FRAMES ahead (this
//   measure) still waits a whole frame, at most once per 30 (session.c, TS2_BACKSTOP), once that lead has
//   held BACKSTOP_PERSIST frames (v2.1: a one-off lead after the peer's own stall is for the peer's skips to
//   close). Normal play never gets there.
// - A re-run's lateness: CatchUp keeps up to KEEP_MS on its slow repayment; half the rest each frame.
// Pacing only: no game state changes, so the match stays deterministic.

#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <string_view>

namespace Omc
{
class TimeSync2
{
public:
  static constexpr int WINDOW = 30;
  static constexpr double BEHIND_DEAD_US = 250;
  static constexpr double AHEAD_DEAD_US = 8000;
  static constexpr double FULL_FRAMES = 3;
  static constexpr double FAST_MAX = 0.010;
  static constexpr double SLOW_MAX = 0.005;
  static constexpr double SKIP_EXTRA_US = 10000;
  static constexpr int MAX_SKIPS = 3;
  static constexpr int SKIP_EVERY = 5;
  static constexpr int NO_SKIP_BEFORE = 120;
  // One frame of re-run lateness stays on CatchUp's slow repayment (Rollback::CatchUp::SetKeep).
  static constexpr double KEEP_MS = 16.683;
  // No new batch of skips sooner than this after the last skip (two windows: a batch reaches this side's
  // 32-frame mean and their next SYNC's mean about 46 frames later).
  static constexpr int REARM_FRAMES = 2 * WINDOW;
  // libomc's backstop for a peer that can't keep full speed (session.c TS2_BACKSTOP, in thousandths), armed
  // once the lead has held BACKSTOP_PERSIST frames in a row (TS2_PERSIST, v2.1).
  static constexpr double BACKSTOP_FRAMES = 2.5;
  static constexpr int BACKSTOP_PERSIST = 60;
  // Offered unless ORCA_TIMESYNC_V2 is exactly "0" (unset or any other value: offered).
  static bool OfferedFrom(std::string_view env) { return env != "0"; }

  // For test runs only: ORCA_TIMESYNC_V2_AHEAD_MS moves the ahead edge of the dead band (milliseconds,
  // 0 to MAX_AHEAD_MS; anything else keeps AHEAD_DEAD_US). Live.cpp reads it only when v2 is offered.
  static constexpr double MAX_AHEAD_MS = 50;
  static double AheadDeadUsFrom(std::string_view ms)
  {
    // Whole milliseconds with up to three decimals ("8", "2.5", "4.125"). Integral std::from_chars only:
    // the floating-point overload is unavailable below macOS 26, and strtod follows the C locale.
    const std::string_view::size_type dot = ms.find('.');
    const std::string_view whole = ms.substr(0, dot);
    const std::string_view frac =
        dot == std::string_view::npos ? std::string_view{} : ms.substr(dot + 1);
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    if (whole.empty() || whole.size() > 3 || frac.size() > 3 || !digit(whole.front()) ||
        (dot != std::string_view::npos && (frac.empty() || !digit(frac.front()))))
    {
      return AHEAD_DEAD_US;
    }
    int whole_ms = 0;
    int frac_us = 0;
    const auto [wend, werr] = std::from_chars(whole.data(), whole.data() + whole.size(), whole_ms);
    if (werr != std::errc{} || wend != whole.data() + whole.size())
      return AHEAD_DEAD_US;
    if (!frac.empty())
    {
      const auto [fend, ferr] = std::from_chars(frac.data(), frac.data() + frac.size(), frac_us);
      if (ferr != std::errc{} || fend != frac.data() + frac.size())
        return AHEAD_DEAD_US;
      for (auto n = frac.size(); n < 3; ++n)
        frac_us *= 10;
    }
    const double v = whole_ms + frac_us / 1000.0;
    if (v < 0 || v > MAX_AHEAD_MS)
      return AHEAD_DEAD_US;
    return v * 1000;
  }

  // This side's lead in microseconds (+ ahead), from libomc's two means in frames.
  static double ErrorUs(double local_frames, double peer_frames, double frame_us)
  {
    return (local_frames - peer_frames) / 2 * frame_us;
  }

  // Microseconds to add to each frame of the next window: positive slows down, negative speeds up.
  static double PerFrameUs(double error_us, double frame_us, double ahead_dead_us = AHEAD_DEAD_US)
  {
    if (!std::isfinite(error_us) || frame_us <= 0)
      return 0;
    const double full = FULL_FRAMES * frame_us;
    if (error_us < -BEHIND_DEAD_US)
      return -std::min(-error_us / full, 1.0) * FAST_MAX * frame_us;
    if (error_us > ahead_dead_us)
      return std::min(error_us / full, 1.0) * SLOW_MAX * frame_us;
    return 0;
  }

  // Whole frames to start without their wait for this error: 0 unless behind by more than a frame and
  // SKIP_EXTRA_US, then one more for each further frame, at most MAX_SKIPS.
  static int SkipsFor(double error_us, double frame_us)
  {
    if (!std::isfinite(error_us) || frame_us <= 0 || error_us >= -(frame_us + SKIP_EXTRA_US))
      return 0;
    const double frames = (-error_us - SKIP_EXTRA_US) / frame_us;
    return static_cast<int>(std::min(std::floor(frames) + 1, static_cast<double>(MAX_SKIPS)));
  }

  // What a first run does: add trim_us to its length (positive slows down), and when `skip`, start
  // without its wait (RingPort::SkipWait), a whole frame earlier.
  struct Step
  {
    double trim_us = 0;
    bool skip = false;
    double Us(double frame_us) const { return trim_us - (skip ? frame_us : 0); }
  };

  // At each first run (a frame's forward run), before it starts. `measured`: libomc has both means.
  Step OnFirstRun(bool measured, double error_us, double frame_us)
  {
    ++m_first_runs;
    ++m_since_skip;
    if (m_first_runs % WINDOW == 0)
    {
      ++m_windows;
      m_trim_us = measured ? PerFrameUs(error_us, frame_us, m_ahead_dead_us) : 0;
      m_last_error_us = measured ? error_us : 0;
      // Back inside the dead band: the lag episode is over, a new one may have its batch.
      if (measured && error_us >= -BEHIND_DEAD_US && error_us <= m_ahead_dead_us)
        m_episode = false;
      if (measured && !m_episode && m_skips_left == 0 && m_since_skip >= REARM_FRAMES &&
          m_first_runs > NO_SKIP_BEFORE)
      {
        m_skips_left = SkipsFor(error_us, frame_us);
        if (m_skips_left > 0)
          m_episode = true, ++m_batches;
      }
      // Until a batch shows in both means, the error still has the frames it made up in it: no speeding
      // up on top of the batch (slowing down, when it overshot, stays).
      if ((m_skips_left > 0 || m_since_skip < REARM_FRAMES) && m_trim_us < 0)
        m_trim_us = 0;
    }
    Step step{m_trim_us, false};
    if (m_skips_left > 0 && m_since_skip >= SKIP_EVERY && m_first_runs > NO_SKIP_BEFORE)
    {
      --m_skips_left;
      m_since_skip = 0;
      ++m_skips;
      step.skip = true;
    }
    return step;
  }

  // The ahead edge of the dead band for this controller (AheadDeadUsFrom); AHEAD_DEAD_US by default.
  void SetAheadDeadUs(double us) { m_ahead_dead_us = std::isfinite(us) && us >= 0 ? us : AHEAD_DEAD_US; }
  double AheadDeadUs() const { return m_ahead_dead_us; }
  int FirstRuns() const { return m_first_runs; }
  int Windows() const { return m_windows; }
  int Skips() const { return m_skips; }
  int SkipsLeft() const { return m_skips_left; }
  int Batches() const { return m_batches; }
  bool InEpisode() const { return m_episode; }
  double TrimUs() const { return m_trim_us; }
  double LastErrorUs() const { return m_last_error_us; }

private:
  int m_first_runs = 0;
  int m_windows = 0;
  int m_since_skip = REARM_FRAMES;
  int m_skips_left = 0;
  int m_skips = 0;
  int m_batches = 0;
  bool m_episode = false;
  double m_trim_us = 0;
  double m_last_error_us = 0;
  double m_ahead_dead_us = AHEAD_DEAD_US;
};
}  // namespace Omc
