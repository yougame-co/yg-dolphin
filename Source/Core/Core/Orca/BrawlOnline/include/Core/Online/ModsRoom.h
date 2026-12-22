// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca's stand-in for the Brawl Online core's Core/Online/ModsRoom.h (ORCA_BRAWL_ONLINE builds
// only): Other Games' rooms are not part of Orca, so no server message is theirs and they never
// have anything to send.

#pragma once

#include <string>
#include <vector>

#include "Common/CommonTypes.h"

namespace Online::ModsRoom
{
inline void OnSignedInElsewhere()
{
}
inline bool OnServerMessage(const std::string&)
{
  return false;
}
inline std::vector<std::string> TakeOutbox(u64)
{
  return {};
}
inline void Files(const std::string&)
{
}
}  // namespace Online::ModsRoom
