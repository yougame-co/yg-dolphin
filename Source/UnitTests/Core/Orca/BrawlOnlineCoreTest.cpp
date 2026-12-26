// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// ORCA_BRAWL_ONLINE builds only: the Brawl Online core is built in and links, and the API surface
// Orca gives it is inert.

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "BrawlOnline/Online/GameBuild.h"
#include "BrawlOnline/Online/MatchRules.h"
#include "BrawlOnline/Online/SetFormat.h"
#include "BrawlOnline/Rollback/GameplayRollback.h"
#include "BrawlOnline/Rollback/ReplayRecorder.h"
#include "Common/ENet.h"
#include "Common/ScopeGuard.h"
#include "Common/UPnP.h"
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Rollback/MachineSession.h"
#include "InputCommon/GCAdapter.h"
#include "VideoCommon/OnScreenDisplay.h"

namespace
{
bool Showing(const std::string& text)
{
  const std::vector<std::string> texts = OSD::GetMessageTexts();
  return std::ranges::find(texts, text) != texts.end();
}
}  // namespace

// A function of the core itself, called through its own header, runs.
TEST(BrawlOnlineCore, CoreCodeRuns)
{
  Online::GameSetup::Format format;
  format.best_of = 4;
  EXPECT_EQ(Online::GameSetup::CheckFormat(format), std::optional<std::string>("best of 4"));
}

TEST(BrawlOnlineCore, BuildAndCountdownCompatibility)
{
  EXPECT_EQ(Online::GameBuild::CodeFolders("ComboMode+/rsbe"),
            (std::vector<std::string>{"ComboMode+/rsbe", "ComboMode+"}));
  EXPECT_TRUE(Gprb::Replay::SimVersionPlays(4));
  EXPECT_TRUE(Gprb::Replay::SimVersionPlays(5));
  EXPECT_TRUE(Gprb::Replay::SimVersionFrameEnd(5));
}

TEST(BrawlOnlineCore, BrawlRulesSelectTheSideWithoutMetaKnight)
{
  Online::MatchRules rules;
  rules.score_display = true;
  rules.damage_gauge = false;
  rules.mk_stage_clause = true;
  const auto brawl = Online::BrawlRulesBytes(rules);
  EXPECT_EQ(brawl, (std::array<u8, 3>{1, 1, 1}));
  const auto decoded = Online::FromSessionBytes(Online::SessionBytes(rules), nullptr, &brawl);
  ASSERT_TRUE(decoded);
  EXPECT_EQ(*decoded, rules);

  using namespace Online::GameSetup;
  Format format = RankedFormat({1, 2, 3, 4, 5}, {6, 7, 8, 9});
  format.mk_clause = decoded->mk_stage_clause;
  const int picker = MkClausePicker(format, {{{KIND_META_KNIGHT}, {7}}});
  ASSERT_EQ(picker, 1);
  const std::vector<u8> pick{9};
  EXPECT_EQ(EvaluateSteps(format, {}, 1, {nullptr, &pick}, picker).stage, 9);
}

TEST(BrawlOnlineCore, OfflineDelayUsesTheNearestPoll)
{
  Gprb::InputDelayLine<int, 8> line;
  EXPECT_EQ(line.Take(1000, 1000, 10000, 1), 1);
  EXPECT_EQ(line.Take(2050, 1000, 10000, 2), 1);
  EXPECT_EQ(line.Take(3001, 1000, 10000, 3), 2);
  EXPECT_EQ(line.Take(4050, 0, 10000, 4), 4);
  EXPECT_EQ(line.Count(), 0u);
}

TEST(BrawlOnlineCore, QuickAdapterReturnKeepsCalibrationAndReadsNewButtons)
{
  using namespace std::chrono_literals;
  Orca::BoMode::SetEnabledForTests(true);
  const auto send = [](Clock::duration at, bool connected, u8 x, u8 trigger, bool a = false) {
    std::array<u8, 37> data{};
    data[0] = 0x21;
    if (connected)
    {
      data[1] = 0x14;
      data[2] = a ? 1 : 0;
      data[4] = x;
      data[5] = data[6] = data[7] = 128;
      data[8] = trigger;
    }
    GCAdapter::ProcessPayloadForTest(data.data(), data.size(), Clock::time_point{} + at);
  };
  Common::ScopeGuard cleanup([&] {
    send(5s, false, 0, 0);
    Orca::BoMode::SetEnabledForTests(std::nullopt);
  });
  GCAdapter::ResetDeviceType(0);
  send(10ms, true, 127, 5);
  send(20ms, false, 0, 0);
  EXPECT_FALSE(GCAdapter::Origin(0));
  send(28ms, true, 157, 0, true);
  const auto kept = GCAdapter::Origin(0);
  ASSERT_TRUE(kept);
  EXPECT_EQ(kept->stickX, 127);
  EXPECT_EQ(kept->triggerLeft, 5);
  EXPECT_TRUE(kept->button & PAD_GET_ORIGIN);
  EXPECT_TRUE(kept->button & PAD_BUTTON_A);
  send(30ms, false, 0, 0);
  send(1031ms, true, 130, 2);
  const auto fresh = GCAdapter::Origin(0);
  ASSERT_TRUE(fresh);
  EXPECT_EQ(fresh->stickX, 130);
  EXPECT_EQ(fresh->triggerLeft, 2);
  GCAdapter::ResetDeviceType(0);
  send(1040ms, true, 225, 4);
  const auto reread = GCAdapter::Origin(0);
  ASSERT_TRUE(reread);
  EXPECT_EQ(reread->stickX, 128);
  EXPECT_EQ(reread->triggerLeft, 4);
}

// The on-screen messages are the core's, and Orca's join line still replaces itself and clears.
TEST(BrawlOnlineCore, OrcaJoinLineOnTheCoresMessages)
{
  OSD::ClearMessages();
  OSD::AddTypedMessage(OSD::ORCA_JOIN, "joining 1", 60000);
  OSD::AddTypedMessage(OSD::ORCA_JOIN, "joining 2", 60000);
  EXPECT_FALSE(Showing("joining 1"));
  EXPECT_TRUE(Showing("joining 2"));
  OSD::DiscardTypedMessage(OSD::ORCA_JOIN);
  EXPECT_FALSE(Showing("joining 2"));
  OSD::AddMessage("plain", 60000);
  EXPECT_TRUE(Showing("plain"));
  OSD::ClearMessages();
  EXPECT_FALSE(Showing("plain"));

  int drawn = 0;
  OSD::SetHostOverlay([&] { ++drawn; });
  OSD::DrawHostOverlay();
  OSD::SetHostOverlay({});
  OSD::DrawHostOverlay();
  EXPECT_EQ(drawn, 1);
  EXPECT_EQ(OSD::MessagesBottom(), 0.0f);
}

// 0.2.76: where the joining side's task id counter goes on at the barrier (ProtoHooks.cpp). The
// host's, or above this match's own objects; never above kept (0x7fff0000 up) or renamed ones.
TEST(BrawlOnlineCore, TaskIdCounterStaysAboveThisMatchsObjects)
{
  const auto from = [](u32 host, std::vector<u32> ids) { return Gprb::TaskIdCounterFrom(host, ids); };
  EXPECT_EQ(from(0x1007d, {}), 0x1007du);
  EXPECT_EQ(from(0x1007d, {0x15, 0x10000, 0x1007c}), 0x1007du);
  EXPECT_EQ(from(0x1007d, {0x10080, 0x1007d}), 0x10081u);
  EXPECT_EQ(from(0x1007d, {0x7fff0000, 0x80000007, 0x1007c}), 0x1007du);
}

// The helpers the core calls make nothing happen until the online port wires them.
TEST(BrawlOnlineCore, ApiSurfaceIsInert)
{
  ENetAddress address{};
  address.host = 0x0100007f;
  address.port = 2626;
  EXPECT_EQ(Common::ENet::HostText(address), "127.0.0.1");
  EXPECT_EQ(Common::ENet::EndpointText(address), "127.0.0.1:2626");
  EXPECT_FALSE(Common::ENet::HasIpv6());
  EXPECT_FALSE(Common::ENet::IsIpv6(address));
#ifdef USE_UPNP
  EXPECT_FALSE(Common::UPnP::MapUdpPort(2626, std::chrono::milliseconds(0)));
  EXPECT_EQ(Common::UPnP::ExternalAddress(), "");
#endif
  EXPECT_FALSE(GCAdapter::InputAt(0, Clock::now()).has_value());
  EXPECT_FALSE(Machine::IsArmed());
  EXPECT_EQ(Machine::DelayFromSetting(3), 3);
  EXPECT_EQ(Machine::DelayFromSetting(-1), Machine::AUTO_DELAY_AGGRESSIVE);
  EXPECT_EQ(Machine::DelayFromSetting(0), Machine::AUTO_DELAY);
}
