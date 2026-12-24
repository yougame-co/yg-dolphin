// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca's stand-in for the Brawl Online core's Core/Rollback/MachineSession.h (ORCA_BRAWL_ONLINE
// builds only): Other Games' whole-machine sessions are not part of Orca, so none is ever armed.
// The delay constants and their mapping from the setting are the core's own.

#pragma once

namespace Machine
{
constexpr int MAX_PLAYERS = 4;
constexpr int AUTO_DELAY = -1;
constexpr int AUTO_DELAY_AGGRESSIVE = -2;
constexpr int AUTO_DELAY_SMOOTH = -3;
constexpr int AutoDelayLevel(int delay)
{
  return delay == AUTO_DELAY_AGGRESSIVE ? -1 : delay == AUTO_DELAY_SMOOTH ? 1 : 0;
}
constexpr int DelayFromSetting(int setting)
{
  return setting > 0   ? setting :
         setting == -3 ? 0 :
         setting == -1 ? AUTO_DELAY_AGGRESSIVE :
         setting == -2 ? AUTO_DELAY_SMOOTH :
                         AUTO_DELAY;
}

inline bool IsArmed()
{
  return false;
}
inline bool KeepsSessionClock()
{
  return false;
}
inline void SetInputDelay(int)
{
}
inline int CurrentInputDelay()
{
  return AUTO_DELAY;
}
}  // namespace Machine
