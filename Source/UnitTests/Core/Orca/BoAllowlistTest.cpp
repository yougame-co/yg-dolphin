// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdint>
#include <cstring>

#include <gtest/gtest.h>

#include "Core/Orca/BoAllowlist.h"
#include "Core/Orca/BrawlOnlineAccount.h"

using Orca::BoNet::HostOfUrl;
using Orca::BoNet::IsLocalOrLanHost;

namespace
{
std::uint32_t Raw(unsigned char a, unsigned char b, unsigned char c, unsigned char d)
{
  const std::array<unsigned char, 4> bytes{a, b, c, d};
  std::uint32_t raw = 0;
  std::memcpy(&raw, bytes.data(), bytes.size());
  return raw;
}
}  // namespace

// What a build without ORCA_BO_LIVE may reach: this machine and the local network, nothing else.
TEST(OrcaBoAllowlist, LoopbackAndLocalhostAllowed)
{
  EXPECT_TRUE(IsLocalOrLanHost("127.0.0.1"));
  EXPECT_TRUE(IsLocalOrLanHost("http://127.0.0.1:8080"));
  EXPECT_TRUE(IsLocalOrLanHost("127.255.0.9"));
  EXPECT_TRUE(IsLocalOrLanHost("localhost"));
  EXPECT_TRUE(IsLocalOrLanHost("http://LocalHost:43113/"));
  EXPECT_TRUE(IsLocalOrLanHost("::1"));
  EXPECT_TRUE(IsLocalOrLanHost("http://[::1]:8080"));
}

TEST(OrcaBoAllowlist, PrivateLanAndTailnetAllowed)
{
  EXPECT_TRUE(IsLocalOrLanHost("10.0.0.5"));
  EXPECT_TRUE(IsLocalOrLanHost("172.16.0.1"));
  EXPECT_TRUE(IsLocalOrLanHost("172.21.4.34"));  // a WSL NAT stand-in
  EXPECT_TRUE(IsLocalOrLanHost("172.31.255.255"));
  EXPECT_TRUE(IsLocalOrLanHost("http://192.168.1.104:8080"));
  EXPECT_TRUE(IsLocalOrLanHost("169.254.10.1"));
  // 100.64.0.0/10, carrier-grade NAT: Tailscale's tailnet (omc-bo's stand-in on pc4).
  EXPECT_TRUE(IsLocalOrLanHost("100.124.194.37"));
  EXPECT_TRUE(IsLocalOrLanHost("100.64.0.0"));
  EXPECT_TRUE(IsLocalOrLanHost("100.127.255.255"));
  EXPECT_TRUE(IsLocalOrLanHost("fd12:3456::1"));
  EXPECT_TRUE(IsLocalOrLanHost("http://[fe80::1]:8080"));
}

TEST(OrcaBoAllowlist, PublicHostsAndNamesRefused)
{
  EXPECT_FALSE(IsLocalOrLanHost(""));
  EXPECT_FALSE(IsLocalOrLanHost("example.com"));
  EXPECT_FALSE(IsLocalOrLanHost("https://example.com/v1"));
  EXPECT_FALSE(IsLocalOrLanHost("8.8.8.8"));
  EXPECT_FALSE(IsLocalOrLanHost("http://1.1.1.1:443"));
  EXPECT_FALSE(IsLocalOrLanHost("100.128.0.1"));  // just past 100.64.0.0/10
  EXPECT_FALSE(IsLocalOrLanHost("100.63.255.255"));
  EXPECT_FALSE(IsLocalOrLanHost("172.15.0.1"));
  EXPECT_FALSE(IsLocalOrLanHost("172.32.0.1"));
  EXPECT_FALSE(IsLocalOrLanHost("192.169.0.1"));
  EXPECT_FALSE(IsLocalOrLanHost("2001:4860::8888"));
  // Names other than localhost can point anywhere, so none passes.
  EXPECT_FALSE(IsLocalOrLanHost("localhost.example.com"));
  EXPECT_FALSE(IsLocalOrLanHost("stand-in.lan"));
  EXPECT_FALSE(IsLocalOrLanHost("127.0.0.1.example.com"));
  // Things a lax parser could read as local.
  EXPECT_FALSE(IsLocalOrLanHost("http://127.0.0.1@example.com/"));
  EXPECT_FALSE(IsLocalOrLanHost("0127.0.0.1"));
  EXPECT_FALSE(IsLocalOrLanHost("127.0.0.256"));
  EXPECT_FALSE(IsLocalOrLanHost("10.0.0"));
  EXPECT_FALSE(IsLocalOrLanHost("fe80::1%eth0"));
}

TEST(OrcaBoAllowlist, RawIPv4AsSocketsHoldIt)
{
  EXPECT_TRUE(Orca::BoNet::IsLocalOrLanIPv4(Raw(127, 0, 0, 1)));
  EXPECT_TRUE(Orca::BoNet::IsLocalOrLanIPv4(Raw(192, 168, 1, 69)));
  EXPECT_TRUE(Orca::BoNet::IsLocalOrLanIPv4(Raw(100, 124, 194, 37)));
  EXPECT_FALSE(Orca::BoNet::IsLocalOrLanIPv4(Raw(100, 128, 0, 1)));
  EXPECT_FALSE(Orca::BoNet::IsLocalOrLanIPv4(Raw(8, 8, 8, 8)));
}

TEST(OrcaBoAllowlist, HostOfUrl)
{
  EXPECT_EQ(HostOfUrl("https://User@Host.Example:8443/x?y#z"), "host.example");
  EXPECT_EQ(HostOfUrl("[::1]:80"), "::1");
  EXPECT_EQ(HostOfUrl("10.0.0.1:43113"), "10.0.0.1");
  EXPECT_EQ(HostOfUrl("example.com."), "example.com");
}

#ifndef ORCA_BO_LIVE
// The stand-in accounts server: only on this machine or the local network.
TEST(OrcaBoAllowlist, StandInAccountsUrlOnlyLocal)
{
  namespace BO = Orca::BrawlOnline;
  EXPECT_TRUE(BO::SetStandInAccountsUrl("http://127.0.0.1:8080"));
  EXPECT_TRUE(BO::SetStandInAccountsUrl("http://100.124.194.37:8080"));
  EXPECT_TRUE(BO::SetStandInAccountsUrl("http://localhost:8080"));
  EXPECT_FALSE(BO::SetStandInAccountsUrl("https://example.com"));
  EXPECT_FALSE(BO::SetStandInAccountsUrl("http://8.8.8.8:8080"));
  EXPECT_FALSE(BO::SetStandInAccountsUrl("http://100.128.0.1:8080"));
  BO::SetStandInAccountsUrl("");  // clears it
}
#endif
