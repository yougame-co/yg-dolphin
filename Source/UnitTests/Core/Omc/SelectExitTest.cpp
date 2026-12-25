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

TEST(OmcSelectExit, BackOutOfSubmenusWithoutConfirmingAnything)
{
  for (const auto scene : {"scSnapShot", "scClearGetter", "scVCTrial", "scSoftList", "scTyFigList",
                           "scSealList", "scSealDisp"})
    EXPECT_EQ(BackOut(scene, "sqMenuMain"), Screen::Back) << scene;
  EXPECT_EQ(BackOut("scQMSetting", "sqQuMelee"), Screen::Back);
  EXPECT_EQ(BackOut("scReplay", "sqReplay"), Screen::Back);
  EXPECT_EQ(BackOut("scEditSelect", "sqEdit"), Screen::Back);
  EXPECT_EQ(BackOut("scSelEvent", "sqEvent"), Screen::Back);
  EXPECT_EQ(BackOut("scAdvName", "sqAdventure"), Screen::Back);
  EXPECT_EQ(BackOut("scTyFigDisp", "sqTyFigDisp"), Screen::Back);
  EXPECT_EQ(BackOut("scSelctCharacter", "sqTraining"), Screen::Characters);
  EXPECT_EQ(BackOut("scSelStage", "sqTraining"), Screen::Stages);
  EXPECT_EQ(BackOut("scMemoryChange", "sqMenuMain"), Screen::Other);
  EXPECT_EQ(BackOut("scCoinShooter", "sqCoinShooter"), Screen::Other);
  EXPECT_EQ(BackOut("scMelee", "sqVsMelee"), Screen::Other);
  for (u32 frame = 0; frame < 60; ++frame)
    EXPECT_EQ(Buttons(Screen::Back, frame), Buttons(Screen::Stages, frame));
}

TEST(OmcSelectExit, NothingElsewhere)
{
  for (u32 frame = 0; frame < 200; ++frame)
    EXPECT_EQ(Buttons(Screen::Other, frame), 0);
}

TEST(OmcSelectExit, FightNamesUseTheSameUtf8PrefixOnBothMachines)
{
  EXPECT_TRUE(MatchName("   ").empty());
  EXPECT_TRUE(MatchName(" Player  ").empty());
  EXPECT_EQ(MatchName("  Fleet 21  "), "Fleet 21");
  const std::string prefix(29, 'a');
  EXPECT_EQ(MatchName(prefix + "雪雪"), prefix + "雪");
  EXPECT_EQ(MatchName(prefix + "x雪"), prefix + "x");
}

TEST(OmcSelectExit, TheOtherPlayersName)
{
  EXPECT_EQ(Them("Ivy"), "Ivy");
  EXPECT_EQ(Them("  Ivy "), "Ivy");
  EXPECT_EQ(Them(""), "The other player");
  EXPECT_EQ(Them("   "), "The other player");
  EXPECT_EQ(Them("Ivy") + " left", "Ivy left");
  EXPECT_EQ(Them("") + " left", "The other player left");
  // omc's name for a copy nobody named (the app sets no OMC_PLAYER_NAME): no name.
  EXPECT_EQ(Them("Player") + " left", "The other player left");
  EXPECT_EQ(Them(" Player ") + " left", "The other player left");
}

// START does nothing with the token in the hand.
TEST(OmcSelectExit, ReadySaysWhatThisPlayerHasToDo)
{
  EXPECT_EQ(ReadyText("Ivy", false), "Ivy is ready · pick your fighter");
  EXPECT_EQ(ReadyText("Ivy", true), "Ivy is ready · press START");
  EXPECT_EQ(ReadyText("The other player", false), "The other player is ready · pick your fighter");
}

TEST(OmcSelectExit, FoundSaysWhichPlayerThisOneIs)
{
  EXPECT_EQ(FoundText("Ivy", 0), "Found Ivy · You are P1");
  EXPECT_EQ(FoundText("the other player", 1), "Found the other player · You are P2");
}

TEST(OmcSelectExit, WaitingHasNoCountdown)
{
  EXPECT_EQ(WaitingText("Ivy", false), "Waiting for Ivy to pick");
  EXPECT_EQ(WaitingText("The other player", true),
            "Waiting for the other player to pick · Esc or hold Z+Start to leave");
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
  // Out of a select it drives only port 0.
  for (int port = 1; port < 4; ++port)
    EXPECT_FALSE(Pad(port).has_value()) << port;
  EXPECT_FALSE(Pad(-1).has_value());
  EXPECT_FALSE(Pad(4).has_value());
  Stop();
  EXPECT_FALSE(Pad().has_value());
}

// w5x4g: after a 2v2 every machine sat on the results under "Finish this screen to start the
// match", P1 and P2 ready, P3 and P4 waiting for an A nobody could press: each machine drives only
// port 0 between matches. A group match's results wait on every port it played.
TEST(OmcSelectExit, AGroupMatchsResultsWaitOnEveryFighter)
{
  // OMC0 is a 1v1: its two, whatever its setup says.
  EXPECT_EQ(ResultsPorts(false, 0b0011), 0b0011);
  EXPECT_EQ(ResultsPorts(false, 0b1111), 0b0011);
  EXPECT_EQ(ResultsPorts(false, 0), 0b0011);
  // OMC1: the ports it played.
  EXPECT_EQ(ResultsPorts(true, 0b1111), 0b1111);  // a 2v2
  EXPECT_EQ(ResultsPorts(true, 0b0111), 0b0111);  // three
  EXPECT_EQ(ResultsPorts(true, 0b0011), 0b0011);  // a group 1v1
  EXPECT_EQ(ResultsPorts(true, 0b0101), 0b0101);  // ports 1 and 3
  // Port 0 is this machine's own controller between matches, so it is always one; only four.
  EXPECT_EQ(ResultsPorts(true, 0b1010), 0b1011);
  EXPECT_EQ(ResultsPorts(true, 0xF5), 0b0101);
}

// The way out presses those on the results only. Everywhere else, port 0 alone, as before: holding
// B on the next select, the unlock screens, the title.
TEST(OmcSelectExit, OnlyTheResultsArePressedForTheOtherPorts)
{
  for (const u8 results : {OWN_PORT, u8{0b0011}, u8{0b0101}, u8{0b1111}})
  {
    EXPECT_EQ(PressedPorts("scVsResult", results), results | OWN_PORT);
    for (const auto* scene : {"scSelctCharacter", "scSelStage", "scPrizeInfo", "scClearGetter",
                              "scTitle", "muMenuMain", "scMelee", ""})
    {
      EXPECT_EQ(PressedPorts(scene, results), OWN_PORT) << scene << " " << int{results};
    }
  }
  // An OMC0 pairing's way out confirms port 0 alone, byte for byte as before: its second seat
  // confirms port 1.
  EXPECT_EQ(Entry{}.results, OWN_PORT);
  EXPECT_EQ(PressedPorts("scVsResult", Entry{}.results), OWN_PORT);
}
