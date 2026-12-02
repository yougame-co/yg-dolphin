// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Netplay.h"

#include "Core/Orca/Profile.h"

namespace Orca::Netplay
{
bool Active()
{
  static const bool active = GetEnv("ORCA_NETPLAY") == "1" && !SessionActive();
  return active;
}
}  // namespace Orca::Netplay
