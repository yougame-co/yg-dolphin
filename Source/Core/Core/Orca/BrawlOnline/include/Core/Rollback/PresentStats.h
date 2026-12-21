// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca's stand-in for the Brawl Online core's Core/Rollback/PresentStats.h (ORCA_BRAWL_ONLINE
// builds only): Orca keeps no present cadence statistics, so every report is empty. The displayed
// frame's tag is kept, as the core's callers read it back.

#pragma once

#include "Common/CommonTypes.h"

namespace Rollback::PresentStats
{
struct Cadence
{
  u64 presents = 0;
  double hitches = 0;
  double interval_ms_max = 0;
  double interval_ms_sum = 0, interval_ms_sq = 0;
  u64 holds = 0;
  double hold_ms_sum = 0, hold_ms_max = 0;
};
inline Cadence TakeCadence()
{
  return {};
}
inline void OnDisplayedFrameStart(bool)
{
}
struct DisplayedTag
{
  s64 pass_frame = -1, picture_frame = -1, picture_confirmed = -1;
  bool after_resim = false;
};
inline DisplayedTag g_displayed_tag;
inline void TagDisplayedFrame(s64 pass_frame, s64 picture_frame, s64 picture_confirmed,
                              bool after_resimulation)
{
  g_displayed_tag = {pass_frame, picture_frame, picture_confirmed, after_resimulation};
}
}  // namespace Rollback::PresentStats
