// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>
#include <memory>

#include <gtest/gtest.h>

#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Omc/MenuCombo.h"
#include "Core/Omc/Picks.h"
#include "InputCommon/GCPadStatus.h"

namespace
{
void AddStart(omc_bpp0_setup& setup, const char* name, u32 value)
{
  omc_bpp0_value& v = setup.start[setup.n_start++];
  std::strcpy(v.name, name);
  v.value = value;
}
}  // namespace

TEST(OmcMatch, TaskOrderFromStartValues)
{
  const auto setup = std::make_unique<omc_bpp0_setup>();
  AddStart(*setup, "task_order.1.stage", 1);
  AddStart(*setup, "task_order.1.fighter", 0);
  AddStart(*setup, "task_order.1.fighter#2", 2);
  AddStart(*setup, "another_value", 7);
  // From another build: none of these may make the lists grow.
  AddStart(*setup, "task_order.4000000000.x", 0);
  AddStart(*setup, "task_order.9999.x", 0);
  AddStart(*setup, "task_order.x", 0);
  AddStart(*setup, "task_order.0.x", 0xFFFFFFFF);
  EXPECT_EQ(Omc::TaskOrderOf(*setup), (Omc::TaskOrder{{}, {"fighter", "stage", "fighter"}}));
}

TEST(OmcMatch, PicksRoundTrip)
{
  Omc::Picks picks;
  picks.ready = true;
  picks.character = 0x07;
  picks.costume = 34;
  picks.stage = 0x02;
  picks.layout[0] = 0x0A;
  const auto bytes = Omc::EncodePicks(picks, 1);
  EXPECT_EQ(bytes.size(), 21u);
  const Omc::Picks got = Omc::DecodePicks(bytes);
  EXPECT_TRUE(got.ready);
  EXPECT_EQ(got.character, picks.character);
  EXPECT_EQ(got.costume, picks.costume);
  EXPECT_EQ(got.stage, picks.stage);
  EXPECT_EQ(got.layout, picks.layout);
}

TEST(OmcMatch, BadPicksAreNotReady)
{
  Omc::Picks picks;
  picks.ready = true;
  picks.character = 0xF0;  // no such fighter
  EXPECT_FALSE(Omc::DecodePicks(Omc::EncodePicks(picks, 0)).ready);

  picks.character = 0x07;
  picks.stage = 0x7000;  // no such stage: the host's stage counts instead
  auto bytes = Omc::EncodePicks(picks, 0);
  EXPECT_EQ(Omc::DecodePicks(bytes).stage, Omc::NO_STAGE);
  bytes.pop_back();
  EXPECT_FALSE(Omc::DecodePicks(bytes).ready);
  EXPECT_FALSE(Omc::DecodePicks({}).ready);
}

TEST(OmcMatch, StageWithoutAPick)
{
  EXPECT_EQ(Omc::ChooseStage(0x02, 0x21), 0x02);
  EXPECT_EQ(Omc::ChooseStage(Omc::NO_STAGE, 0x21), 0x21);
  EXPECT_TRUE(Omc::ValidStage(Omc::ChooseStage(Omc::NO_STAGE, Omc::NO_STAGE)));
}

TEST(OmcMatch, SetupFollowsTheRules)
{
  std::array<Omc::Picks, 2> picks;
  picks[0].character = 0x07;
  picks[1].character = 0x10;
  const auto setup = Omc::BuildSetup(picks, 0x21);
  const auto check = [&](u8 ports) {
    return omc_bpp0_check(OMC_BPP0_1V1, setup.data(), setup.size(), nullptr, 0, ports);
  };
  EXPECT_EQ(check(1 << 0 | 1 << 1), 0);
  EXPECT_NE(check(1 << 0 | 1 << 2), 0);
}

TEST(OmcMatch, GamePad)
{
  GCPadStatus status{};
  status.isConnected = true;
  status.button = PAD_BUTTON_A | PAD_BUTTON_START;
  status.stickX = 255;
  status.stickY = 128;
  status.substickX = 128;
  status.substickY = 0;
  status.triggerLeft = 50;
  const auto pad = Omc::GamePad(status, Omc::DEFAULT_LAYOUT);
  EXPECT_EQ(pad[2] << 8 | pad[3], PAD_BUTTON_A | PAD_BUTTON_START);
  EXPECT_EQ(pad[0x30], 127);
  EXPECT_EQ(pad[0x31], 0);
  EXPECT_EQ(pad[0x33], 0x80);

  auto layout = Omc::DEFAULT_LAYOUT;
  layout[0] = 0;  // L attacks: a light press counts
  EXPECT_EQ(Omc::GamePad(status, layout)[3], PAD_TRIGGER_L);

  status.isConnected = false;
  EXPECT_EQ(Omc::GamePad(status, layout)[0x38], 0xFF);
}

namespace
{
constexpr u16 START = PAD_BUTTON_START, Z = PAD_TRIGGER_Z;

// The controller at `buttons` for `fields`, as a game at 60 fields a second reads it.
Omc::MenuCombo::Step Hold(Omc::MenuCombo& combo, u64& now, u16 buttons, int fields)
{
  Omc::MenuCombo::Step last;
  for (int i = 0; i < fields; ++i)
  {
    const bool open = last.open;
    last = combo.Next(buttons, now += 16'667);
    last.open |= open;
  }
  return last;
}
}  // namespace

TEST(OmcMenuCombo, ShortPressIsTheGames)
{
  Omc::MenuCombo combo;
  u64 now = 1'000'000;
  Hold(combo, now, 0, 10);
  EXPECT_EQ(Hold(combo, now, Z, 5).hidden, 0);
  EXPECT_EQ(Hold(combo, now, Z | START, 5).hidden, START);  // Z stays the game's
  EXPECT_EQ(Hold(combo, now, Z, 1).pressed, Z | START);
  const auto after = Hold(combo, now, Z, 5);
  EXPECT_EQ(after.pressed, 0);
  EXPECT_FALSE(after.open);
}

TEST(OmcMenuCombo, LongHoldOpensThePanelOnce)
{
  Omc::MenuCombo combo;
  u64 now = 1'000'000;
  Hold(combo, now, 0, 10);
  EXPECT_TRUE(Hold(combo, now, Z | START, 70).open);
  EXPECT_FALSE(Hold(combo, now, Z | START, 70).open);
  EXPECT_EQ(Hold(combo, now, START, 1).pressed, 0);  // and the game never sees that Start
  EXPECT_EQ(Hold(combo, now, START, 1).hidden, START);
}

TEST(OmcMenuCombo, StartFirstIsPressedOnce)
{
  Omc::MenuCombo combo;
  u64 now = 1'000'000;
  Hold(combo, now, 0, 10);
  EXPECT_EQ(Hold(combo, now, START, 3).hidden, 0);
  EXPECT_EQ(Hold(combo, now, Z | START, 3).hidden, Z | START);
  EXPECT_EQ(Hold(combo, now, Z, 1).pressed, 0);
}
