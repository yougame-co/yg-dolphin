// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>

namespace Rollback
{
inline constexpr double EARLY_FRAME_MS = 4.5;

enum class EarlyAdmission
{
  Wait,
  Full,
  Split,
};

// Depth zero means no wrong input was considered before the deadline.
struct EarlyDecision
{
  EarlyAdmission admission = EarlyAdmission::Wait;
  int depth = 0;
};

// A caller that can read the pad during a correction needs room for an initial hidden
// pass. Keep at least the cold estimate including its load, plus 1 ms of headroom.
// The full-burst average amortizes the load and can be low after several deep rollbacks.
// At depth two the first pass is still hidden. The drawn pass can span the pad deadline.
inline EarlyAdmission FitsBefore(double left_ms, int depth, double frame_ms, bool can_split,
                                 bool split2 = false)
{
  if (depth <= 0)
    return EarlyAdmission::Wait;
  if (left_ms + 1 >= frame_ms * depth)
    return EarlyAdmission::Full;
  if (can_split && depth >= (split2 ? 2 : 3) && left_ms >= std::max(EARLY_FRAME_MS, frame_ms) + 1)
    return EarlyAdmission::Split;
  return EarlyAdmission::Wait;
}
}  // namespace Rollback
