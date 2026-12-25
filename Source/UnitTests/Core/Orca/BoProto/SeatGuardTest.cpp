// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/SeatGuard.h"

#include <array>
#include <cstdint>
#include <cstring>

#include <gtest/gtest.h>

namespace
{
std::uint32_t NetworkOrder(std::array<unsigned char, 4> bytes)
{
  std::uint32_t address = 0;
  std::memcpy(&address, bytes.data(), bytes.size());
  return address;
}
}  // namespace

using Orca::BoProto::LiveHostAllowed;
using Orca::BoProto::LivePeerAllowed;

// LIVE: an agent seat reaches only a stand-in or the local network; public hosts are refused.
TEST(BoProtoSeatGuard, AgentSeatRefusesPublicHosts)
{
  for (const char* host : {"mm.brawlonline.net", "brawlonline.net:43113", "https://brawlonline.net/v1",
                           "203.0.113.7", "8.8.8.8:43113", "example.com", "[2001:db8::1]:43113"})
  {
    SCOPED_TRACE(host);
    EXPECT_FALSE(LiveHostAllowed(true, host));
    EXPECT_TRUE(LiveHostAllowed(false, host));  // a player's own seat is not limited here
  }
  EXPECT_FALSE(LivePeerAllowed(true, NetworkOrder({203, 0, 113, 7})));
  EXPECT_FALSE(LivePeerAllowed(true, NetworkOrder({8, 8, 8, 8})));
  EXPECT_TRUE(LivePeerAllowed(false, NetworkOrder({203, 0, 113, 7})));
}

TEST(BoProtoSeatGuard, AgentSeatAllowsStandInsAndLan)
{
  for (const char* host : {"100.100.100.37", "100.100.100.37:43113", "http://100.100.100.37:8080",
                           "127.0.0.1", "localhost", "172.21.4.34:43113", "192.168.1.20", "10.0.0.5",
                           "[::1]:43113", ""})
  {
    SCOPED_TRACE(host);
    EXPECT_TRUE(LiveHostAllowed(true, host));
  }
  EXPECT_TRUE(LivePeerAllowed(true, NetworkOrder({100, 100, 100, 37})));
  EXPECT_TRUE(LivePeerAllowed(true, NetworkOrder({127, 0, 0, 2})));
  EXPECT_TRUE(LivePeerAllowed(true, NetworkOrder({192, 168, 0, 9})));
  EXPECT_FALSE(LivePeerAllowed(true, NetworkOrder({100, 128, 0, 1})));  // past 100.64/10
}
