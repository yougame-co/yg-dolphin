// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

#include <gtest/gtest.h>

#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Omc/MenuCombo.h"
#include "Core/Omc/Picks.h"
#include "Core/Omc/SecondSeat.h"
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
  const auto after = Hold(combo, now, 0, 5);
  EXPECT_EQ(after.pressed, Z);  // the game looks for it a moment after Start
  EXPECT_FALSE(after.open);
  EXPECT_EQ(Hold(combo, now, 0, 30).pressed, 0);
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

namespace
{
using Omc::SelectPanel;
namespace Seat = Omc::SecondSeat;
constexpr u32 GRID_HOLDING = 7, GRID = 2;

SelectPanel InHand(float x, float y, u32 under = Seat::NO_CHARACTER)
{
  SelectPanel p;
  p.readable = p.hand = p.in_hand = true;
  p.kind = 1;
  p.character = under;
  p.hand_target = under == Seat::NO_CHARACTER ? 0 : GRID_HOLDING;
  p.hand_x = x;
  p.hand_y = y;
  return p;
}

SelectPanel Down(u32 character, u32 costume)
{
  SelectPanel p = InHand(1, 1, character);
  p.in_hand = false;
  p.hand_target = GRID;
  p.costume = costume;
  return p;
}

// The pads of `frames` frames with the seat as it is.
std::vector<GCPadStatus> Frames(const SelectPanel& seat, bool own_down,
                                const std::optional<Seat::Target>& target, Seat::State* state,
                                int frames)
{
  std::vector<GCPadStatus> pads;
  for (int i = 0; i < frames; ++i)
    pads.push_back(Seat::Step(seat, own_down, target, state));
  return pads;
}

bool Any(const std::vector<GCPadStatus>& pads, u16 button)
{
  return std::ranges::any_of(pads, [&](const GCPadStatus& p) { return (p.button & button) != 0; });
}

const Seat::Target PIKACHU{0x08, 2, -22.5f, 5.8f};
}  // namespace

TEST(OmcSecondSeat, JoinsTheSelect)
{
  Seat::State state;
  SelectPanel nobody;
  nobody.readable = true;
  EXPECT_TRUE(Any(Frames(nobody, false, std::nullopt, &state, 30), PAD_BUTTON_A));
}

TEST(OmcSecondSeat, WaitsForAPickThenStandsIn)
{
  Seat::State state;
  const SelectPanel over_pit = InHand(0, 0, 0x17);
  // Nothing from the other side and this player still picking: the token stays in the hand.
  EXPECT_FALSE(Any(Frames(over_pit, false, std::nullopt, &state, 200), PAD_BUTTON_A));
  // This player's token down: after a while, the stand-in goes down where the hand is.
  EXPECT_FALSE(Any(Frames(over_pit, true, std::nullopt, &state, Seat::STAND_IN_AFTER - 1),
                   PAD_BUTTON_A));
  EXPECT_TRUE(Any(Frames(over_pit, true, std::nullopt, &state, 30), PAD_BUTTON_A));
}

TEST(OmcSecondSeat, SteersToTheirSquare)
{
  Seat::State state;
  // The stick stays centred while the select settles, then leans toward the square: left and up.
  const auto pads = Frames(InHand(0, 0), false, PIKACHU, &state, 30);
  EXPECT_EQ(pads.front().stickX, GCPadStatus::MAIN_STICK_CENTER_X);
  EXPECT_LT(pads.back().stickX, GCPadStatus::MAIN_STICK_CENTER_X);
  EXPECT_GT(pads.back().stickY, GCPadStatus::MAIN_STICK_CENTER_Y);
  EXPECT_FALSE(Any(pads, PAD_BUTTON_A));
  // Over it and still, with this player's token down: A.
  EXPECT_TRUE(Any(Frames(InHand(-22.5f, 5.8f, 0x08), true, PIKACHU, &state, 8), PAD_BUTTON_A));
}

TEST(OmcSecondSeat, PreviewsTheirPickUntilThisPlayersTokenIsDown)
{
  Seat::State state;
  Frames(InHand(0, 0), false, PIKACHU, &state, 25);
  // Over their pick with this player still choosing: the token stays in the hand, the hand still.
  const auto held = Frames(InHand(-22.5f, 5.8f, 0x08), false, PIKACHU, &state, 120);
  EXPECT_FALSE(Any(held, PAD_BUTTON_A | PAD_BUTTON_B | PAD_BUTTON_X));
  EXPECT_TRUE(std::ranges::all_of(held, [](const GCPadStatus& p) {
    return p.stickX == GCPadStatus::MAIN_STICK_CENTER_X &&
           p.stickY == GCPadStatus::MAIN_STICK_CENTER_Y;
  }));
  EXPECT_TRUE(state.steering);
  // This player's token goes down: so does the seat's, on their pick.
  EXPECT_TRUE(Any(Frames(InHand(-22.5f, 5.8f, 0x08), true, PIKACHU, &state, 8), PAD_BUTTON_A));
}

TEST(OmcSecondSeat, TurnsTheCostumeThenStops)
{
  Seat::State state;
  Frames(InHand(0, 0), true, PIKACHU, &state, 25);
  EXPECT_TRUE(Any(Frames(Down(0x08, 0), true, PIKACHU, &state, 8), PAD_BUTTON_X));
  const auto shown = Frames(Down(0x08, 2), true, PIKACHU, &state, 60);
  EXPECT_FALSE(Any(shown, PAD_BUTTON_X | PAD_BUTTON_A | PAD_BUTTON_B));
  EXPECT_FALSE(state.steering);
}

TEST(OmcSecondSeat, ANewPickTakesTheTokenBackUp)
{
  Seat::State state;
  Frames(InHand(0, 0), false, PIKACHU, &state, 25);
  Frames(Down(0x08, 2), false, PIKACHU, &state, 10);
  const Seat::Target marth{0x11, 0, 10.0f, 8.0f};
  const auto pads = Frames(Down(0x08, 2), false, marth, &state, 30);
  EXPECT_TRUE(Any(pads, PAD_BUTTON_B));
  EXPECT_FALSE(Any(pads, PAD_BUTTON_A));
}

TEST(OmcSecondSeat, AStandInGivesWayToAPick)
{
  Seat::State state;
  Frames(Down(0x17, 0), true, std::nullopt, &state, 200);
  EXPECT_TRUE(Any(Frames(Down(0x17, 0), true, PIKACHU, &state, 30), PAD_BUTTON_B));
}

TEST(OmcPicks, APickDuringTheSelectIsNotReady)
{
  Omc::Picks live;
  live.character = 0x08;
  live.costume = 3;
  const Omc::Picks got = Omc::DecodePicks(Omc::EncodePicks(live, 1));
  EXPECT_FALSE(got.ready);
  EXPECT_EQ(got.character, 0x08);
  EXPECT_EQ(got.costume, 3);
  EXPECT_EQ(got.stage, Omc::NO_STAGE);
}
