// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "NetplayTestUI.h"

namespace Orca::Netplay
{
TEST_F(OrcaNetplayInProcess, HostAlone)
{
  const auto local = NetPlay::NetTraversalConfig::InProcess();
  NetPlay::NetPlayServer server(0, false, &host_ui, local);
  ASSERT_TRUE(server.is_connected);
  NetPlay::NetPlayClient host("", server.GetPort(), &host_ui, "Host", local);
  ASSERT_TRUE(host.IsConnected());
  EXPECT_EQ(host.GetPlayers().size(), 1u);
  server.AdjustPadBufferSize(7);
  EXPECT_TRUE(Until([&] { return host_ui.buffer == 7; }));
}
}  // namespace Orca::Netplay
