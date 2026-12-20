// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "InputCommon/MenuClick.h"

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
}  // namespace InputCommon::MenuClick
