// Only RoomTeamsMask from the emulator's OnlineRules is needed in this fixture.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <bit>
#include <map>
namespace Orca::UX::Rules
{
inline u8 RoomTeamsMask(bool doubles, const std::map<int, int>& teams)
{
  if (!doubles || teams.size() != 4)
    return 0;
  u8 mask = 0;
  for (int i = 0; i < 4; ++i)
  {
    const auto it = teams.find(i);
    if (it == teams.end() || (it->second != 0 && it->second != 1))
      return 0;
    mask |= it->second << i;
  }
  return std::popcount(mask) == 2 ? mask : 0;
}
}
