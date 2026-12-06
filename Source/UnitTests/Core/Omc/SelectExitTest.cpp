// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>

#include <gtest/gtest.h>

#include "Core/Omc/SelectExit.h"
#include "InputCommon/GCPadStatus.h"

using namespace Omc::SelectExit;

TEST(OmcSelectExit, StageSelectIsTappedBack)
{
  u32 pressed = 0, presses = 0;
  bool was = false;
  for (u32 frame = 1; frame <= 200; ++frame)
  {
    const bool down = Buttons(Screen::Stages, frame) == PAD_BUTTON_B;
    pressed += down;
    presses += down && !was;
    was = down;
  }
  // Pressed and let go, again and again: each press goes back a screen.
  EXPECT_GE(presses, 9u);
  EXPECT_LT(pressed, 100u);
}

TEST(OmcSelectExit, CharacterSelectIsHeldBack)
{
  // Held long enough for the game's hold-B exit, let go a moment, then again.
  u32 run = 0, longest = 0;
  for (u32 frame = 1; frame <= 400; ++frame)
  {
    run = Buttons(Screen::Characters, frame) == PAD_BUTTON_B ? run + 1 : 0;
    longest = std::max(longest, run);
  }
  EXPECT_GE(longest, 80u);
  EXPECT_EQ(Buttons(Screen::Characters, 95), 0);
}

TEST(OmcSelectExit, NothingElsewhere)
{
  for (u32 frame = 0; frame < 200; ++frame)
    EXPECT_EQ(Buttons(Screen::Other, frame), 0);
}

TEST(OmcSelectExit, TheOtherPlayersName)
{
  EXPECT_EQ(Them("Ivy"), "Ivy");
  EXPECT_EQ(Them("  Ivy "), "Ivy");
  EXPECT_EQ(Them(""), "The other player");
  EXPECT_EQ(Them("   "), "The other player");
  EXPECT_EQ(Them("Ivy") + " left", "Ivy left");
  EXPECT_EQ(Them("") + " left", "The other player left");
}

TEST(OmcSelectExit, WaitingCountsDown)
{
  EXPECT_EQ(WaitingText("Ivy", 0, false), "Waiting for Ivy to pick (60 s)");
  EXPECT_EQ(WaitingText("Ivy", 500'000, false), "Waiting for Ivy to pick (60 s)");
  EXPECT_EQ(WaitingText("Ivy", 59'000'001, false), "Waiting for Ivy to pick (1 s)");
  EXPECT_EQ(WaitingText("Ivy", PICK_WAIT_US + 5, false), "Waiting for Ivy to pick (0 s)");
  EXPECT_EQ(WaitingText("The other player", 30'000'000, true),
            "Waiting for the other player to pick (30 s). Press Escape, or hold Z and Start, to "
            "leave");
}

TEST(OmcSelectExit, OffUntilStarted)
{
  Stop();
  EXPECT_FALSE(Active());
  EXPECT_FALSE(Pad().has_value());
  Start();
  EXPECT_TRUE(Active());
  ASSERT_TRUE(Pad().has_value());
  EXPECT_EQ(Pad()->stickX, u8{GCPadStatus::MAIN_STICK_CENTER_X});
  Stop();
  EXPECT_FALSE(Pad().has_value());
}
