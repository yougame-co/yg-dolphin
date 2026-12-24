// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "Core/Orca/UX/MenuEvents.h"

// The page's queue pick: `embed queue casual|ranked` on stdin, or `queue casual|ranked`, in every
// embed mode (Embed::PrepareLine takes the launcher's prefix off), offered as "pick-casual" /
// "pick-ranked" where this run has that queue (Status.h PICK_CAPS: in a hosted pool, the newest
// words). Orca starts it as if the player had picked Online -> With Anyone -> Casual (or Ranked) in
// its own menu: the same AnnounceOnlinePick (UX/MenuEvents.h), so the same search, ticket and pool,
// and the pick stays the player's to cancel or change in that menu.
//
// Nothing here searches. The run's search backend takes a kept pick at the boundary where it takes
// the game's own Online menu pick (Boundary: Omc/Live.cpp, before its Menu), saying whether it can
// search now and whether a search, a room's wait or a match is already under way. Without the
// command nothing starts: there is no other way in.
namespace Orca::UX::PagePick
{
// The stdin word: "casual" or "ranked" exactly; nullopt for anything else.
std::optional<OnlinePick> ParseWord(std::string_view word);
// "casual" / "ranked" (Casual and Ranked only).
std::string_view Word(OnlinePick pick);
// The cap that offers the pick: "pick-casual" / "pick-ranked" (Casual and Ranked only).
std::string_view CapWord(OnlinePick pick);

// The queues Orca's own menu can search in this run, as its Online -> With Anyone pick decides:
// in a hosted pool (Omc::YouGame::HostedPool) whose match has Orca's online menu (Omc::Hooks::
// MenuMade: its Online -> Casual is Find a match), the queues the pool's tickets ask for (Omc::
// YouGame::PoolSearches: casual; no pool has a ranked queue yet, and there Online -> Ranked stays
// local). Anywhere else none: a profile with the app's queue has the page search it, and its picks
// start on the game's own character select. Any thread; never makes the match.
struct Queues
{
  bool casual = false;
  bool ranked = false;
  bool Has(OnlinePick pick) const;
  bool operator==(const Queues&) const = default;
};
Queues Available();
// " pick-casual", " pick-ranked", both or neither (Available), for the `orca caps` line.
std::string OfferedCaps();

enum class Outcome
{
  Kept,       // waits for Ready and the backend (Boundary)
  Started,    // AnnounceOnlinePick ran
  NoQueue,    // this run has no such queue: nothing happens
  Duplicate,  // a pick was already kept: this one is dropped
  Busy,       // a search, a room's wait or a match was under way: the kept pick is dropped
  Waiting,    // Boundary: nothing kept, or not ready yet
};
// The log line for an outcome ("queue pick ranked: this game has no ranked queue").
std::string Describe(OnlinePick pick, Outcome outcome);

// The page's pick (main thread). Before Ready it is kept whatever it is (the queues are known once
// the game has booted); after, a pick for a queue this run lacks is dropped (NoQueue). A second
// pick while one is kept is dropped (Duplicate). Logs.
Outcome Request(OnlinePick pick);
// Orca said "ready" (main thread): the boot is done. A kept pick for a queue this run lacks is
// dropped now (NoQueue); otherwise it waits for the backend. Logs.
Outcome Ready();
// The backend, where it takes the game's own Online menu pick (CPU thread, between frames).
// `can_search`: a pick there would search now (the game is on its menus); `busy`: a search, a
// room's wait or a match is under way, which the pick would leave. Starts a kept pick once Ready
// and `can_search` (Started); drops it while `busy` (Busy); otherwise keeps it (Waiting). Logs.
Outcome Boundary(bool can_search, bool busy);
// The page quit, or the run is over: a kept pick goes too, and the next one waits for Ready.
void Clear();
// The pick kept, if any.
std::optional<OnlinePick> Pending();

// Tests: replaces Available (nullopt: the real one), and what Boundary runs to start a pick
// (nullptr: AnnounceOnlinePick).
void SetQueuesForTests(std::optional<Queues> queues);
void SetStartForTests(void (*start)(OnlinePick pick));
}  // namespace Orca::UX::PagePick
