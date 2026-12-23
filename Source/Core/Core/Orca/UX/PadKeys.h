// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Orca/UX/TextEntry.h"
#include "InputCommon/GCPadStatus.h"

// The local pad on a screen that holds the keyboard (UX/TextEntry.h, UX/BrawlOnlineSignIn.h).
// Under the desktop app the keyboard goes to the app's window, not Orca's, so without this a player
// on a pad could not leave the screen: every pad reads neutral while it is open.
//
// A press while the screen is open becomes one of the screen's keys: A is Enter, B is Escape, and
// the D-pad or the main stick are the arrow keys (Up, Down, Left, Right), which move the focus. Only presses made while it is open count: buttons already down when it opens wait for
// a release first.
//
// Whatever is down when the screen closes, for any reason, stays hidden from the game until it is let
// go: every button and the main stick, also when held since before it opened. So the B that closed it
// does not also take the game back a page. Let go means up for TextEntry::LET_GO: the app's page sends
// an empty pad every 100 ms beside another sender's, which is no release. The stick is also let go
// once it is pushed another way (a dash back takes less time than that).
//
// Host-only: hidden before the pad is sent or recorded, so every player still runs the same input.
// UX/DialogInput.h keeps one of these per controller for every read path, so all of Orca's screens
// answer every controller the same way.
namespace Orca::UX
{
class PadKeys
{
public:
  using Clock = std::chrono::steady_clock;
  static constexpr u16 BUTTONS = PAD_BUTTON_A | PAD_BUTTON_B | PAD_BUTTON_UP | PAD_BUTTON_DOWN |
                                 PAD_BUTTON_LEFT | PAD_BUTTON_RIGHT;
  // How far from centre the main stick counts as pushed, and how near it must come back first.
  static constexpr int STICK_ON = 56;
  static constexpr int STICK_OFF = 28;

  struct Step
  {
    std::vector<TextEntry::Key> keys;  // pressed this sample, oldest first
    u16 hidden = 0;  // of ALL_BUTTONS and STICK, what the game must not see (a closed screen)
    // Every button of this pad was let go at some sample since the screen opened (or none was down
    // when it opened): a press now is meant for the screen, not one still going from the game.
    bool released = false;
    // The stick and the D-pad were centred at the sample before: a direction in `keys` is a new push,
    // not a stick held since earlier and rolled another way.
    bool from_centre = false;
  };
  // Every button a press can come from (not the origin bits).
  static constexpr u16 ALL_BUTTONS = 0x1f7f;
  // The main stick as one more button of `hidden`: a bit no pad's button word uses.
  static constexpr u16 STICK = 0x4000;
  // Of ALL_BUTTONS and STICK (further from centre than STICK_OFF), those down on `pad`.
  static u16 Down(const GCPadStatus& pad);
  // One sample of the local pad, and whether a screen holds the keyboard. Pure, no I/O.
  Step Next(const GCPadStatus& pad, bool capturing, Clock::time_point now = Clock::now());
  // What is hidden from the game since the screen closed or, while it is open, what will be if it
  // closes now. Without taking a sample.
  u16 Hidden() const { return m_hidden; }
  // Of BUTTONS, those down at the last sample.
  u16 Buttons() const { return m_buttons; }
  // The last sample was taken with the screen open.
  bool Open() const { return m_capturing; }

private:
  enum Direction : u8
  {
    UP = 1,
    DOWN = 2,
    LEFT = 4,
    RIGHT = 8,
    ANY = 15,
  };
  // `already`: the directions that need only STICK_OFF, not STICK_ON, to count as held.
  static u8 StickDirections(const GCPadStatus& pad, u8 already);
  u16 Hide(const GCPadStatus& pad, bool capturing, Clock::time_point now);

  bool m_capturing = false;
  u16 m_buttons = 0;  // the last sample's
  u8 m_stick = 0;     // directions the stick held at the last sample
  u16 m_hidden = 0;
  u16 m_down = 0;   // Down at the last sample
  u8 m_pushed = 0;  // directions of the stick when it was last off centre
  std::array<Clock::time_point, 16> m_last_down{};  // of each bit of Down
  bool m_released = false;  // Step::released, kept while the screen stays open
};
}  // namespace Orca::UX
