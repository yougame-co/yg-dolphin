// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <string_view>

#include "Core/Omc/RoomCodes.h"

namespace Omc::JoinPanel
{
// Kept on the host, including when a failed join returns to the field.
struct CodeMenu
{
  static constexpr std::string_view KEYS = "BCDFGHJKLMNPQRSTVWXZY";
  static constexpr int COLUMNS = 7;
  std::string text;
  int cursor = 0;

  bool Append(char32_t point)
  {
    if (point >= 'a' && point <= 'z')
      point -= 'a' - 'A';
    if (point > 127 || text.size() >= 4 || (point == 'Y' && !text.empty()) ||
        KEYS.find(static_cast<char>(point)) == KEYS.npos)
      return false;
    text.push_back(static_cast<char>(point));
    return true;
  }
  std::string Complete() const { return RoomCodes::RoomCode(text); }
  void Erase()
  {
    if (!text.empty())
      text.pop_back();
  }

  static constexpr int ERASE = static_cast<int>(KEYS.size());
  static constexpr int OK = ERASE + 1;
  void Move(int dx, int dy)
  {
    if (dx)
      cursor = (cursor + dx + OK + 1) % (OK + 1);
    else if (cursor >= ERASE)
      cursor = (dy > 0 ? 0 : ERASE - COLUMNS) + (cursor == OK ? COLUMNS - 1 : 0);
    else if (cursor + dy * COLUMNS < 0 || cursor + dy * COLUMNS >= ERASE)
      cursor = cursor % COLUMNS < COLUMNS / 2 ? ERASE : OK;
    else
      cursor += dy * COLUMNS;
  }
};
}  // namespace Omc::JoinPanel
