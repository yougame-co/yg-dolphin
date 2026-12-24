// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Common/Config/Config.h"
#include "Common/Config/Layer.h"
#include "Common/FileUtil.h"
#include "Core/Config/MainSettings.h"
#include "Core/HW/SI/SI_Device.h"
#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Hooks.h"
#include "Core/Omc/LeftText.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Omc/MenuCombo.h"
#include "Core/Omc/Picks.h"
#include "Core/Omc/QueueRules.h"
#include "Core/Omc/RankedInput.h"
#include "Core/Omc/StageWait.h"
#include "Core/Omc/SecondSeat.h"
#include "Core/Omc/SetMenu.h"
#include "Core/Orca/Bundle.h"
#include "Core/Orca/UX/PadKeys.h"
#include "InputCommon/GCPadStatus.h"

namespace
{
void AddStart(omc_bpp0_setup& setup, const char* name, u32 value)
{
  omc_bpp0_value& v = setup.start[setup.n_start++];
  std::strcpy(v.name, name);
  v.value = value;
}
void SetEnv(const char* name, const char* value)
{
#ifdef _WIN32
  _putenv_s(name, value);
#else
  if (*value)
    setenv(name, value, 1);
  else
    unsetenv(name);
#endif
}
// A Base layer holding nothing, as the app's settings would, for the tests that set one.
class EmptyBase final : public Config::ConfigLayerLoader
{
public:
  EmptyBase() : ConfigLayerLoader(Config::LayerType::Base) {}
  void Load(Config::Layer*) override {}
  void Save(Config::Layer*) override {}
};
}  // namespace

// A build declaring the pool starts with no OMC_* variable (ArmedByBuild), from the app or on its own: a
// port set to the GameCube adapter is read there too, and only then.
TEST(OmcLocalPad, BuildDeclaringThePoolReadsTheAdapter)
{
  for (const char* name : {"OMC_MENU", "OMC_HOST", "OMC_JOIN", "OMC_SECRET"})
    ASSERT_EQ(std::getenv(name), nullptr) << name;
  const std::string manifest = File::GetExeDirectory() + "/yougame-native.json";
  ASSERT_FALSE(File::Exists(manifest));
  const bool own_base = !Config::GetLayer(Config::LayerType::Base);
  if (own_base)
    Config::AddLayer(std::make_unique<EmptyBase>());
  const auto port = Config::GetInfoForSIDevice(0);
  const auto before = Config::GetBase(port);
  SetEnv("YOUGAME_STDIO", "1");
  Config::SetBase(port, SerialInterface::SIDEVICE_WIIU_ADAPTER);

  EXPECT_FALSE(Omc::WantsAdapter());  // no manifest: not armed
  // The pool named in the launch env arms it with no manifest to read (a sandboxed macOS launch).
  SetEnv("OMC_POOL", "omc-0:pplus");
  EXPECT_TRUE(Omc::WantsAdapter());
  SetEnv("OMC_POOL", "omc-0:other");
  EXPECT_TRUE(Omc::WantsAdapter());
  SetEnv("OMC_POOL", "omc-0:bad pool");
  EXPECT_FALSE(Omc::WantsAdapter());
  SetEnv("OMC_POOL", "");
  ASSERT_TRUE(File::WriteStringToFile(
      manifest, R"({"modes":[{"id":"unranked","pool":"omc-0:pplus"}]})"));
  EXPECT_TRUE(Omc::WantsAdapter());
  Config::SetBase(port, SerialInterface::SIDEVICE_GC_CONTROLLER);
  EXPECT_FALSE(Omc::WantsAdapter());  // armed, but the port is a standard controller
  Config::SetBase(port, SerialInterface::SIDEVICE_WIIU_ADAPTER);
  SetEnv("YOUGAME_STDIO", "");
  EXPECT_TRUE(Omc::WantsAdapter());  // started on its own: armed the same way
  SetEnv("OMC_REPLAY", "match.omr");
  EXPECT_FALSE(Omc::WantsAdapter());  // a replay reads no controller
  SetEnv("OMC_REPLAY", "");
  Orca::Mod::SetLocalPack("pack");
  EXPECT_FALSE(Omc::WantsAdapter());  // a local pack stays offline
  Orca::Mod::SetLocalPack("");
  File::Delete(manifest);
  EXPECT_FALSE(Omc::WantsAdapter());  // a plain Orca, which declares no pool, is not

  File::Delete(manifest);
  Config::SetBase(port, before);
  if (own_base)
    Config::RemoveLayer(Config::LayerType::Base);
}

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

TEST(OmcMatch, FountainHazardsAgreeAtSetupAndBarrier)
{
  std::array<Omc::Picks, 2> picks;
  picks[0].character = 0x07;
  picks[1].character = 0x10;
  for (const bool agreed : {false, true})
    for (const u16 stage : std::array<u16, 9>{1, 4, 9, 33, 46, 12, 31, 35, 45})
    {
      Omc::MatchRules rules;
      rules.stage_hazards = agreed;
      const auto setup = Omc::BuildSetup(picks, stage, rules);
      auto start = std::make_unique<omc_bpp0_setup>();
      ASSERT_EQ(omc_bpp0_setup_decode(start.get(), setup.data(), setup.size()), 0);
      const u8 want = agreed && stage == 31 ? 0 : 0x20;
      EXPECT_EQ(start->hazards_off, want);
      EXPECT_EQ(omc_bpp0_check(OMC_BPP0_1V1, setup.data(), setup.size(), nullptr, 0, 3), 0);
      start->hazards_off ^= 0x20;  // The host reads the game again before the barrier.
      Omc::ApplyRules(start.get(), rules);
      EXPECT_EQ(start->hazards_off, want);
      std::vector<u8> barrier(OMC_BPP0_MAX_SETUP);
      barrier.resize(omc_bpp0_setup_encode(start.get(), barrier.data(), barrier.size()));
      EXPECT_EQ(omc_bpp0_check(OMC_BPP0_1V1, barrier.data(), barrier.size(), setup.data(),
                               setup.size(), 3), 0);
    }
}

// A "1v1-friends" host plays its own 3 stocks, 5 minutes, items and hazards; 1v1 refuses that setup.
TEST(OmcMatch, FriendsSetupPlaysTheHostsRules)
{
  std::array<Omc::Picks, 2> picks;
  picks[0].character = 0x07;
  picks[1].character = 0x10;
  Omc::MatchRules rules;
  rules.friends = true;
  rules.rule[0x02] = 1;   // stock match
  rules.rule[0x04] = 3;   // stocks
  rules.rule[0x06] = 10;  // damage ratio 1.0
  rules.rule[0x08] = 5;   // minutes
  rules.items = 3;
  rules.hazards = 0;  // hazards on
  EXPECT_TRUE(Omc::RulesLeft(rules.rule, rules.items, rules.hazards).empty());
  const auto setup = Omc::BuildSetup(picks, 0x21, rules);
  const auto check = [&](const char* mode) {
    return omc_bpp0_check(mode, setup.data(), setup.size(), nullptr, 0, 1 << 0 | 1 << 1);
  };
  EXPECT_EQ(check(OMC_BPP0_FRIENDS), 0);
  EXPECT_NE(check(OMC_BPP0_1V1), 0);

  // Even when both HELLOs offered stage hazards, friends keep the host's setting.
  rules.stage_hazards = true;
  rules.hazards = 0x20;
  const auto fountain = Omc::BuildSetup(picks, 31, rules);
  auto decoded = std::make_unique<omc_bpp0_setup>();
  ASSERT_EQ(omc_bpp0_setup_decode(decoded.get(), fountain.data(), fountain.size()), 0);
  EXPECT_EQ(decoded->hazards_off, 0x20);
  Omc::ApplyRules(decoded.get(), rules);
  EXPECT_EQ(decoded->hazards_off, 0x20);
}

// Values a friends match can't play each get a line naming what it plays instead.
TEST(OmcMatch, FriendsRulesLeftNamesWhatItPlays)
{
  std::array<u8, 0x10> rule{};
  rule[0x02] = 1;
  rule[0x04] = 120;  // stocks out of range
  rule[0x06] = 10;
  rule[0x08] = 8;
  EXPECT_FALSE(Omc::RulesLeft(rule, 0, 0x20).empty());
  rule[0x04] = 4;
  EXPECT_TRUE(Omc::RulesLeft(rule, 0, 0x20).empty());
  EXPECT_FALSE(Omc::RulesLeft(rule, 9, 0x20).empty());  // item frequency out of range
}

TEST(OmcMatch, FixedSubstages)
{
  EXPECT_EQ(Omc::FixedSubstage(0x21), 6);
  EXPECT_EQ(Omc::FixedSubstage(0x13), 4);
  EXPECT_EQ(Omc::FixedSubstage(0x19), 1);
  EXPECT_EQ(Omc::FixedSubstage(0x01), 0);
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

TEST(OmcPlayOnline, OnlyAnArmedConfirmOnPlayOnlineFindsAMatch)
{
  using Omc::Hooks::FindOnPlayOnline;
  EXPECT_TRUE(FindOnPlayOnline(true, 2, 0x10));
  EXPECT_TRUE(FindOnPlayOnline(true, 2, 0x30));
  EXPECT_FALSE(FindOnPlayOnline(false, 2, 0x10));
  EXPECT_FALSE(FindOnPlayOnline(true, 2, 0));
  EXPECT_FALSE(FindOnPlayOnline(true, 2, 0x20));
  for (u16 cursor : {0, 1, 3, 4, 5})
    EXPECT_FALSE(FindOnPlayOnline(true, cursor, 0x10));
}

TEST(OmcMatch, OpponentGoneAfterRematchWithoutALinkNotification)
{
  using namespace Omc::QueueRules;
  const End played = After(10, true, Cause::GaveUp);
  // No peer_left yet. Either libomc's silence timeout or their LEAVE closes the session first.
  EXPECT_EQ(OnClose(true, Cause::GaveUp, played, true), FollowUp::OpponentLeft);
  EXPECT_EQ(Omc::LeftText("timeout", "The other player", false, false, true), "The other player left");
  EXPECT_EQ(OnClose(true, Cause::TheyLeft, played, true), FollowUp::OpponentLeft);
  EXPECT_EQ(Omc::LeftText("quit", "The other player", false, false, true), "The other player left");
  EXPECT_TRUE(played.receipt);
  EXPECT_FALSE(played.requeue);
}

TEST(OmcMatch, OnlyAPostMatchErrorOverridesResults)
{
  using namespace Omc::QueueRules;
  const End played = After(10, true, Cause::Quit);
  EXPECT_EQ(OnClose(true, Cause::GaveUp, played), FollowUp::OverResults);
  EXPECT_EQ(OnClose(true, Cause::Quit, played), FollowUp::AfterResults);
  EXPECT_EQ(OnClose(false, Cause::TheyLeft, played), FollowUp::AfterResults);
  EXPECT_EQ(OnClose(false, Cause::GaveUp, played), FollowUp::AfterResults);
  const End failed = After(0, true, Cause::GaveUp);
  EXPECT_EQ(OnClose(false, Cause::GaveUp, failed), FollowUp::Requeue);
}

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

TEST(OmcSecondSeat, BothSelectsUseTheHostsMatchOrder)
{
  const auto host = Seat::SelectPorts(true);
  const auto guest = Seat::SelectPorts(false);
  ASSERT_EQ(host.own, 0);
  ASSERT_EQ(guest.own, 1);
  ASSERT_EQ(host.other, guest.own);
  ASSERT_EQ(guest.other, host.own);

  // The guest sees the host's Mario on P1 and picks Pikachu on P2. The same panel supplies
  // the hover and the binding pick, even after the select's controller routing has ended.
  std::array<Omc::Picks, 2> panels;
  panels[0].character = 0x00;
  panels[1].character = 0x08;
  panels[1].costume = 2;
  const auto send = [&](u8 port, bool ready) {
    Omc::Picks pick = panels[port];
    pick.ready = ready;
    return Omc::DecodePicks(Omc::EncodePicks(pick, port));
  };
  EXPECT_EQ(send(guest.own, false).character, panels[1].character);
  const auto bytes = Omc::BuildSetup({send(host.own, true), send(guest.own, true)}, 0x01);
  auto setup = std::make_unique<omc_bpp0_setup>();
  ASSERT_EQ(omc_bpp0_setup_decode(setup.get(), bytes.data(), bytes.size()), 0);
  EXPECT_EQ(setup->ports[guest.other].character, panels[0].character);
  EXPECT_EQ(setup->ports[guest.own].character, panels[1].character);
  EXPECT_EQ(setup->ports[guest.own].costume, panels[1].costume);
}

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
  const GCPadStatus neutral{};
  EXPECT_EQ(pads.front().stickX, neutral.stickX);
  EXPECT_LT(pads.back().stickX, neutral.stickX);
  EXPECT_GT(pads.back().stickY, neutral.stickY);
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

namespace
{
// A 1v1's character select as the game plays it: two hands, two tokens, one costume of a fighter
// given out once. It outlives pairings, as the game's does.
struct ToySelect
{
  static constexpr u32 COSTUMES = 16;
  std::array<SelectPanel, 2> panels{InHand(-2, -18), InHand(-2, -18)};
  std::array<u16, 2> held{};

  bool IsDown(int port) const { return !panels[port].in_hand; }
  bool Taken(int port, u32 slot, u32 costume) const
  {
    const SelectPanel& other = panels[1 - port];
    return IsDown(1 - port) && other.character == slot && other.costume == costume;
  }
  void Put(int port, u32 slot, u32 costume) { panels[port] = Down(slot, costume); }
  void Play(int port, const GCPadStatus& pad)
  {
    SelectPanel& p = panels[port];
    const u16 pressed = pad.button & ~std::exchange(held[port], pad.button);
    if (IsDown(port))
    {
      if (pressed & PAD_BUTTON_B)
        p = InHand(-2, -18);
      else if (pressed & PAD_BUTTON_X)
        Costume(port, p.costume + 1);
      return;
    }
    p.hand_x += (pad.stickX - GCPadStatus::MAIN_STICK_CENTER_X) / 127.0f * 0.6f;
    p.hand_y += (pad.stickY - GCPadStatus::MAIN_STICK_CENTER_Y) / 127.0f * 0.6f;
    p.character = Seat::NO_CHARACTER;
    for (const u32 slot : {0x08u, 0x0bu, 0x11u, 0x17u})
    {
      const auto at = Seat::SquarePlace(slot).value();
      if (std::abs(p.hand_x - at.first) < 1.5f && std::abs(p.hand_y - at.second) < 1.4f)
        p.character = slot;
    }
    p.hand_target = p.character == Seat::NO_CHARACTER ? 0 : GRID_HOLDING;
    if ((pressed & PAD_BUTTON_A) && p.character != Seat::NO_CHARACTER)
    {
      p.in_hand = false;
      p.hand_target = GRID;
      Costume(port, 0);
    }
  }

private:
  void Costume(int port, u32 from)
  {
    SelectPanel& p = panels[port];
    for (p.costume = from % COSTUMES; Taken(port, p.character, p.costume);)
      p.costume = (p.costume + 1) % COSTUMES;
  }
};

GCPadStatus Pressing(u16 buttons)
{
  GCPadStatus pad;
  pad.button = buttons;
  return pad;
}

// One player's machine through its pairings: `own` their port, 1 - own the last or next opponent's.
struct Pairings
{
  ToySelect select;
  Seat::OwnPick pick;
  u16 seen = 0;        // every button the game read on the player's port
  bool false_start = false;  // START reached the game while the token down wasn't the player's

  // `frames` frames on `own`, with the player's controller held as `player`.
  void Play(int own, int frames, const GCPadStatus& player = {},
            const std::optional<Seat::Target>& theirs = std::nullopt)
  {
    for (int i = 0; i < frames; ++i)
    {
      const auto chosen = pick.Back();
      pick.Frame(static_cast<u8>(own), select.panels[own], select.panels[1 - own], theirs,
                 chosen ? Seat::SquarePlace(chosen->slot) : std::nullopt);
      pick.Input(player);
      const GCPadStatus pad = pick.Pad(player);
      seen |= pad.button;
      false_start |= (pad.button & PAD_BUTTON_START) && select.IsDown(own) && pick.Restoring() &&
                     (!chosen || select.panels[own].character != chosen->slot ||
                      select.panels[own].costume != chosen->costume);
      select.Play(own, pad);
      select.Play(1 - own, Pressing(pick.SeatBlocks() && i % 4 == 0 ? PAD_BUTTON_B : 0));
    }
  }
  // The player puts their token down there, a costume along, and plays on a little.
  void Choose(int own, u32 slot, u32 costume)
  {
    Play(own, 30);
    pick.Input(Pressing(PAD_BUTTON_A));
    select.Put(own, slot, costume);
    Play(own, 5);
  }
  // Another opponent; the game keeps its tokens.
  void NextPairing()
  {
    pick.Arm();
    seen = 0;
  }
};

constexpr u32 OWN = 0x08, OWN_COSTUME = 3, OTHER = 0x0b, OTHER_COSTUME = 14;

// `times` times a token goes up and another fighter's comes down with the player's controller at
// rest. It is never their pick, and their own goes back down.
void LandUntouched(Pairings& game, int port, int times)
{
  for (int i = 0; i < times; ++i)
  {
    SCOPED_TRACE(testing::Message() << "landing " << i + 1 << " on P" << port + 1);
    game.select.panels[port] = InHand(-2, -18);
    game.Play(port, 30);
    game.select.Put(port, 0x11, 1);
    game.Play(port, 1);
    EXPECT_EQ(game.pick.Chosen(), (Seat::Choice{OWN, OWN_COSTUME}));
    EXPECT_TRUE(game.pick.Wrong());
    game.Play(port, 400);
    EXPECT_FALSE(game.pick.Restoring());
    EXPECT_EQ(game.pick.Chosen(), (Seat::Choice{OWN, OWN_COSTUME}));
    EXPECT_TRUE(Seat::MatchesPick(game.select.panels[port], {OWN, OWN_COSTUME}));
  }
}

// The player chose on `first`, the opponent on the other port, and the next pairing swaps them.
void SwapSeats(int first)
{
  SCOPED_TRACE(first == 0 ? "P1 to P2" : "P2 to P1");
  const int now = 1 - first;
  Pairings game;
  game.Choose(first, OWN, OWN_COSTUME);
  game.select.Put(now, OTHER, OTHER_COSTUME);
  game.Play(first, 5);
  game.NextPairing();
  // START, again and again, from the select's first frame: never into a match as the opponent's.
  for (int i = 0; i < 100 && game.pick.Restoring(); ++i)
  {
    game.Play(now, 3, Pressing(PAD_BUTTON_START));
    game.Play(now, 3);
  }
  EXPECT_FALSE(game.pick.Restoring());
  EXPECT_FALSE(game.false_start);
  EXPECT_TRUE(game.select.IsDown(now));
  EXPECT_EQ(game.select.panels[now].character, OWN);
  // Their own costume too, which the port they left still showed.
  EXPECT_EQ(game.select.panels[now].costume, OWN_COSTUME);
  // From here START is the game's again.
  game.seen = 0;
  game.Play(now, 1, Pressing(PAD_BUTTON_START));
  EXPECT_EQ(game.seen, PAD_BUTTON_START);
}
}  // namespace

TEST(OmcSetMenu, OnlyOurFighterTurnCanLockAndTheClockUsesTheSameButton)
{
  Omc::RankedInput input;
  Omc::SetTurn turn;
  turn.kind = Omc::SetTurn::Kind::Fighter;
  const auto start = Pressing(PAD_BUTTON_START);
  input.Frame(turn, true, false, true, true, false);
  EXPECT_EQ(input.Pad(Pressing(PAD_BUTTON_B | PAD_BUTTON_START)).button, 0);
  turn.mine = true;
  input.Frame(turn, true, false, true, true, false);
  EXPECT_EQ(input.Pad(start).button, 0);  // Held through the other player's turn.
  input.Pad({});
  input.Frame(turn, true, false, false, true, false);
  EXPECT_EQ(input.Pad(start).button, 0);
  input.Pad({});
  input.Frame(turn, true, false, true, true, false);
  EXPECT_EQ(input.Pad(start).button, PAD_BUTTON_START);
  turn.auto_lock = true;
  input.Frame(turn, true, false, true, true, false);
  EXPECT_EQ(input.Pad({}).button, PAD_BUTTON_START);
}

TEST(OmcSetMenu, RankedClockCannotClaimAnUnstoredFighter)
{
  for (const int port : {0, 1})
  {
    Pairings game;
    game.select.Put(port, OWN, OWN_COSTUME);
    game.Play(port, 60);
    ASSERT_TRUE(game.pick.Wrong());
    ASSERT_FALSE(game.pick.Chosen());
    Omc::RankedInput ranked;
    Omc::SetTurn turn;
    turn.kind = Omc::SetTurn::Kind::Fighter;
    turn.mine = turn.auto_lock = true;
    ranked.Frame(turn, true, false, true, true, false);
    game.pick.Input({});  // The physical pad, before the Ranked override.
    const auto automatic = ranked.Pad({});
    ASSERT_EQ(automatic.button, PAD_BUTTON_START);
    EXPECT_EQ(game.pick.Pad(automatic).button, 0);
    EXPECT_FALSE(game.pick.Chosen());
    EXPECT_TRUE(game.pick.Wrong());
    game.pick.Input(Pressing(PAD_BUTTON_START));
    EXPECT_EQ(game.pick.Chosen(), (Seat::Choice{OWN, OWN_COSTUME}));
  }
}

TEST(OmcSetMenu, AfterLockEvenBackIsBlockedUntilOnlyConfirmPasses)
{
  Omc::RankedInput input;
  Omc::SetTurn turn;
  const auto pad = Pressing(PAD_BUTTON_B | PAD_BUTTON_A | PAD_BUTTON_START);
  using Kind = Omc::SetTurn::Kind;
  for (const auto kind : {Kind::Fighter, Kind::Strike, Kind::Ban, Kind::Pick, Kind::Disconnected})
  {
    turn.kind = kind;
    input.Frame(turn, false, true, false, false, true);
    EXPECT_EQ(input.Pad(pad).button, 0);
  }
  turn.kind = Kind::Done;
  turn.stage = 31;
  input.Frame(turn, false, true, false, false, true);
  EXPECT_EQ(input.Pad(pad).button, PAD_BUTTON_A);
  input.Frame({}, false, true, false, false, true);
  EXPECT_EQ(input.Pad(pad).button, PAD_BUTTON_A);
  input.Frame({}, false, false, false, false, false);
  EXPECT_EQ(input.Pad(pad).button, pad.button);  // Gameplay is outside the menu gate.
}

TEST(OmcSetMenu, RankedDoneMovesInwardEvenAfterSetupClearsTheTurn)
{
  Omc::RankedInput input;
  Omc::SetTurn turn;
  turn.kind = Omc::SetTurn::Kind::Done;
  turn.stage = 31;
  const auto held = Pressing(PAD_BUTTON_B | PAD_BUTTON_A);
  input.Frame(turn, false, true, false, false, false, Omc::StageCursor{-31, 20});
  EXPECT_GT(input.Pad(held).stickX, 128);
  EXPECT_LT(input.Pad(held).stickY, 128);
  EXPECT_EQ(input.Pad(held).button, 0);
  input.Frame({}, false, true, false, false, false, Omc::StageCursor{10, -21});
  EXPECT_LT(input.Pad(held).stickX, 128);
  EXPECT_GT(input.Pad(held).stickY, 128);
  EXPECT_EQ(input.Pad(held).button, 0);
  input.Frame({}, false, true, false, false, true);
  EXPECT_EQ(input.Pad(held).button, PAD_BUTTON_A);
}

TEST(OmcSetMenu, StageTimeoutAndGuestSetupCloseFromEdgesGapsAndPageButton)
{
  namespace C = Orca::UX::StageCursors;
  constexpr Omc::StageCursor starts[] = {
      {-31, 0}, {31, 0}, {0, -23.5f}, {0, 20.5f}, {-31, 20.5f}, {31, -23.5f},
      {-7.5f, -6},  // between columns
      {10, -21},    // page button on the multi-page layout
  };
  for (const bool setup : {false, true})
  {
    for (auto cursor : starts)
    {
      SCOPED_TRACE(testing::Message() << setup << " at " << cursor.x << ", " << cursor.y);
      Omc::StageWait wait;
      wait.Proposal(true, 0);
      wait.Proposal(false, 0);
      bool pressed = false;
      for (int i = 0; i < 150 && !pressed; ++i)
      {
        const int x = static_cast<int>(cursor.x * 16), y = static_cast<int>(cursor.y * 16);
        const bool tile = C::Hovered(C::PPlusLayout(), 0, x, y) >= 0;
        const auto step = wait.Frame(true, !setup, setup, tile, Omc::STAGE_PICK_US, cursor);
        ASSERT_TRUE(step.pad);
        pressed = (step.pad->button & PAD_BUTTON_A) != 0;
        EXPECT_FALSE(pressed && !tile);
        cursor.x += static_cast<float>((step.pad->stickX > 128) - (step.pad->stickX < 128));
        cursor.y += static_cast<float>((step.pad->stickY > 128) - (step.pad->stickY < 128));
      }
      EXPECT_TRUE(pressed);
      EXPECT_EQ(wait.Stage().has_value(), !setup);
    }
  }
}

namespace
{
// Native bounds, speed and tile rectangles from StageCursors. Model a menu that initially
// ignores movement, then discards the first four fresh presses. A held A is only one press.
int ConfirmStageFrom(Omc::StageCursor cursor, bool empty_page, bool readable)
{
  namespace C = Orca::UX::StageCursors;
  Omc::StageClose close;
  bool held = false;
  int ignored = 4;
  for (int frame = 0; frame < 1800; ++frame)
  {
    const int x = static_cast<int>(cursor.x * 16), y = static_cast<int>(cursor.y * 16);
    const bool tile = !empty_page && C::Hovered(C::PPlusLayout(), 0, x, y) >= 0;
    cursor.page_button = empty_page && cursor.x >= 5 && cursor.x <= 15 &&
                         cursor.y >= -22.5f && cursor.y <= -19;
    const auto pad = close.Press(tile, readable ? std::optional(cursor) : std::nullopt);
    const bool press = (pad.button & PAD_BUTTON_A) != 0;
    if (press && !held)
    {
      if (cursor.page_button)
      {
        if (frame < 700)
          return -1;
        empty_page = false;
      }
      else if (!tile)
        return -1;
      else if (ignored-- == 0)
        return frame;
    }
    held = press;
    if (frame < 90)
      continue;
    const float speed = (pad.stickX != 128 && pad.stickY != 128) ? 1.13f : 1.6f;
    const auto motion = [speed](u8 axis) {
      return static_cast<float>(static_cast<int>(axis) - 128) * speed / 128;
    };
    cursor.x = std::clamp(cursor.x + motion(pad.stickX), -31.f, 31.f);
    cursor.y = std::clamp(cursor.y + motion(pad.stickY), -23.5f, 20.5f);
  }
  return -1;
}
}  // namespace

TEST(OmcSetMenu, StageConfirmationFromEveryHalfUnitAfterIgnoredPresses)
{
  // 125 columns by 89 rows, including both extremes. 30 s is well inside even the
  // guest's 90 s READY-to-ACCEPT limit. A miss or a press on the wrong item returns -1.
  for (int x = -62; x <= 62; ++x)
  {
    for (int y = -47; y <= 41; ++y)
    {
      const Omc::StageCursor cursor{static_cast<float>(x) / 2, static_cast<float>(y) / 2};
      ASSERT_GE(ConfirmStageFrom(cursor, false, true), 0) << x << "/2, " << y << "/2";
    }
  }
  EXPECT_GE(ConfirmStageFrom({31, 20.5f}, false, false), 0);
}

TEST(OmcSetMenu, EmptyStagePageTurnsOnlyAfterFourCompleteSweeps)
{
  EXPECT_GE(ConfirmStageFrom({10, -21}, true, true), 0);
  EXPECT_GE(ConfirmStageFrom({-31, 20.5f}, true, true), 0);
}

TEST(OmcSetMenu, StageTimeCountsFromTheFirstPickAndKeepsALateOwnStage)
{
  constexpr u64 S = 1'000'000;
  Omc::StageWait wait;
  EXPECT_FALSE(wait.Frame(true, true, false, true, 5 * S).seconds);  // No pick yet.
  wait.Proposal(false, 10 * S);
  wait.Proposal(true, 30 * S);
  wait.Proposal(true, 50 * S);
  EXPECT_FALSE(wait.Frame(true, false, false, true, 31 * S).seconds);  // They still choose.
  EXPECT_EQ(wait.Frame(true, true, false, true, 31 * S).seconds, std::optional<u32>(24));
  EXPECT_EQ(wait.Frame(true, true, false, true, 55 * S - 1).seconds, std::optional<u32>(1));
  // The player pressed A just before: the screen is on its way out and gets no more input.
  for (int i = 0; i < 40; ++i)
  {
    const auto step = wait.Frame(true, true, false, true, 55 * S);
    ASSERT_TRUE(step.pad);
    EXPECT_EQ(step.pad->button, 0);
  }
  EXPECT_FALSE(wait.Frame(false, true, false, false, 56 * S).pad);
  EXPECT_FALSE(wait.Stage());
  wait.Reset();
  EXPECT_FALSE(wait.Frame(true, true, false, true, 99 * S).pad);  // The next match starts anew.
  // Ours first, theirs 50 s later: 15 s are left for the stage.
  wait.Proposal(true, 100 * S);
  wait.Proposal(false, 150 * S);
  EXPECT_EQ(wait.Frame(true, true, false, true, 150 * S).seconds, std::optional<u32>(15));
  EXPECT_EQ(wait.Frame(true, true, false, true, 165 * S - 1).seconds, std::optional<u32>(1));
  EXPECT_FALSE(wait.Stage(2));  // Theirs never replaces one the player chose in time.
  for (u32 i = 0; i <= Omc::StageWait::SETTLE_FRAMES; ++i)
    EXPECT_TRUE(wait.Frame(true, true, false, true, 165 * S).pad);
  ASSERT_TRUE(wait.Stage());
  EXPECT_NE(*wait.Stage(), 2);  // Not one of the nine.
  EXPECT_EQ(wait.Stage(2), std::optional<u16>(2));
}

TEST(OmcSetMenu, UsesTheNineSetStagesAndSkipsStruckOrDisallowedTiles)
{
  Omc::SetTurn turn;
  turn.kind = Omc::SetTurn::Kind::Pick;
  turn.mine = true;
  turn.allowed = (1 << 1) | (1 << 6);
  turn.struck = 1 << 1;
  Omc::JoinPanel::SetMenu menu;
  menu.Reset(turn);
  EXPECT_EQ(menu.cursor, 6);
  EXPECT_EQ(turn.stages[menu.cursor], 31);
  EXPECT_EQ(Omc::JoinPanel::StageLabel(31), "Fountain of Dreams");
  EXPECT_TRUE(Omc::JoinPanel::StageLabel(6).empty());
  for (const u8 stage : turn.stages)
    EXPECT_FALSE(Omc::JoinPanel::StageLabel(stage).empty());
  turn.mine = false;
  EXPECT_FALSE(menu.Available(turn, 6));
}

TEST(OmcOwnPick, SearchTokenIsRestoredAndVerifiedOnEitherPort)
{
  constexpr Seat::Choice pick{OWN, OWN_COSTUME};
  for (int port : {0, 1})
  {
    Pairings game;
    game.Choose(0, OTHER, OTHER_COSTUME);
    game.select.panels[0] = InHand(-2, -18);
    game.pick.Restore(pick);
    game.Play(port, 300);
    EXPECT_FALSE(game.pick.Restoring());
    EXPECT_TRUE(Seat::MatchesPick(game.select.panels[port], pick));
  }
  EXPECT_FALSE(Seat::MatchesPick(InHand(0, 0, OWN), pick));
  EXPECT_FALSE(Seat::MatchesPick(Down(OWN, 1), pick));
  EXPECT_FALSE(Seat::MatchesPick(Down(OTHER, OWN_COSTUME), pick));
  EXPECT_FALSE(Seat::MatchesPick({}, pick));
}

TEST(OmcOwnPick, FromP1ToP2APlayerKeepsTheirOwnFighter)
{
  SwapSeats(0);
}

TEST(OmcOwnPick, FromP2ToP1APlayerKeepsTheirOwnFighter)
{
  SwapSeats(1);
}

// A player who chose nothing yet starts with the token in the hand, never as the last opponent.
TEST(OmcOwnPick, WithNoPickOfTheirOwnThePortStartsEmpty)
{
  Pairings game;
  game.Play(0, 40);
  game.select.Put(1, OTHER, OTHER_COSTUME);
  game.Play(0, 40);
  game.NextPairing();
  game.Play(1, 60, Pressing(PAD_BUTTON_START));
  EXPECT_FALSE(game.false_start);
  EXPECT_FALSE(game.pick.Restoring());
  EXPECT_FALSE(game.select.IsDown(1));
  EXPECT_FALSE(game.pick.Chosen());
  // Nothing moves the hand, and what they then choose is theirs.
  EXPECT_EQ(game.select.panels[1].hand_x, -2.0f);
  game.Choose(1, OWN, OWN_COSTUME);
  EXPECT_EQ(game.pick.Chosen(), (Seat::Choice{OWN, OWN_COSTUME}));
}

TEST(OmcOwnPick, ThePlayersFirstInputWins)
{
  Pairings game;
  game.Choose(0, OWN, OWN_COSTUME);
  game.select.Put(1, OTHER, OTHER_COSTUME);
  game.NextPairing();
  // Until the hand is under way, the opponent's token back in it.
  for (int i = 0; i < 100 && (game.select.IsDown(1) || game.select.panels[1].hand_y < -10); ++i)
    game.Play(1, 1);
  ASSERT_TRUE(game.pick.Restoring());
  ASSERT_FALSE(game.select.IsDown(1));
  GCPadStatus right;
  right.stickX = 0xFF;
  // The same read already gives the player's stick, and nothing steers after it.
  EXPECT_EQ(game.pick.Pad(right).stickX, right.stickX);
  EXPECT_EQ(game.pick.Pad(right).stickY, right.stickY);
  game.Play(1, 2);
  EXPECT_FALSE(game.pick.Restoring());
  const float x = game.select.panels[1].hand_x;
  game.seen = 0;
  game.Play(1, 60);
  EXPECT_EQ(game.select.panels[1].hand_x, x);
  EXPECT_EQ(game.seen, 0);
  EXPECT_FALSE(game.select.IsDown(1));
}

TEST(OmcOwnPick, AnInputDuringTheLiftStillEmptiesThePort)
{
  Pairings game;
  game.Choose(0, OWN, OWN_COSTUME);
  game.select.Put(1, OTHER, OTHER_COSTUME);
  game.NextPairing();
  GCPadStatus right;
  right.stickX = 0xFF;
  right.button = PAD_BUTTON_START;
  game.Play(1, 60, right);
  EXPECT_FALSE(game.false_start);
  EXPECT_FALSE(game.pick.Restoring());
  EXPECT_FALSE(game.select.IsDown(1));
  EXPECT_GT(game.select.panels[1].hand_x, 5);
}

TEST(OmcOwnPick, TheSameSeatIsLeftAlone)
{
  for (const int port : {0, 1})
  {
    Pairings game;
    game.Choose(port, OWN, OWN_COSTUME);
    game.select.Put(1 - port, OTHER, OTHER_COSTUME);
    game.NextPairing();
    // START is the player's from the first frame, and nothing else is pressed for them.
    game.Play(port, 1, Pressing(PAD_BUTTON_START));
    EXPECT_EQ(game.seen, PAD_BUTTON_START);
    game.Play(port, 60);
    EXPECT_EQ(game.seen, PAD_BUTTON_START);
    EXPECT_FALSE(game.pick.Restoring());
    EXPECT_EQ(game.select.panels[port].character, OWN);
    EXPECT_EQ(game.select.panels[port].costume, OWN_COSTUME);
    // The opponent's port is theirs.
    EXPECT_EQ(game.select.panels[1 - port].character, OTHER);
  }
}

// This opponent plays the same fighter in the same costume: the game gives this player another, and
// nobody turns through all of them for it.
TEST(OmcOwnPick, ACostumeTheOpponentHasIsNotFoughtFor)
{
  Pairings game;
  game.Choose(0, OWN, OWN_COSTUME);
  game.select.Put(1, OTHER, OTHER_COSTUME);
  game.NextPairing();
  const auto at = Seat::SquarePlace(OWN).value();
  const Seat::Target theirs{OWN, OWN_COSTUME, at.first, at.second};
  game.Play(1, 250, {}, theirs);
  EXPECT_FALSE(game.pick.Restoring());
  EXPECT_TRUE(game.select.IsDown(1));
  EXPECT_EQ(game.select.panels[1].character, OWN);
  EXPECT_EQ(game.seen & PAD_BUTTON_X, 0);
  // It is not a choice of theirs: the next opponent meets the costume they chose.
  EXPECT_EQ(game.pick.Chosen(), (Seat::Choice{OWN, OWN_COSTUME}));
}

// What the player turns their costume to is what they keep.
TEST(OmcOwnPick, ATurnedCostumeIsKept)
{
  Pairings game;
  game.Choose(0, OWN, OWN_COSTUME);
  game.pick.Input(Pressing(PAD_BUTTON_X));
  game.select.Put(0, OWN, OWN_COSTUME + 1);
  game.Play(0, 1);
  EXPECT_EQ(game.pick.Chosen(), (Seat::Choice{OWN, OWN_COSTUME + 1}));
  // One the game gave out is not.
  game.Play(0, 60);
  game.select.Put(0, OWN, OWN_COSTUME + 5);
  game.Play(0, 30, Pressing(PAD_BUTTON_START));
  EXPECT_EQ(game.pick.Chosen(), (Seat::Choice{OWN, OWN_COSTUME + 1}));
  EXPECT_FALSE(game.pick.Wrong());
  EXPECT_EQ(game.seen & PAD_BUTTON_START, PAD_BUTTON_START);
}

// Orca's own presses and the select closing move tokens too: r162 played the last opponent's
// fighter because one of those was taken for the player's pick.
TEST(OmcOwnPick, ATokenThatMovesWithoutThePlayersPressIsNeverStored)
{
  for (const int port : {0, 1})
  {
    Pairings game;
    game.Choose(port, OWN, OWN_COSTUME);
    game.Play(port, 90);
    game.select.panels[port] = InHand(-2, -18);
    game.Play(port, 30);
    game.select.Put(port, OTHER, OTHER_COSTUME);
    game.Play(port, 1);
    EXPECT_EQ(game.pick.Chosen(), (Seat::Choice{OWN, OWN_COSTUME}));
    // Nor does START go in with it: the own pick goes back down first.
    EXPECT_TRUE(game.pick.Wrong());
    game.seen = 0;
    for (int i = 0; i < 100 && game.pick.Wrong(); ++i)
    {
      game.Play(port, 3, Pressing(PAD_BUTTON_START));
      game.Play(port, 3);
    }
    EXPECT_FALSE(game.false_start);
    game.Play(port, 300);
    EXPECT_FALSE(game.pick.Restoring());
    EXPECT_TRUE(Seat::MatchesPick(game.select.panels[port], {OWN, OWN_COSTUME}));
    // However often, and just the same on the other port, where the next pairing seats them.
    LandUntouched(game, port, 6);
    game.select.Put(1 - port, OTHER, OTHER_COSTUME);
    game.NextPairing();
    game.Play(1 - port, 400);
    LandUntouched(game, 1 - port, 6);
  }
}

// Should an A ever go unseen, the second token the player moved there themselves is their pick.
// Their stick or a button must have moved while it was in the hand; START moves no token.
TEST(OmcOwnPick, ASecondTryNeedsThePlayersOwnMovement)
{
  GCPadStatus stick, nudge;
  stick.stickX = 255;
  nudge.stickY =
      static_cast<u8>(GCPadStatus::MAIN_STICK_CENTER_Y + Orca::UX::PadKeys::STICK_OFF - 1);
  struct Case
  {
    const char* name;
    GCPadStatus down, in_hand;  // the controller while the token lies there, and in the hand
    bool counts;
  };
  const Case cases[] = {
      {"stick", {}, stick, true},
      {"button", {}, Pressing(PAD_BUTTON_Y), true},
      {"at rest", {}, {}, false},
      {"stick near the centre", {}, nudge, false},
      {"START", {}, Pressing(PAD_BUTTON_START), false},
      {"stick before it went up", stick, {}, false},
  };
  constexpr Seat::Choice NEW{0x11, 1};
  for (const Case& c : cases)
  {
    for (const int port : {0, 1})
    {
      SCOPED_TRACE(testing::Message() << c.name << " on P" << port + 1);
      Pairings game;
      game.Choose(port, OWN, OWN_COSTUME);
      const auto land = [&] {
        game.Play(port, 90, c.down);
        game.select.panels[port] = InHand(-2, -18);
        game.Play(port, 30, c.in_hand);
        game.select.Put(port, NEW.slot, NEW.costume);
        game.Play(port, 1);
      };
      land();
      EXPECT_EQ(game.pick.Chosen(), (Seat::Choice{OWN, OWN_COSTUME}));
      EXPECT_TRUE(game.pick.Wrong());
      game.Play(port, 400);
      EXPECT_FALSE(game.pick.Restoring());
      land();
      EXPECT_EQ(game.pick.Chosen(), c.counts ? NEW : (Seat::Choice{OWN, OWN_COSTUME}));
      EXPECT_EQ(game.pick.Wrong(), !c.counts);
    }
  }
}

// No controller sample at all between pairings. As with a neutral stick,
// an unattended landing cannot replace the player's pick on either port.
TEST(OmcOwnPick, TheLastOpponentsTokenNeverCountsAsASecondTry)
{
  for (const int port : {0, 1})
  {
    SCOPED_TRACE(port == 0 ? "sat on P1" : "sat on P2");
    Pairings game;
    game.Choose(port, OWN, OWN_COSTUME);
    game.Play(port, 60);
    const auto between = [&](const SelectPanel& panel) {
      for (int i = 0; i < 30; ++i)
        game.pick.Watch(0, panel);
    };
    between(InHand(-2, -18));
    for (int i = 0; i < 3; ++i)
    {
      between(Down(OTHER, OTHER_COSTUME));
      between(InHand(-2, -18));
    }
    EXPECT_EQ(game.pick.Chosen(), (Seat::Choice{OWN, OWN_COSTUME}));
  }
}

// Between pairings P1's token is the last opponent's after a match as P2. However often it moves by
// itself, it never becomes this player's. Their own stick decides, there as after a match as P1.
TEST(OmcOwnPick, TheLastOpponentsTokenNeedsThePlayersMovement)
{
  for (const int seat : {0, 1, 2, 3})
  {
    const int port = seat % 2;
    const bool moves = seat > 1;
    SCOPED_TRACE(testing::Message() << "sat on P" << port + 1 << (moves ? ", stick moving" : ""));
    GCPadStatus stick;
    stick.stickX = moves ? 255 : GCPadStatus::MAIN_STICK_CENTER_X;
    Pairings game;
    game.Choose(port, OWN, OWN_COSTUME);
    game.Play(port, 60);
    const auto between = [&](const SelectPanel& panel) {
      for (int i = 0; i < 30; ++i)
      {
        game.pick.Watch(0, panel);
        game.pick.Input(stick);
      }
    };
    between(InHand(-2, -18));
    for (int i = 0; i < 6; ++i)
    {
      between(Down(OTHER, OTHER_COSTUME));
      between(InHand(-2, -18));
    }
    EXPECT_EQ(game.pick.Chosen(), moves ? (Seat::Choice{OTHER, OTHER_COSTUME}) :
                                          (Seat::Choice{OWN, OWN_COSTUME}));
  }
}

// Nothing is stored (their A went unseen, or the token lay there before): a START of the player's
// own takes the fighter on their card and enters with it. One held since before doesn't, and the
// token isn't taken from them.
TEST(OmcOwnPick, AStartOfTheirOwnTakesTheFighterOnTheirCard)
{
  const auto start = Pressing(PAD_BUTTON_START);
  for (const int port : {0, 1})
  {
    for (const bool lay_there : {false, true})
    {
      SCOPED_TRACE(testing::Message() << "P" << port + 1 << (lay_there ? ", lay there" : ""));
      Pairings game;
      if (!lay_there)
        game.Play(port, 30, start);
      game.select.Put(port, OWN, OWN_COSTUME);
      game.seen = 0;
      game.Play(port, 60, start);
      EXPECT_EQ(game.seen, 0);
      EXPECT_FALSE(game.pick.Chosen());
      EXPECT_FALSE(game.pick.Restoring());
      EXPECT_TRUE(game.pick.Wrong());  // Nothing about it is sent yet.
      EXPECT_TRUE(game.select.IsDown(port));
      game.Play(port, 3);
      game.Play(port, 1, start);
      EXPECT_EQ(game.seen, PAD_BUTTON_START);
      EXPECT_EQ(game.pick.Chosen(), (Seat::Choice{OWN, OWN_COSTUME}));
      game.Play(port, 3, start);
      EXPECT_FALSE(game.pick.Wrong());
      EXPECT_FALSE(game.false_start);
      // Stored like any other pick: the next pairing on the other port plays it.
      game.select.Put(1 - port, OTHER, OTHER_COSTUME);
      game.Play(port, 3);
      game.NextPairing();
      game.Play(1 - port, 400);
      EXPECT_FALSE(game.pick.Restoring());
      EXPECT_TRUE(Seat::MatchesPick(game.select.panels[1 - port], {OWN, OWN_COSTUME}));
    }
  }
}

// The last opponent's fighter on P1 with nothing stored: no START takes it, between pairings or on
// the next select. One placement by the player is enough, also when its A goes unseen.
TEST(OmcOwnPick, NoStartTakesTheLastOpponentsFighter)
{
  const auto start = Pressing(PAD_BUTTON_START);
  GCPadStatus stick;
  stick.stickX = 255;
  for (const bool a_seen : {true, false})
  {
    SCOPED_TRACE(a_seen ? "A seen" : "A unseen");
    Pairings game;
    game.Play(1, 40);
    game.select.Put(0, OTHER, OTHER_COSTUME);
    game.Play(1, 40);
    const auto between = [&](const GCPadStatus& pad, int frames) {
      for (int i = 0; i < frames; ++i)
      {
        game.pick.Watch(0, game.select.panels[0]);
        game.pick.Input(pad);
      }
    };
    for (int i = 0; i < 10; ++i)
    {
      between({}, 5);
      between(start, 5);
    }
    EXPECT_FALSE(game.pick.Chosen());
    game.NextPairing();
    for (int i = 0; i < 30; ++i)
    {
      game.Play(0, 3, start);
      game.Play(0, 3);
    }
    EXPECT_FALSE(game.false_start);
    EXPECT_FALSE(game.pick.Chosen());
    EXPECT_FALSE(game.pick.Restoring());
    EXPECT_FALSE(game.select.IsDown(0));

    game.Play(0, 5, a_seen ? GCPadStatus{} : stick);
    if (a_seen)
      game.pick.Input(Pressing(PAD_BUTTON_A));
    game.select.Put(0, OWN, OWN_COSTUME);
    game.Play(0, 3);
    EXPECT_EQ(game.pick.Chosen().has_value(), a_seen);
    game.seen = 0;
    game.Play(0, 1, start);
    EXPECT_EQ(game.pick.Chosen(), (Seat::Choice{OWN, OWN_COSTUME}));
    EXPECT_EQ(game.seen, PAD_BUTTON_START);
  }
}

// The player places another fighter while theirs is on its way back: that one is their pick.
TEST(OmcOwnPick, AFighterPlacedWhileTheirsGoesBackIsStored)
{
  Pairings game;
  game.Choose(0, OWN, OWN_COSTUME);
  game.select.Put(1, OTHER, OTHER_COSTUME);
  game.NextPairing();
  for (int i = 0; i < 100 && game.select.IsDown(1); ++i)
    game.Play(1, 1);
  game.Play(1, 2);
  ASSERT_TRUE(game.pick.Restoring());
  const auto at = Seat::SquarePlace(0x11).value();
  game.select.panels[1] = InHand(at.first, at.second, 0x11);
  game.Play(1, 2, Pressing(PAD_BUTTON_A));
  game.Play(1, 60);
  EXPECT_FALSE(game.pick.Restoring());
  EXPECT_FALSE(game.pick.Wrong());
  EXPECT_EQ(game.select.panels[1].character, 0x11u);
  ASSERT_TRUE(game.pick.Chosen());
  EXPECT_EQ(game.pick.Chosen()->slot, 0x11u);
}

// Random stays the pick: the fighter it became for the last match is theirs, on their port only.
TEST(OmcOwnPick, ARandomPickMayShowTheFighterItBecame)
{
  Pairings game;
  game.Choose(0, Seat::RANDOM, 0);
  game.select.Put(0, OTHER, OTHER_COSTUME);
  game.Play(0, 30, Pressing(PAD_BUTTON_START));
  EXPECT_FALSE(game.pick.Wrong());
  EXPECT_EQ(game.seen & PAD_BUTTON_START, PAD_BUTTON_START);
  EXPECT_EQ(game.pick.Chosen(), (Seat::Choice{Seat::RANDOM, 0}));
  // On the other port it is the opponent's. Random itself can't be steered to, so they pick again.
  game.select.Put(1, OTHER, OTHER_COSTUME);
  game.NextPairing();
  game.Play(1, 60, Pressing(PAD_BUTTON_START));
  EXPECT_FALSE(game.false_start);
  EXPECT_FALSE(game.select.IsDown(1));
  EXPECT_EQ(game.pick.Chosen(), (Seat::Choice{Seat::RANDOM, 0}));
}

// The opponent goes while the pick is on its way: the menus get the player's own pad at once.
TEST(OmcOwnPick, APairingThatEndsLeavesThePadAlone)
{
  Pairings game;
  game.Choose(0, OWN, OWN_COSTUME);
  game.select.Put(1, OTHER, OTHER_COSTUME);
  game.NextPairing();
  game.Play(1, 21, Pressing(PAD_BUTTON_START));
  ASSERT_TRUE(game.pick.Drives());
  game.pick.Arm();
  EXPECT_FALSE(game.pick.Drives());
  EXPECT_EQ(game.pick.Pad(Pressing(PAD_BUTTON_START)).button, PAD_BUTTON_START);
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
