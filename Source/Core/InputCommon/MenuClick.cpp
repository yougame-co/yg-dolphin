// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "InputCommon/MenuClick.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

namespace InputCommon::MenuClick
{
namespace
{
std::atomic<bool> s_open{false};

// Every live Latch. Never freed, so a Latch that outlives static destruction still finds it.
struct Registry
{
  std::mutex lock;
  std::vector<Latch*> latches;
};
Registry& Latches()
{
  static Registry* const registry = new Registry;
  return *registry;
}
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
  Registry& registry = Latches();
  std::lock_guard lock(registry.lock);
  // Opening: whatever is down now, or goes down before a read sees it up, is the menu's.
  if (open && !s_open.load(std::memory_order_relaxed))
  {
    for (Latch* latch : registry.latches)
      latch->HoldAll();
  }
  s_open.store(open, std::memory_order_relaxed);
}

Latch::Latch()
{
  Registry& registry = Latches();
  std::lock_guard lock(registry.lock);
  registry.latches.push_back(this);
}

Latch::~Latch()
{
  Registry& registry = Latches();
  std::lock_guard lock(registry.lock);
  std::erase(registry.latches, this);
}

void Latch::HoldAll()
{
  for (std::atomic<bool>& held_back : m_held_back)
    held_back.store(true, std::memory_order_relaxed);
}

bool Latch::Pass(std::size_t button, bool down)
{
  return Pass(button, down, IsOpen());
}

bool Latch::Pass(std::size_t button, bool down, bool menu_open)
{
  if (button >= BUTTONS)
    return Decide(menu_open, false, down).pass;
  // A HoldAll between the load and the store is decided again, never overwritten.
  std::atomic<bool>& held_back = m_held_back[button];
  bool held = held_back.load(std::memory_order_relaxed);
  Read read = Decide(menu_open, held, down);
  while (!held_back.compare_exchange_weak(held, read.held_back, std::memory_order_relaxed))
    read = Decide(menu_open, held, down);
  return read.pass;
}

Latch& Devices()
{
  static Latch latch;
  return latch;
}

namespace
{
// "0", "1", "0.25", "1.0": a fraction 0..1 with at most six decimals, in millionths. No sign,
// exponent or bare dot; integral parsing only (floating-point std::from_chars is unavailable below
// macOS 26, and strtod follows the C locale).
std::optional<int> ParseFraction(std::string_view word)
{
  const std::string_view::size_type dot = word.find('.');
  const std::string_view whole = word.substr(0, dot);
  const std::string_view decimals =
      dot == std::string_view::npos ? std::string_view{} : word.substr(dot + 1);
  if ((whole != "0" && whole != "1") || decimals.size() > 6 ||
      (dot != std::string_view::npos && decimals.empty()))
  {
    return std::nullopt;
  }
  int millionths = 0;
  for (std::size_t i = 0; i < 6; ++i)
  {
    const char c = i < decimals.size() ? decimals[i] : '0';
    if (c < '0' || c > '9')
      return std::nullopt;
    millionths = millionths * 10 + (c - '0');
  }
  const int value = (whole == "1" ? 1'000'000 : 0) + millionths;
  if (value > 1'000'000)
    return std::nullopt;
  return value;
}
}  // namespace

std::optional<TestClick> ParseTestClick(std::string_view rest)
{
  std::vector<std::string_view> words;
  constexpr std::string_view space = " \t\r";
  for (std::size_t at = rest.find_first_not_of(space); at != std::string_view::npos;)
  {
    const std::size_t end = rest.find_first_of(space, at);
    words.push_back(rest.substr(at, end == std::string_view::npos ? end : end - at));
    at = end == std::string_view::npos ? end : rest.find_first_not_of(space, end);
  }
  if (words.size() < 2 || words.size() > 3)
    return std::nullopt;
  const std::optional<int> x = ParseFraction(words[0]);
  const std::optional<int> y = ParseFraction(words[1]);
  if (!x || !y)
    return std::nullopt;
  TestClick click{*x / 1e6, *y / 1e6, Button::Left};
  if (words.size() == 3)
  {
    if (words[2] == "right")
      click.button = Button::Right;
    else if (words[2] != "left")
      return std::nullopt;
  }
  return click;
}

Pixel TestClickPixel(const TestClick& click, int width, int height)
{
  const auto place = [](double fraction, int size) {
    if (size <= 1)
      return 0;
    return std::clamp(static_cast<int>(fraction * size), 0, size - 1);
  };
  return {place(click.x, width), place(click.y, height)};
}
}  // namespace InputCommon::MenuClick
