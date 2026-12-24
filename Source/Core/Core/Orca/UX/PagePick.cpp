// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/PagePick.h"

#include <atomic>
#include <mutex>
#include <utility>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Core/Omc/Hooks.h"
#include "Core/Omc/YouGameMatch.h"

namespace Orca::UX::PagePick
{
namespace
{
std::mutex s_mutex;
// Orca said "ready" (under s_mutex).
bool s_ready = false;
// The page's pick, not started yet (under s_mutex).
std::optional<OnlinePick> s_pending;

std::mutex s_test_mutex;
std::optional<Queues> s_test_queues;  // under s_test_mutex
std::atomic<void (*)(OnlinePick)> s_test_start{nullptr};

// ROLLBACK: on in every embedded run (MainNoGUI), unlike CORE, so the game's log shows each pick.
void Log(OnlinePick pick, Outcome outcome)
{
  NOTICE_LOG_FMT(ROLLBACK, "Orca: {}", Describe(pick, outcome));
}
}  // namespace

std::optional<OnlinePick> ParseWord(std::string_view word)
{
  if (word == "casual")
    return OnlinePick::Casual;
  if (word == "ranked")
    return OnlinePick::Ranked;
  return std::nullopt;
}

std::string_view Word(OnlinePick pick)
{
  return pick == OnlinePick::Ranked ? "ranked" : "casual";
}

std::string_view CapWord(OnlinePick pick)
{
  return pick == OnlinePick::Ranked ? "pick-ranked" : "pick-casual";
}

bool Queues::Has(OnlinePick pick) const
{
  switch (pick)
  {
  case OnlinePick::Casual:
    return casual;
  case OnlinePick::Ranked:
    return ranked;
  case OnlinePick::Friends:
  case OnlinePick::BrawlOnline:
    break;
  }
  return false;
}

Queues Available()
{
  {
    std::lock_guard lock(s_test_mutex);
    if (s_test_queues)
      return *s_test_queues;
  }
  // Orca's own Online -> Casual searches only in a hosted pool whose match has Orca's online menu:
  // there it is that menu's Find a match (MenuEvents.cpp AnnounceOnlinePick, Omc::Hooks::
  // FindFromMenu). MenuMade never makes the match, so the caps line can ask before a boot and a
  // test without one never starts a finder.
  Queues queues;
  if (!Omc::YouGame::HostedPool() || !Omc::Hooks::MenuMade())
    return queues;
  queues.casual = Omc::YouGame::PoolSearches(false);
  queues.ranked = Omc::YouGame::PoolSearches(true);
  return queues;
}

std::string OfferedCaps()
{
  const Queues queues = Available();
  std::string caps;
  for (const OnlinePick pick : {OnlinePick::Casual, OnlinePick::Ranked})
  {
    if (queues.Has(pick))
      caps += fmt::format(" {}", CapWord(pick));
  }
  return caps;
}

std::string Describe(OnlinePick pick, Outcome outcome)
{
  const std::string_view word = Word(pick);
  switch (outcome)
  {
  case Outcome::Kept:
    return fmt::format("queue pick {}: accepted, starting at the menus", word);
  case Outcome::Started:
    return fmt::format("queue pick {}: searching, as Online -> With Anyone -> {} in Orca's menu",
                       word, pick == OnlinePick::Ranked ? "Ranked" : "Casual");
  case Outcome::NoQueue:
    return fmt::format("queue pick {0}: this game has no {0} queue", word);
  case Outcome::Duplicate:
    return fmt::format("queue pick {}: a pick is already waiting: ignored", word);
  case Outcome::Busy:
    return fmt::format("queue pick {}: a search or match is already under way: ignored", word);
  case Outcome::Waiting:
    break;
  }
  return fmt::format("queue pick {}: waiting", word);
}

Outcome Request(OnlinePick pick)
{
  Outcome outcome = Outcome::Kept;
  {
    std::lock_guard lock(s_mutex);
    if (s_pending)
      outcome = Outcome::Duplicate;
    else if (!QueuePick(pick) || (s_ready && !Available().Has(pick)))
      outcome = Outcome::NoQueue;
    else
      s_pending = pick;
  }
  Log(pick, outcome);
  return outcome;
}

Outcome Ready()
{
  std::optional<OnlinePick> dropped;
  {
    std::lock_guard lock(s_mutex);
    s_ready = true;
    if (!s_pending)
      return Outcome::Waiting;
    if (Available().Has(*s_pending))
      return Outcome::Kept;
    dropped = std::exchange(s_pending, std::nullopt);
  }
  Log(*dropped, Outcome::NoQueue);
  return Outcome::NoQueue;
}

Outcome Boundary(bool can_search, bool busy)
{
  OnlinePick pick;
  Outcome outcome;
  {
    std::lock_guard lock(s_mutex);
    if (!s_ready || !s_pending || (!busy && !can_search))
      return Outcome::Waiting;
    pick = *std::exchange(s_pending, std::nullopt);
    outcome = busy ? Outcome::Busy : Outcome::Started;
  }
  Log(pick, outcome);
  if (outcome == Outcome::Started)
  {
    // As the game's own Online menu pick does (Games/Brawl/OnlineMenu.cpp ReadOnlineMenu).
    if (auto* const start = s_test_start.load())
      start(pick);
    else
      AnnounceOnlinePick(pick);
  }
  return outcome;
}

void Clear()
{
  std::lock_guard lock(s_mutex);
  s_pending.reset();
  s_ready = false;
}

std::optional<OnlinePick> Pending()
{
  std::lock_guard lock(s_mutex);
  return s_pending;
}

void SetQueuesForTests(std::optional<Queues> queues)
{
  std::lock_guard lock(s_test_mutex);
  s_test_queues = queues;
}

void SetStartForTests(void (*start)(OnlinePick pick))
{
  s_test_start = start;
}
}  // namespace Orca::UX::PagePick
