// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The select screens of an online match, when it won't happen. Each player picks on their own
// screens, so the other player can be gone, or still picking, while this one is done. Then no match
// starts: this player is taken back out of the select screens to the main menu, as holding B would,
// and told why. A new pairing can also arrive while Brawl is still leaving the previous match.

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "Common/CommonTypes.h"

struct GCPadStatus;

namespace Orca::UX
{
class GuestMemory;
}

namespace Omc
{
class Guest;

namespace SelectExit
{
// The longest the way out may take; then the controller is the player's again.
constexpr u32 LIMIT_FRAMES = 900;

enum class Screen
{
  Other,
  Characters,
  Stages,
  Back,
  Confirm,
  Start,
};

// The buttons on the way out, `frame` frames after it began. Pure.
u16 Buttons(Screen screen, u32 frame);

// The player's way out of a menu or a previous select. Never confirms a dialog.
Screen BackOut(std::string_view scene, std::string_view sequence);

// Ports as bits: bit n is port n. Between matches each machine's controller drives port 0 only,
// yet a results screen (scVsResult) waits for every fighter of its match to confirm. A 1v1's
// second seat confirms port 1 (SecondSeat); a group match's other ports have to be confirmed on
// every machine too (w5x4g: a 2v2's P3 and P4 kept the results up).
constexpr u8 OWN_PORT = 1 << 0;
constexpr u8 SECOND_SEAT_PORT = 1 << 1;
// The ports the results of a match wait on. `mesh`: an OMC1 match, `played`: its PlayedPorts. An
// OMC0 match keeps the 1v1's two. Pure.
constexpr u8 ResultsPorts(bool mesh, u32 played)
{
  return mesh ? static_cast<u8>((played & 0xF) | OWN_PORT) : OWN_PORT | SECOND_SEAT_PORT;
}
// The ports the way out presses on `scene`: on the results, `results` (always port 0); elsewhere
// only port 0, the one menus and the select's exit take. Pure.
u8 PressedPorts(std::string_view scene, u8 results);

// One pairing, until the requested Versus select appears. Only drive screens we know
// how to leave. On anything else (including a save question) give the player the pad.
struct Entry
{
  bool Advance(Orca::UX::GuestMemory& memory, bool enter_versus = true);
  static constexpr u64 TIMEOUT_US = 20'000'000;
  u64 deadline_us = 0;
  bool requested = false;
  u32 pad_frames = 0;
  u64 next_prompt_us = 0;
  bool logged = false;
  // The results ports to confirm here, excluding any driven by SecondSeat.
  u8 results = OWN_PORT;
};

// A 1v1 HELLO name as the peer receives it, or empty for the default. Pure.
std::string MatchName(std::string_view name);
// The other player, as their game names them, or "The other player". Pure.
std::string Them(std::string_view name);
// The other player pressed START while this one still picks. `token_down`: this one's START goes on
// too; with the token in the hand it does nothing. Pure.
std::string ReadyText(std::string_view them, bool token_down);
// The stage screen while the other side has locked in, and the seconds left.
std::string StageText(std::string_view them, u32 seconds);
// While this side waits for the other player's picks. `menu`: Escape opens the online menu. Pure.
std::string WaitingText(std::string_view them, bool menu);

// From the main menu's next frame on, nothing; any thread.
void Start();
void Stop();
bool Active();
// Once a frame, CPU thread.
void Frame(const Guest& g);
// A port's controller while it is under way: port 0's on every screen it drives, the other
// results ports' (Entry::results) on the results.
std::optional<GCPadStatus> Pad(int port = 0);
}  // namespace SelectExit
}  // namespace Omc
