// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>

// The choice to play on Brawl Online's own servers on this PC, drawn by the overlay over the game.
// Only a the vendored core hand-test build shows it (ORCA_BO_OPTIN_BUTTON), and only to the YouGame
// accounts it lists (BoMode::HerServersIdentity); every other player stays offline as before.
//
// Off: "Play on Brawl Online's servers on this PC" or "Not now" (B or Esc). On: "Continue", the
// default after a few seconds, or "Stop using Brawl Online's servers on this PC". Up, Down, Left,
// Right and Tab move, Enter or A presses, a click presses. While it is open the keyboard and pads
// are the panel's (UX/TextEntry.h), so it never opens while online play runs and closes if it starts.
// Host-only: nothing here reads or writes emulated state.
namespace Orca::UX::BrawlOnlineOptIn
{
enum class Choice
{
  TurnOn,    // off, "Play on Brawl Online's servers on this PC"
  NotNow,    // off, "Not now", B or Esc
  Continue,  // on, "Continue", B or Esc, or the timeout
  TurnOff,   // on, "Stop using Brawl Online's servers on this PC"
  Closed,    // closed with no choice (online play started under it)
};
// Runs on the video thread once, after the panel closed.
using Done = std::function<void(Choice)>;

// Opens the panel; `on` says whether this PC uses Brawl Online's servers now. False, opening
// nothing, while online play runs. Any thread.
bool Open(bool on, Done done);
bool IsOpen();
// The overlay's draw (video thread, inside the ImGui frame). Nothing while closed.
void Draw();
}  // namespace Orca::UX::BrawlOnlineOptIn
