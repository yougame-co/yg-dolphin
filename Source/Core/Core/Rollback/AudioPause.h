// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>

#include "Common/CommonTypes.h"

namespace Rollback
{
// CPU thread, outside snapshots. Bill elapsed guest time as each DMA comes due. This keeps
// short passes, long passes and load waits exact without forecasting a field length.
struct AudioPause
{
  std::optional<s64> start;
  s64 rerun = 0;
  s64 paused = 0;
  s64 period = 0;

  void SetRerun(bool active, s64 now)
  {
    if (active == start.has_value())
      return;
    if (active)
      start = now;
    else
    {
      rerun += now - *start;
      start.reset();
    }
  }

  bool Hold(s64 now, s64 ticks)
  {
    period = ticks;
    // A partial period can be overpaid. Carry that credit into the next burst.
    if (paused >= rerun + (start ? now - *start : 0))
      return false;
    paused += ticks;
    return true;
  }
};
}  // namespace Rollback
