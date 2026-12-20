// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later
#include <gtest/gtest.h>

#include <string_view>

#include "Common/ScopeGuard.h"
#include "Core/Orca/Status.h"
#include "InputCommon/MenuClick.h"

namespace MC = InputCommon::MenuClick;

// `embed menu on|off`: the one word after the verb, nothing else (Platform::ProcessEmbedCommands
// answers `unsupported menu` to the rest).
TEST(MenuClick, TheVerbTakesOnlyOnOrOff)
{
  EXPECT_EQ(MC::ParseWord("on"), true);
  EXPECT_EQ(MC::ParseWord("off"), false);
  EXPECT_EQ(MC::ParseWord(" on"), true);  // The rest of the line, after the verb's space.
  EXPECT_EQ(MC::ParseWord(" off\r"), false);
  EXPECT_EQ(MC::ParseWord("\toff \t"), false);
  for (const std::string_view bad :
       {"", " ", "On", "OFF", "1", "0", "true", "on off", "onx", "o n", "menu on"})
  {
    EXPECT_FALSE(MC::ParseWord(bad).has_value()) << bad;
  }
}

TEST(MenuClick, TheCapIsStatusesWord)
{
  EXPECT_EQ(MC::CAP, std::string_view(Orca::Status::MENUCLICK_CAP));
  EXPECT_EQ(MC::CAP.find(' '), std::string_view::npos);
}

// A device button's read: a press while the menu is open never reaches the game, and stays held
// back until it is let go, even if the menu closes first (the click that closes the page's menu is
// usually still down when `menu off` or `focus` arrives).
TEST(MenuClick, APressDuringTheMenuIsHeldBackUntilReleased)
{
  // Closed menu, nothing held back: what the device reads.
  EXPECT_TRUE(MC::Decide(false, false, true).pass);
  EXPECT_FALSE(MC::Decide(false, false, true).held_back);
  EXPECT_FALSE(MC::Decide(false, false, false).pass);
  // Open: held back.
  EXPECT_FALSE(MC::Decide(true, false, true).pass);
  EXPECT_TRUE(MC::Decide(true, false, true).held_back);
  // Closed again but still down: still held back.
  EXPECT_FALSE(MC::Decide(false, true, true).pass);
  EXPECT_TRUE(MC::Decide(false, true, true).held_back);
  // Let go: the latch clears, open or not.
  for (const bool open : {false, true})
  {
    EXPECT_FALSE(MC::Decide(open, true, false).pass);
    EXPECT_FALSE(MC::Decide(open, true, false).held_back);
  }
}

TEST(MenuClick, TheLatchFollowsEachButton)
{
  MC::Latch latch;
  EXPECT_TRUE(latch.Pass(0, true, false));
  EXPECT_FALSE(latch.Pass(0, false, false));
  // Pressed while the menu is open; the menu closes; it is released; then a new press counts.
  EXPECT_FALSE(latch.Pass(0, true, true));
  EXPECT_FALSE(latch.Pass(0, true, false));
  EXPECT_FALSE(latch.Pass(0, true, false));
  EXPECT_TRUE(latch.Pass(1, true, false));  // Another button is its own.
  EXPECT_FALSE(latch.Pass(0, false, false));
  EXPECT_TRUE(latch.Pass(0, true, false));
  // A press under way when the menu opens: the game sees it let go, and not again until a new
  // press.
  EXPECT_FALSE(latch.Pass(1, true, true));
  EXPECT_FALSE(latch.Pass(1, true, false));
  EXPECT_FALSE(latch.Pass(1, false, false));
  EXPECT_TRUE(latch.Pass(1, true, false));
  // Each latch is its own (DInput, the cursor's GetAsyncKeyState, the window's own reads).
  MC::Latch other;
  EXPECT_FALSE(latch.Pass(2, true, true));
  EXPECT_TRUE(other.Pass(2, true, false));
  // Past the latch's buttons only the open menu holds a press back.
  EXPECT_FALSE(latch.Pass(MC::Latch::BUTTONS, true, true));
  EXPECT_TRUE(latch.Pass(MC::Latch::BUTTONS, true, false));
  EXPECT_FALSE(latch.Pass(1000, false, false));
}

// The real flow. The page sends "blur" with its menu, so the input gate is closed and no read
// reaches a mouse device while the menu is open (InputReference::State). The click that closes the
// menu goes down unread; "orca click" brings "focus", which turns the menu off and opens the gate
// while the button is still down. The first read must not see it, on the devices' latch (DInput,
// Quartz, XInput2) as in a window loop's.
TEST(MenuClick, TheClosingClickNeverReachesTheGame)
{
  const Common::ScopeGuard reset([] {
    MC::SetOpen(false);
    for (std::size_t button = 0; button < MC::Latch::BUTTONS; ++button)
      MC::Devices().Pass(button, false);  // Nothing is left held back for later tests.
  });
  MC::SetOpen(false);
  MC::Latch window;
  for (MC::Latch* latch : {&MC::Devices(), &window})
  {
    bool gate = true;
    // As InputReference::State: with the gate closed nothing reads the device.
    const auto read = [&](std::size_t button, bool down) {
      return gate && latch->Pass(button, down);
    };
    for (std::size_t button = 0; button < 4; ++button)
      read(button, false);
    EXPECT_TRUE(read(2, true));  // Held for the game before the menu opens.

    gate = false;  // "blur"
    MC::SetOpen(true);
    // The left button goes down on the picture or on the page's menu: nothing reads it.
    MC::SetOpen(false);  // "orca click", then "focus": menu off...
    gate = true;         // ...and the gate open, the button still down.
    EXPECT_FALSE(read(0, true));
    EXPECT_FALSE(read(0, true));
    EXPECT_FALSE(read(0, false));
    EXPECT_TRUE(read(0, true));  // A new press is the game's.
    EXPECT_FALSE(read(0, false));
    // The button held when the menu opened reads let go until it is.
    EXPECT_FALSE(read(2, true));
    EXPECT_FALSE(read(2, false));
    EXPECT_TRUE(read(2, true));
    // A button that stayed up: its first read clears the mark.
    EXPECT_FALSE(read(1, false));
    EXPECT_TRUE(read(1, true));
    // Opening again marks it again, without a read while the menu is open; "menu on" twice changes
    // nothing more.
    MC::SetOpen(true);
    MC::SetOpen(true);
    MC::SetOpen(false);
    EXPECT_FALSE(read(1, true));
    EXPECT_FALSE(read(1, false));
    EXPECT_TRUE(read(1, true));
    read(1, false);
    read(2, false);
  }
}

// HoldAll by hand, and a Latch gone before the menu opens is no longer marked.
TEST(MenuClick, HoldAllHoldsEveryButtonUntilEachReadsUp)
{
  MC::Latch latch;
  EXPECT_TRUE(latch.Pass(5, true, false));
  latch.HoldAll();
  for (std::size_t button = 0; button < MC::Latch::BUTTONS; ++button)
    EXPECT_FALSE(latch.Pass(button, true, false)) << button;
  EXPECT_FALSE(latch.Pass(7, false, false));
  EXPECT_TRUE(latch.Pass(7, true, false));
  EXPECT_FALSE(latch.Pass(5, true, false));
  {
    MC::Latch gone;
  }
  const Common::ScopeGuard reset([] {
    MC::SetOpen(false);
    for (std::size_t button = 0; button < MC::Latch::BUTTONS; ++button)
      MC::Devices().Pass(button, false);
  });
  MC::SetOpen(true);
  EXPECT_FALSE(latch.Pass(7, true, false));
}

TEST(MenuClick, TheDevicesFollowTheOpenMenu)
{
  const Common::ScopeGuard reset([] { MC::SetOpen(false); });
  MC::SetOpen(false);
  EXPECT_FALSE(MC::IsOpen());
  MC::Latch latch;
  MC::SetOpen(true);
  EXPECT_TRUE(MC::IsOpen());
  EXPECT_FALSE(latch.Pass(3, true));
  MC::SetOpen(false);
  EXPECT_FALSE(MC::IsOpen());
  EXPECT_FALSE(latch.Pass(3, true));
  EXPECT_FALSE(latch.Pass(3, false));
  EXPECT_TRUE(latch.Pass(3, true));
  EXPECT_FALSE(latch.Pass(3, false));
}

// A window message: with the menu open every button's press and release goes nowhere, a press says
// "orca click" and only a left press may close an open Orca screen; with it closed, nothing
// changes.
TEST(MenuClick, AWindowButtonIsSwallowedOnlyWhileTheMenuIsOpen)
{
  for (const MC::Button button :
       {MC::Button::Left, MC::Button::Right, MC::Button::Middle, MC::Button::Other})
  {
    for (const bool down : {false, true})
    {
      const MC::Route closed = MC::RouteButton(false, button, down);
      EXPECT_FALSE(closed.swallow);
      EXPECT_FALSE(closed.click);
      EXPECT_FALSE(closed.outside);
      const MC::Route open = MC::RouteButton(true, button, down);
      EXPECT_TRUE(open.swallow);
      EXPECT_EQ(open.click, down);
      EXPECT_EQ(open.outside, down && button == MC::Button::Left);
    }
  }
}
