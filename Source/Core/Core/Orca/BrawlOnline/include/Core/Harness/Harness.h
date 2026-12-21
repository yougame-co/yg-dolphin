// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca's stand-in for the Brawl Online core's Core/Harness/Harness.h (ORCA_BRAWL_ONLINE builds
// only): Orca has no such harness, so it is never active and overrides no pad.

#pragma once

#include <optional>

#include "Common/CommonTypes.h"
#include "InputCommon/GCPadStatus.h"

namespace Harness
{
inline bool IsActive()
{
  return false;
}
inline void ApplyPadOverride(int, GCPadStatus*)
{
}
inline std::optional<GCPadStatus> PadOverrideAt(int, Clock::time_point)
{
  return std::nullopt;
}
inline bool IsPadOverridden(int)
{
  return false;
}
}  // namespace Harness
