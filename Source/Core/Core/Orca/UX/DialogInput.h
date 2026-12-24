// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Common/CommonTypes.h"
#include "InputCommon/GCPadStatus.h"

namespace ciface::Core
{
class DeviceContainer;
}

namespace ControllerEmu
{
class ControlGroup;
}

// The input every Orca screen drawn over the game shares: the join panel's pages (Omc/JoinPanel.h:
// Play online / Play by Join Code, its Ask, Try again, lobby and waiting pages), the Brawl Online
// sign-in and opt-in (UX/BrawlOnlineSignIn.h, UX/BrawlOnlineOptIn.h). Whatever the player holds
// answers each of them the same way, so no screen reads a device of its own.
//
// - The keyboard: the window loops' keys (UX/TextEntry.h), as before.
// - The controller the player plays with, from wherever the game reads it: the app's stream
//   (UX/ControllerSource.h), a GameCube adapter (Orca's own read, Omc/LocalPad.h, or Dolphin's
//   adapter port), Dolphin's own mapping (StandardPad), or a test's script. Each read hands its pad
//   to Sample. While a screen holds the pads (TextEntry::PadCaptured) a new press of A is Enter
//   (confirm the focused item), B is Escape (back or cancel, where the screen has one), and the
//   D-pad or the main stick are the arrow keys (move the focus): UX/PadKeys.h, one per controller,
//   so a press counts once however many reads see it. The game gets that controller neutral
//   meanwhile, and whatever is still down when the screen closes, the main stick included, stays
//   hidden from the game until it is let go (the A that confirmed never lands in the game). Brawl
//   Online's chat box, a text box that holds the keyboard, gets no pad keys (its Enter sends what
//   is typed).
// - The mouse: PointerOn for each item a screen draws. A left click on it activates it (a text
//   field: focuses it); the pointer moving onto a button moves the focus there, and a text field
//   being typed into keeps it. A click outside closes a screen only where it did before
//   (TextEntry::PressOutside: the join panel's Ask page and lobby wait).
//
// Host-only: nothing here reads or writes emulated state, and nothing it hides from the game is
// recorded differently on another machine (a session records the pad this machine sends).
namespace Orca::UX::DialogInput
{
enum class Source : u8
{
  Script,    // a test harness's pad (Rollback::Harness); index 0
  App,       // the app's controller stream; index: the local seat's ordinal
  Adapter,   // a GameCube adapter; index: its channel
  Standard,  // Dolphin's own mapping (StandardPad); index: the port
};

// What Sample returns while a screen holds the pads: every button (the origin bits aside).
inline constexpr u16 EVERY_BUTTON = 0x1f7f;

// One read of a controller (any thread; it locks). While a screen holds the pads, the presses new
// since this controller's last read become the screen's keys, queued only when `send` (the player's
// window is in front; the state follows the pad either way, so a press made elsewhere never counts
// on coming back). Returns what the game must not see from it now: EVERY_BUTTON while a screen holds
// the pads, else the buttons down as it closed and not let go since, PadKeys::STICK for the stick.
u16 Sample(Source source, int index, const GCPadStatus& pad, bool send = true);
// What the game gets of `pad` when Sample returned `hidden`: neutral when it hid every button (a
// screen holds the pads: sticks centred, triggers up, connected as it is), else `pad` without them,
// its main stick centred for PadKeys::STICK.
// For a read whose game pad is not the one it samples (Dolphin's own: StandardPad for the screen,
// the port's mapping for the game).
GCPadStatus ForGame(GCPadStatus pad, u16 hidden);
// Sample, then ForGame: one pad for both.
GCPadStatus Filter(Source source, int index, GCPadStatus pad, bool send = true);
// What that controller hides from the game (as Sample returns it), without reading it. Any thread.
u16 Hidden(Source source, int index);
// Whether a read path that reads `source` only for the screens needs to: a screen holds the pads,
// or the controller's last read saw one, or it still hides a button. Any thread.
bool Wanted(Source source, int index);

// The player is in front: Orca's window has the focus, or the game takes input in the background
// (Dolphin's setting, or the app's pads only, ORCA_VIRTUAL_PAD_ONLY).
bool InFront();

// The player's A and B on `buttons` (a GCPad's Buttons group), read with the input gate open
// (TextEntry closes it while a screen holds the pads) and the gate restored after.
u16 MappedButtons(const ControllerEmu::ControlGroup& buttons);
// Dolphin's own controller on `port`, for the screens: the port mapping's A and B (keyboard
// bindings only when focused and no text field is typing), and on
// port 0 every gamepad ControllerInterface names in the standard layout (SDL, XInput,
// Windows.Gaming.Input): the D-pad and left stick, plus south A and west or east B only on pads
// without a mapping. A mapped Return still latches A, but the window sends Enter. CPU thread.
struct StandardInput
{
  GCPadStatus pad;
  bool return_down = false;
};
StandardInput StandardPad(int port);
StandardInput StandardPad(int port, const ControllerEmu::ControlGroup* buttons,
                          const ciface::Core::DeviceContainer& devices, bool allow_keyboard);
u16 Sample(Source source, int index, const StandardInput& input, bool send = true);

// The mouse on one item a screen draws, its box [x0, x1) x [y0, y1) in the overlay's pixels. Video
// thread, inside the screen's ImGui window. Hover counts only for a pointer that moved this frame,
// so a pointer resting over a button never pulls the focus back from the pad's D-pad.
enum class Pointer
{
  None,
  Hover,  // move the focus here (a screen keeps a text field that is being typed into)
  Click,  // activate it (a text field: focus it)
};
Pointer PointerOn(float x0, float y0, float x1, float y1);

// Tests: forget every controller.
void ResetForTest();
}  // namespace Orca::UX::DialogInput
