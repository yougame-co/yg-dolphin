// The kit for a game whose online menu lives inside the game image (its own search button, status text
// and back-out), rather than in the emulator's menu bar. The game's menu code (an HLE hook, a mailbox
// the fork reads) calls these on the emulated CPU thread.
//
// Safe on the CPU thread: these never take the kit's lock and never call OmcKit or OmcKitFind there.
// The kit's poll thread can hold that lock while it waits for the CPU thread (a CPUThreadGuard), so a
// kit call from the CPU thread can deadlock. Every kit call goes to the UI thread as a Core host job,
// and State() returns what those jobs last saw. Call any of these from any thread.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <any>
#include <string>

#include "OmcKit.h"
#include "OmcKitFind.h"

namespace OmcKitMenu
{
enum class Phase
{
  Idle,       // nothing asked, or the match this menu followed is over
  Searching,  // a search is on, or a code is awaited
  Connected,  // a match is on (meeting, choosing, loading or playing: see `driver`)
  Failed,     // the search ended without a match, or couldn't start (`text` says which)
};

struct Status
{
  Phase phase = Phase::Idle;
  OmcKit::DriverState driver = OmcKit::DriverState::Idle;  // Connected: "connecting" is Meeting
  std::string text;  // one line for the game's status text; "" when there is nothing to say
  OmcKitFind::Outcome outcome{};
  // Game-owned profiles only. A connected peer and, after Load, the profile's validated
  // native setup. A value copy, never a driver, link or pointer into guest memory.
  bool host = false;
  std::string local_name, peer;
  std::any setup;
  OmcKit::GroupStatus group{};
};

// Search YouGame's pool for `pool_mode` (the library's queue target {"mode": pool_mode}, "unranked"
// when null or empty), ranked when asked. Runs OmcKitFind::Find on the UI thread.
void Search(const char* pool_mode, bool ranked = false, unsigned seats = 1);
// From a frame boundary only on forks without a UI poll timer. Coalesces host jobs.
void Poll();
// The match comes from a code entered elsewhere: Searching until a match is on. Cancels this menu's
// search and opens the code box SetCodeEntry gave (OmcKitQt::AddMenu gives Play by code); without
// one, a line on screen says to enter the code.
void WaitForCode();
// Back out: cancels the search, and leaves the match only when this menu's own Search found it and it
// is still Meeting. A match joined by code, or past Meeting, is left alone, since game menus send
// their cleanup on every load.
void Stop();
// The menu's state, as of the last UI-thread look (a frame or so old). Idle unless Search or
// WaitForCode asked, except game-owned profiles also receive directly matched sessions.
Status State();

// The fork's code box, called on the UI thread by WaitForCode while no match is on. nullptr: none.
void SetCodeEntry(void (*open)());
}  // namespace OmcKitMenu
