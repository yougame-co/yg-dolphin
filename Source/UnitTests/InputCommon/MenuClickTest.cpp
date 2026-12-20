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
