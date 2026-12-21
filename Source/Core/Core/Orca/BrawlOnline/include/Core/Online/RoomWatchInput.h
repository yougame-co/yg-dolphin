// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca's stand-in for the Brawl Online core's Core/Online/RoomWatchInput.h (ORCA_BRAWL_ONLINE
// builds only): no leave button is ever read as held.

#pragma once

namespace Online::RoomWatchInput
{
inline bool HostLeaveDown()
{
  return false;
}
}  // namespace Online::RoomWatchInput
