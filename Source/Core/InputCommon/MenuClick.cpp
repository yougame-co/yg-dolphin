// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "InputCommon/MenuClick.h"

namespace InputCommon::MenuClick
{
namespace
{
std::atomic<bool> s_open{false};
}  // namespace

std::optional<bool> ParseWord(std::string_view rest)
{
  const auto trim = [](std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r");
    if (first == std::string_view::npos)
      return std::string_view{};
    return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
  };
  const std::string_view word = trim(rest);
  if (word == "on")
    return true;
  if (word == "off")
    return false;
  return std::nullopt;
}

bool IsOpen()
{
  return s_open.load(std::memory_order_relaxed);
}

void SetOpen(bool open)
{
  s_open.store(open, std::memory_order_relaxed);
}

bool Latch::Pass(std::size_t button, bool down)
{
  return Pass(button, down, IsOpen());
}

bool Latch::Pass(std::size_t button, bool down, bool menu_open)
{
  if (button >= BUTTONS)
    return Decide(menu_open, false, down).pass;
  std::atomic<bool>& held_back = m_held_back[button];
  const Read read = Decide(menu_open, held_back.load(std::memory_order_relaxed), down);
  held_back.store(read.held_back, std::memory_order_relaxed);
  return read.pass;
}

Latch& Devices()
{
  static Latch latch;
  return latch;
}
}  // namespace InputCommon::MenuClick
