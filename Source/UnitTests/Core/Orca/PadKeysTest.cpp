// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <vector>

#include <gtest/gtest.h>

#include "Core/Orca/UX/PadKeys.h"
#include "Core/Orca/UX/TextEntry.h"

using Orca::UX::PadKeys;
namespace TE = Orca::UX::TextEntry;
using Keys = std::vector<TE::Key>;

namespace
{
GCPadStatus Pad(u16 buttons = 0, int stick_x = 0, int stick_y = 0)
{
  GCPadStatus pad;
  pad.button = buttons;
  pad.stickX = static_cast<u8>(GCPadStatus::MAIN_STICK_CENTER_X + stick_x);
  pad.stickY = static_cast<u8>(GCPadStatus::MAIN_STICK_CENTER_Y + stick_y);
  return pad;
}

using namespace std::chrono_literals;

// Reads of one pad, 16 ms apart.
struct Reads
{
  PadKeys keys;
  PadKeys::Clock::time_point now{1h};
  u16 Hidden(const GCPadStatus& pad, bool open)
  {
    now += 16ms;
    return keys.Next(pad, open, now).hidden;
  }
};

// A PadKeys whose screen has been open for one sample with nothing down.
PadKeys Open()
{
  PadKeys keys;
  keys.Next(Pad(), false);
  keys.Next(Pad(), true);
  return keys;
}
}  // namespace

TEST(OrcaPadKeys, NothingWhileNoScreenIsOpen)
{
  PadKeys keys;
  for (const u16 buttons : {u16(0), u16(PAD_BUTTON_B), u16(0), u16(PAD_BUTTON_A)})
  {
    const PadKeys::Step step = keys.Next(Pad(buttons), false);
    EXPECT_TRUE(step.keys.empty());
    EXPECT_EQ(step.hidden, 0);
  }
}

TEST(OrcaPadKeys, ButtonsBecomeTheScreensKeys)
{
  PadKeys keys = Open();
  EXPECT_EQ(keys.Next(Pad(PAD_BUTTON_B), true).keys, Keys{TE::Key::Escape});
  EXPECT_TRUE(keys.Next(Pad(PAD_BUTTON_B), true).keys.empty());  // held: once
  EXPECT_TRUE(keys.Next(Pad(), true).keys.empty());
  EXPECT_EQ(keys.Next(Pad(PAD_BUTTON_A), true).keys, Keys{TE::Key::Enter});
  EXPECT_EQ(keys.Next(Pad(PAD_BUTTON_UP), true).keys, Keys{TE::Key::Up});
  EXPECT_EQ(keys.Next(Pad(PAD_BUTTON_LEFT), true).keys, Keys{TE::Key::Left});
  EXPECT_EQ(keys.Next(Pad(PAD_BUTTON_DOWN), true).keys, Keys{TE::Key::Down});
  EXPECT_EQ(keys.Next(Pad(PAD_BUTTON_RIGHT), true).keys, Keys{TE::Key::Right});
  // Buttons the screen has no use for do nothing.
  EXPECT_TRUE(keys.Next(Pad(PAD_BUTTON_X | PAD_BUTTON_START), true).keys.empty());
}

TEST(OrcaPadKeys, ButtonsDownWhenItOpensWaitForARelease)
{
  PadKeys keys;
  keys.Next(Pad(PAD_BUTTON_A | PAD_BUTTON_B), false);
  // The A that opened the page, the B held through it: neither presses anything.
  EXPECT_TRUE(keys.Next(Pad(PAD_BUTTON_A | PAD_BUTTON_B), true).keys.empty());
  EXPECT_TRUE(keys.Next(Pad(PAD_BUTTON_B), true).keys.empty());
  EXPECT_TRUE(keys.Next(Pad(), true).keys.empty());
  EXPECT_EQ(keys.Next(Pad(PAD_BUTTON_B), true).keys, Keys{TE::Key::Escape});
}

TEST(OrcaPadKeys, AButtonPressedAsItOpensAlsoWaits)
{
  // The first sample after it opens only sets what counts as down, even after a gap in samples.
  PadKeys keys;
  EXPECT_TRUE(keys.Next(Pad(PAD_BUTTON_A), true).keys.empty());
  EXPECT_TRUE(keys.Next(Pad(PAD_BUTTON_A), true).keys.empty());
}

TEST(OrcaPadKeys, TheStickMovesOncePerPush)
{
  PadKeys keys = Open();
  EXPECT_TRUE(keys.Next(Pad(0, 0, PadKeys::STICK_ON - 1), true).keys.empty());
  EXPECT_EQ(keys.Next(Pad(0, 0, PadKeys::STICK_ON), true).keys, Keys{TE::Key::Up});
  EXPECT_TRUE(keys.Next(Pad(0, 0, 100), true).keys.empty());
  // Back a little, not to the centre: still the same push.
  EXPECT_TRUE(keys.Next(Pad(0, 0, PadKeys::STICK_OFF), true).keys.empty());
  EXPECT_TRUE(keys.Next(Pad(0, 0, PadKeys::STICK_ON), true).keys.empty());
  EXPECT_TRUE(keys.Next(Pad(0, 0, PadKeys::STICK_OFF - 1), true).keys.empty());
  EXPECT_EQ(keys.Next(Pad(0, 0, PadKeys::STICK_ON), true).keys, Keys{TE::Key::Up});
  EXPECT_TRUE(keys.Next(Pad(), true).keys.empty());
  EXPECT_EQ(keys.Next(Pad(0, 0, -PadKeys::STICK_ON), true).keys, Keys{TE::Key::Down});
  EXPECT_TRUE(keys.Next(Pad(), true).keys.empty());
  EXPECT_EQ(keys.Next(Pad(0, -PadKeys::STICK_ON, 0), true).keys, Keys{TE::Key::Left});
  EXPECT_TRUE(keys.Next(Pad(), true).keys.empty());
  EXPECT_EQ(keys.Next(Pad(0, PadKeys::STICK_ON, 0), true).keys, Keys{TE::Key::Right});
}

TEST(OrcaPadKeys, AStickPushedAsItOpensWaits)
{
  PadKeys keys;
  keys.Next(Pad(0, 0, 100), false);
  EXPECT_TRUE(keys.Next(Pad(0, 0, 100), true).keys.empty());
  EXPECT_TRUE(keys.Next(Pad(0, 0, 100), true).keys.empty());
  EXPECT_TRUE(keys.Next(Pad(), true).keys.empty());
  EXPECT_EQ(keys.Next(Pad(0, 0, 100), true).keys, Keys{TE::Key::Up});
}

TEST(OrcaPadKeys, TheButtonThatClosedItIsHiddenUntilLetGo)
{
  PadKeys keys = Open();
  EXPECT_EQ(keys.Next(Pad(PAD_BUTTON_B), true).keys, Keys{TE::Key::Escape});
  // The screen closed under the held B: the game must not see it as a fresh press.
  PadKeys::Step step = keys.Next(Pad(PAD_BUTTON_B), false);
  EXPECT_EQ(step.hidden, PAD_BUTTON_B);
  EXPECT_EQ(keys.Hidden(), PAD_BUTTON_B);
  // A button pressed after it closed is the game's.
  step = keys.Next(Pad(PAD_BUTTON_B | PAD_BUTTON_A), false);
  EXPECT_EQ(step.hidden, PAD_BUTTON_B);
  // Let go long enough: the next B is the game's.
  const auto let_go = PadKeys::Clock::now() + TE::LET_GO + 1ms;
  step = keys.Next(Pad(PAD_BUTTON_A), false, let_go);
  EXPECT_EQ(step.hidden, PAD_BUTTON_B);  // Up at this read for the first time.
  step = keys.Next(Pad(PAD_BUTTON_A), false, let_go + TE::LET_GO);
  EXPECT_EQ(step.hidden, 0);
  step = keys.Next(Pad(PAD_BUTTON_B), false, let_go + TE::LET_GO + 16ms);
  EXPECT_EQ(step.hidden, 0);
  EXPECT_TRUE(step.keys.empty());
}

// Every button and the stick, pressed on the screen or held since before it opened, with and without
// the empty pad the app's page sends every 100 ms.
TEST(OrcaPadKeys, WhateverIsDownAsItClosesIsHiddenUntilLetGo)
{
  std::vector<GCPadStatus> pads{Pad(0, 0, -100), Pad(0, 100, 0), Pad(0, 80, 80),
                                Pad(PAD_TRIGGER_Z | PAD_BUTTON_START)};
  for (u16 bit = 1; bit != 0; bit = static_cast<u16>(bit << 1))
  {
    if (bit & PadKeys::ALL_BUTTONS)
      pads.push_back(Pad(bit));
  }
  for (const GCPadStatus& held : pads)
  {
    for (const bool before : {false, true})
    {
      for (const bool empties : {false, true})
      {
        SCOPED_TRACE(testing::Message() << "buttons " << held.button << " stick " << int{held.stickX}
                                        << ' ' << int{held.stickY} << (before ? " before" : "")
                                        << (empties ? " empties" : ""));
        const u16 down = PadKeys::Down(held);
        ASSERT_NE(down, 0);
        Reads reads;
        EXPECT_EQ(reads.Hidden(before ? held : Pad(), false), 0);
        const auto hold = [&](bool open) {
          for (int i = 0; i < 60; ++i)
          {
            const u16 hidden = reads.Hidden(empties && i % 6 == 5 ? Pad() : held, open);
            EXPECT_EQ(hidden, open ? 0 : down) << "read " << i;
          }
        };
        hold(true);
        EXPECT_EQ(reads.keys.Hidden(), down);  // Before any read after the close.
        hold(false);
        for (int i = 0; i < 12; ++i)
          reads.Hidden(Pad(), false);
        EXPECT_EQ(reads.keys.Hidden(), 0);
        EXPECT_EQ(reads.Hidden(held, false), 0);
      }
    }
  }
}

TEST(OrcaPadKeys, APressLetGoOnTheScreenIsNotHidden)
{
  Reads reads;
  reads.Hidden(Pad(), true);
  reads.Hidden(Pad(PAD_BUTTON_A), true);
  for (int i = 0; i < 10; ++i)
    reads.Hidden(Pad(), true);
  // Let go on the screen, then pressed as it closes: that press is the game's.
  EXPECT_EQ(reads.Hidden(Pad(PAD_BUTTON_A), false), 0);
}

// The stick held as the screen closed is the game's again once it goes another way, however fast, but
// not while it is rolled there.
TEST(OrcaPadKeys, TheStickIsTheGamesOnceItIsPushedAnotherWay)
{
  Reads reads;
  reads.Hidden(Pad(), true);
  reads.Hidden(Pad(0, -100, 0), true);
  EXPECT_EQ(reads.Hidden(Pad(0, -100, 0), false), PadKeys::STICK);
  EXPECT_EQ(reads.Hidden(Pad(0, -70, 70), false), PadKeys::STICK);
  EXPECT_EQ(reads.Hidden(Pad(0, 0, 100), false), PadKeys::STICK);
  EXPECT_EQ(reads.Hidden(Pad(), false), PadKeys::STICK);
  EXPECT_EQ(reads.Hidden(Pad(0, 0, 100), false), PadKeys::STICK);
  EXPECT_EQ(reads.Hidden(Pad(0, 0, -100), false), 0);
  EXPECT_EQ(reads.Hidden(Pad(0, 0, 100), false), 0);
}

TEST(OrcaPadKeys, AnOpenScreenHidesNoSingleButton)
{
  PadKeys keys = Open();
  keys.Next(Pad(PAD_BUTTON_B), true);
  EXPECT_EQ(keys.Next(Pad(PAD_BUTTON_B), false).hidden, PAD_BUTTON_B);
  EXPECT_EQ(keys.Next(Pad(PAD_BUTTON_B), true).hidden, 0);  // The screen has the whole pad.
}

TEST(OrcaPadKeys, ThePadsKeysReachTheScreen)
{
  TE::SetCapturing(true);
  PadKeys keys;
  keys.Next(Pad(), TE::Capturing());
  for (const u16 buttons : {u16(PAD_BUTTON_DOWN), u16(0), u16(PAD_BUTTON_A), u16(0),
                            u16(PAD_BUTTON_B)})
  {
    for (const TE::Key key : keys.Next(Pad(buttons), TE::Capturing()).keys)
      TE::PressFromPad(key);
  }
  Keys drained;
  for (const TE::Event& event : TE::Drain())
    drained.push_back(event.key);
  EXPECT_EQ(drained, (Keys{TE::Key::Down, TE::Key::Enter, TE::Key::Escape}));
  TE::SetCapturing(false);
  // Closed: a press queues nothing.
  for (const TE::Key key : keys.Next(Pad(PAD_BUTTON_A), TE::Capturing()).keys)
    TE::Press(key, false);
  TE::SetCapturing(true);
  EXPECT_TRUE(TE::Drain().empty());
  TE::SetCapturing(false);
}

TEST(OrcaPadKeys, ReleasedOnlyOnceEveryButtonWasLetGo)
{
  // The screen opens with A held (mashing through the results), then A is pressed again with X
  // still down: neither press comes from a pad that let go of everything.
  PadKeys keys;
  keys.Next(Pad(), false);
  EXPECT_FALSE(keys.Next(Pad(PAD_BUTTON_A), true).released);
  EXPECT_FALSE(keys.Next(Pad(PAD_BUTTON_X), true).released);
  auto step = keys.Next(Pad(PAD_BUTTON_A | PAD_BUTTON_X), true);
  EXPECT_EQ(step.keys, Keys{TE::Key::Enter});
  EXPECT_FALSE(step.released);
  // Everything let go once: the next A press counts.
  EXPECT_TRUE(keys.Next(Pad(), true).released);
  step = keys.Next(Pad(PAD_BUTTON_A), true);
  EXPECT_EQ(step.keys, Keys{TE::Key::Enter});
  EXPECT_TRUE(step.released);
  // Reopening starts over.
  keys.Next(Pad(), false);
  EXPECT_FALSE(keys.Next(Pad(PAD_BUTTON_A), true).released);
}
