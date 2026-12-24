// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <optional>
#include <string_view>

// The page's menu over an embedded game: `embed menu on|off` on stdin, offered as cap "menuclick"
// (Orca/Status.h). While the menu is open a mouse press on Orca's picture only closes it, and
// nothing in Orca acts on it:
// - the game: every mouse button reads up on the ControllerInterface mouse devices (DInput,
//   Quartz, XInput2), so no pad, emulated pointer button or Wiimote mapped to a click sees it;
// - Orca's own controls: the YouGame button (UX/YgOrb.h) neither takes the press nor shows it;
// - Orca's own screens (UX/TextEntry.h): a left press outside the open join panel's closes it
//   (TextEntry::PressOutside), and one on it does nothing.
// On Windows the press lands in Orca's window, which prints "orca click" for it as for any press
// (never "orca orb"); on macOS and Linux it goes through to the page, as always. Moving the mouse
// is unchanged.
//
// The press that closes the menu is usually still down when "menu off" or "focus" arrives, and
// nothing read it while the menu was open: the page sends "blur" with its menu, and with the input
// gate closed no ControllerInterface read reaches a device (InputReference::State). So opening the
// menu marks every button of every Latch held back at once, and only a read that sees the button
// up clears its mark: a press under way when the menu opens, made while it is open, or still down
// when it closes stays up for the game until it is let go. Closing the menu clears no mark.
//
// Off at start, and again at the run's end, a new boot, "hide", "focus", "quit", a new "caps" line
// from the app (a page that attached again) and a closed stdin, so a menu the page never closed
// can't keep eating clicks.
namespace InputCommon::MenuClick
{
// The cap that tells the page Orca understands `embed menu on|off`.
inline constexpr std::string_view CAP = "menuclick";

// The words after "menu": "on" or "off", nothing more. nullopt: malformed.
std::optional<bool> ParseWord(std::string_view rest);

// Any thread. Opening marks every button of every Latch held back (Latch::HoldAll).
bool IsOpen();
void SetOpen(bool open);

// One reader's view of one mouse button: whether it sees a press now, and whether the press is held
// back from it until let go.
struct Read
{
  bool pass;
  bool held_back;
};
constexpr Read Decide(bool menu_open, bool held_back, bool down)
{
  if (!down)
    return {false, false};
  if (menu_open || held_back)
    return {false, true};
  return {true, false};
}

// Decide for each button of one source of mouse state. Each source keeps its own (the devices, each
// window loop), so a source that sees a release first never lets another one's press through.
// Every Latch is known to SetOpen for as long as it lives.
class Latch
{
public:
  static constexpr std::size_t BUTTONS = 32;
  Latch();
  ~Latch();
  Latch(const Latch&) = delete;
  Latch& operator=(const Latch&) = delete;

  // `button` in the source's own numbering; past BUTTONS only IsOpen() holds it back. Thread-safe.
  bool Pass(std::size_t button, bool down);
  bool Pass(std::size_t button, bool down, bool menu_open);
  // Every button held back until a read sees it up: the menu opened (SetOpen).
  void HoldAll();

private:
  std::array<std::atomic<bool>, BUTTONS> m_held_back{};
};
// The ControllerInterface mouse devices' latch.
Latch& Devices();

// What a window loop does with a mouse button message on Orca's picture.
enum class Button
{
  Left,
  Right,
  Middle,
  Other,
};
struct Route
{
  // The press or release goes nowhere: not to Orca's controls or screens, not to the system.
  bool swallow = false;
  // Say "orca click" (Windows: the page never sees a press on Orca's window).
  bool click = false;
  // A left press: the open Orca screen closes if it lies outside its panel
  // (TextEntry::PressOutside).
  bool outside = false;
};
constexpr Route RouteButton(bool menu_open, Button button, bool down)
{
  if (!menu_open)
    return {};
  return {true, down, down && button == Button::Left};
}

// Test only: `test click <x> <y> [left|right]` on stdin, with the test mark (ORCA_TEST_COMMANDS=1
// in a session; Embed::ParseTestLine). A click at fractions 0..1 of Orca's render window, x from the
// left and y from the top, that the platform posts to its own window as the system's own button
// messages (Platform::InjectTestClick): from the window's message loop on it takes a real click's
// path (RouteButton above, "orca click", Orca's screens, the YouGame button). Posted messages never
// reach the game's mouse devices (Devices()), which read the hardware.
struct TestClick
{
  double x = 0;
  double y = 0;
  Button button = Button::Left;
};
// The words after "click": two fractions 0..1 ("0", "1", "0.5", at most six decimals; no sign or
// exponent), then "left" (the default) or "right", nothing more. nullopt: malformed.
std::optional<TestClick> ParseTestClick(std::string_view rest);
// The client pixel the click lands on, in a client area `width` x `height`, always inside it.
struct Pixel
{
  int x = 0;
  int y = 0;
};
Pixel TestClickPixel(const TestClick& click, int width, int height);
// The press and the release a platform posts for it, in that order.
struct Press
{
  Button button;
  bool down;
};
constexpr std::array<Press, 2> TestClickPresses(const TestClick& click)
{
  return {Press{click.button, true}, Press{click.button, false}};
}
}  // namespace InputCommon::MenuClick
