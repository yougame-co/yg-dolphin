// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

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
// a release first. A button pressed while it is open and still down when it closes stays hidden from
// the game until it is let go, so the B that closed it does not also take the game back a page.
// Buttons held from before it opened are left alone.
//
// Host-only: the screen never opens during online play (BrawlOnlineSignIn::OnlineActive), and what
// the game gets is the pad the session records, as always. UX/DialogInput.h keeps one of these per
// controller for every read path, so all of Orca's screens answer every controller the same way.
namespace Orca::UX
{
class PadKeys
{
public:
  static constexpr u16 BUTTONS = PAD_BUTTON_A | PAD_BUTTON_B | PAD_BUTTON_UP | PAD_BUTTON_DOWN |
                                 PAD_BUTTON_LEFT | PAD_BUTTON_RIGHT;
  // How far from centre the main stick counts as pushed, and how near it must come back first.
  static constexpr int STICK_ON = 56;
  static constexpr int STICK_OFF = 28;

  struct Step
  {
    std::vector<TextEntry::Key> keys;  // pressed this sample, oldest first
    u16 hidden = 0;  // buttons the game must not see this sample
    // Every button of this pad was let go at some sample since the screen opened (or none was down
    // when it opened): a press now is meant for the screen, not one still going from the game.
    bool released = false;
  };
  // Every button a press can come from (not the origin bits).
  static constexpr u16 ALL_BUTTONS = 0x1f7f;
  // One sample of the local pad, and whether a screen holds the keyboard. Pure, no I/O.
  Step Next(const GCPadStatus& pad, bool capturing);
  // The buttons hidden from the game since the screen closed, without taking a sample.
  u16 Hidden() const { return m_hidden; }
  // The last sample was taken with the screen open.
  bool Open() const { return m_capturing; }
  // Buttons pressed while the screen is open and not let go since: what Next hides once it closes.
  u16 Pressed() const { return m_pressed; }

private:
  enum Direction : u8
  {
    UP = 1,
    DOWN = 2,
    LEFT = 4,
    RIGHT = 8,
  };
  u8 StickDirections(const GCPadStatus& pad) const;

  bool m_capturing = false;
  u16 m_buttons = 0;  // the last sample's
  u8 m_stick = 0;     // directions the stick held at the last sample
  u16 m_pressed = 0;  // buttons pressed while the screen is open and not let go since
  u16 m_hidden = 0;
  bool m_released = false;  // Step::released, kept while the screen stays open
};
}  // namespace Orca::UX
