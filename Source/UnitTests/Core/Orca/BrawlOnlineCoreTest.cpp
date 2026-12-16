// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// ORCA_BRAWL_ONLINE builds only: the Brawl Online core is built in and links, and the API surface
// Orca gives it is inert.

#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "BrawlOnline/Online/SetFormat.h"
#include "Common/ENet.h"
#include "Common/UPnP.h"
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
