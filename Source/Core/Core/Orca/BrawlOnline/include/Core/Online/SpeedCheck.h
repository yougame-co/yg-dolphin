// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca's stand-in for the Brawl Online core's Core/Online/SpeedCheck.h (ORCA_BRAWL_ONLINE builds
// only): no speed report is ever made, so there is nothing to send.

#pragma once

#include <string>
#include <vector>

namespace Online::SpeedCheck
{
inline std::vector<std::string> TakeOutbox()
{
  return {};
}
}  // namespace Online::SpeedCheck
