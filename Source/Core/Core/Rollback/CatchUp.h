// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Spreads the time a rollback's re-run took over the frames after it (RingPort, SessionPort.cpp).
//
// A rollback that runs at the frame boundary (its input came in too late to run it in the frame's
// spare time, RollBackEarly) leaves the next frame late on the schedule from before the load. Put
// back at once, as before, that schedule ran the frames after it as fast as the machine could until
// it was caught up: one long frame, then a burst of short ones, both visible. Brawl Online wakes
// early by the expected burst and never makes a burst. Here a small lateness is still made up at
// once; a bigger one moves the schedule to now and takes the time back a little at a time, at most
// STEP_MS from each of the next frames' starts (a few frames about 12% faster), never more than
// MAX_DEBT_MS in all (more is dropped; continuous time sync, TimeTrim.h, handles what is left).
// Pacing only: no game state changes, so the match stays deterministic and the other side needs
// nothing.

#pragma once

#include <algorithm>
#include <cmath>

namespace Rollback
{
class CatchUp
{
public:
  // Late by this much or less after a re-run: made up at once, as before (a frame's own jitter).
  static constexpr double FREE_MS = 2.0;
  // Taken back from each next frame's start at most: about 12% faster for a few frames.
  static constexpr double STEP_MS = 2.0;
  // Owed at most; more than this is dropped rather than repaid.
  static constexpr double MAX_DEBT_MS = 100.0;

  // At the end of a re-run: how late (ms) the next frame is on the schedule from before the load.
  // Returns how far (ms) to move the schedule later now; 0 to keep it (made up at once).
  double AfterRerun(double late_ms)
  {
    if (!std::isfinite(late_ms) || late_ms <= FREE_MS)
      return 0;
    ++m_bursts;
    m_max_late = std::max(m_max_late, late_ms);
    const double owed = std::min(m_debt + late_ms, MAX_DEBT_MS);
    m_dropped += m_debt + late_ms - owed;
    m_debt = owed;
    return late_ms;
  }

  // At a frame's first run that is on schedule: how much (ms) to start it earlier.
  double Take()
  {
    if (m_debt <= 0)
      return 0;
    const double take = std::min(m_debt, STEP_MS);
    m_debt -= take;
    ++m_frames;
    m_sum += take;
    return take;
  }

  // A stall or a wait gave the time back: nothing is owed any more.
  void Clear() { m_debt = 0; }

  double Owed() const { return m_debt; }
  int Bursts() const { return m_bursts; }
  int Frames() const { return m_frames; }
  double MeanMs() const { return m_frames ? m_sum / m_frames : 0; }
  double MaxLateMs() const { return m_max_late; }
  double DroppedMs() const { return m_dropped; }

private:
  double m_debt = 0;
  int m_bursts = 0;
  int m_frames = 0;
  double m_sum = 0;
  double m_max_late = 0;
  double m_dropped = 0;
};
}  // namespace Rollback
