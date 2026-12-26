// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string_view>

#include "Core/Rollback/RegionRing.h"

namespace Orca::BoMode
{
// The BO session resolves stock gp-v29 before calling BeginRegionMode. Match Orca's
// Project+ variant here, before the ring applies the session's exclusions.
inline Rollback::RegionRing::Ranges GameplayRegions(Rollback::RegionRing::Ranges ranges,
                                                    std::string_view build_key)
{
  // gfTask::updateId increments this .sdata word at 0x8002DB2C. Leaving it live
  // assigns different task IDs when Project+ replays a frame.
  if (build_key.starts_with("Project+:"))
    ranges.emplace_back(0x8059C66C, 4);
  return ranges;
}
}  // namespace Orca::BoMode
