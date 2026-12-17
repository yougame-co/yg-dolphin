// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string_view>

#include <gtest/gtest.h>

#include "Core/Orca/Netplay.h"

using Orca::Netplay::HoldForRejoin;
using namespace std::string_view_literals;

TEST(OrcaNetplay, HoldConnectEvenWhenReturningToTheSameSeat)
{
  // ENet header in network order: sent-time flag, unassigned peer 0xfff, time, CONNECT.
  constexpr auto connect = "\x8f\xff\x00\x01\x82"sv;
  EXPECT_TRUE(HoldForRejoin(false, connect));
  EXPECT_TRUE(HoldForRejoin(true, connect));
}

TEST(OrcaNetplay, EstablishedPlayersCanStillSendInput)
{
  // Same flags, but a session and an assigned peer ID. Only a brand new seat should wait.
  constexpr auto input = "\xbf\xfe\x00\x01\x86"sv;
  EXPECT_FALSE(HoldForRejoin(true, input));
  EXPECT_TRUE(HoldForRejoin(false, input));
  EXPECT_FALSE(HoldForRejoin(true, "\x00\x00"sv));
  EXPECT_FALSE(HoldForRejoin(true, "\xff"sv));
  EXPECT_FALSE(HoldForRejoin(true, {}));
}
