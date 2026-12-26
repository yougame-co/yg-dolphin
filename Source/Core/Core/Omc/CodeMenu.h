// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <string>
#include <string_view>

#include "Core/Omc/RoomCodes.h"

namespace Omc::JoinPanel
{
// Kept on the host, including when a failed join returns to the field.
struct CodeMenu
{
  static constexpr std::string_view ROOMS = "BCDFGHJKLMNPQRSTVWXZY";
  static constexpr std::string_view NAMES = "ABCDEFGHIJKLMNOPQRSTUVWXYZ#";
  static constexpr std::string_view NUMBERS = "1234567890";
  static constexpr int COLUMNS = 7;
  std::string text;
  int cursor = 0;  // -1 is Back, above the first row.
  bool direct = false;
  bool cup = false;

  std::string_view Keys() const
  {
    if (cup)
      return RoomCodes::CUP_LETTERS;
    if (!direct)
      return ROOMS;
    return text.find('#') == text.npos ? NAMES : NUMBERS;
  }
  int EraseKey() const { return static_cast<int>(Keys().size()); }
  int OkKey() const { return EraseKey() + 1; }

  bool Append(char32_t point)
  {
    if (point >= 'a' && point <= 'z')
      point -= 'a' - 'A';
    if (point > 127 || Keys().find(static_cast<char>(point)) == text.npos)
      return false;
    if (direct)
    {
      const auto split = text.find('#');
      if (split == text.npos)
      {
        if ((point == '#' && text.empty()) || (point != '#' && text.size() == 4))
          return false;
        if (point == '#')
          cursor = 0;
        else if (text.size() == 3)
          cursor = static_cast<int>(NAMES.size()) - 1;
      }
      else if (text.size() - split > 4 || (text.back() == '#' && point == '0'))
        return false;
    }
    else if (cup ? text.size() >= RoomCodes::CUP_MAX : text.size() >= 4 || (point == 'Y' && !text.empty()))
      return false;
    text.push_back(static_cast<char>(point));
    cursor = std::max(cursor, 0);  // Typing leaves Back, so Enter sends the code again.
    return true;
  }
  std::string Complete() const
  {
    if (cup)
      return RoomCodes::CupCode(text);
    return direct ? RoomCodes::FriendCode(text) : RoomCodes::RoomCode(text);
  }
  // KFQ-BTX, KFQB-TXWZ, and groups of four for any other length.
  std::string Shown() const
  {
    std::string shown = text;
    if (cup)
    {
      if (shown.size() < RoomCodes::CUP_MIN)
        shown.resize(RoomCodes::CUP_MIN, '_');
      const size_t group = shown.size() == 6 ? 3 : 4;
      for (size_t at = group; at < shown.size(); at += group + 1)
        shown.insert(at, 1, '-');
    }
    else if (!direct)
      shown.resize(4, '_');
    else if (shown.empty())
      shown = "NAME#123";
    return shown;
  }
  void Erase()
  {
    if (!text.empty())
    {
      const bool split = text.back() == '#';
      text.pop_back();
      cursor = std::max(cursor, 0);
      if (split)
        cursor = static_cast<int>(NAMES.size()) - 1;
    }
  }

  void Move(int dx, int dy)
  {
    const int count = EraseKey();
    if (cursor < 0)
      cursor = dx > 0 || dy > 0 ? 0 : OkKey();
    else if (dy < 0 && cursor < COLUMNS)
      cursor = -1;
    else if (dx)
      cursor = (cursor + dx + count + 2) % (count + 2);
    else if (cursor >= count)
      cursor = std::min(count - 1, (dy > 0 ? 0 : (count - 1) / COLUMNS * COLUMNS) +
                                      (cursor == OkKey() ? COLUMNS - 1 : 0));
    else if (cursor + dy * COLUMNS >= count)
      cursor = cursor % COLUMNS < COLUMNS / 2 ? count : OkKey();
    else
      cursor += dy * COLUMNS;
  }
};
}  // namespace Omc::JoinPanel
