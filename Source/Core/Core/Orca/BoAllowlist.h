// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Where a build WITHOUT ORCA_BO_LIVE may connect for anything Brawl Online: this machine and the
// local network only. Builds that can't reach Brawl Online's real servers name no host of theirs at
// all (the package scripts refuse any program that holds one), so instead of refusing her hosts by
// name they allow only addresses that can't be anyone's public server:
//   - "localhost", 127.0.0.0/8 and ::1;
//   - private IPv4 10/8, 172.16/12, 192.168/16, link-local 169.254/16, and the shared address
//     space 100.64/10 (carrier-grade NAT, which Tailscale's tailnet addresses use);
//   - IPv6 unique-local fc00::/7 and link-local fe80::/10.
// Any other name or address is refused, DNS names included: a name can point anywhere. A stand-in
// server (SetStandInAccountsUrl, [Online] MatchmakingHost / AccountsUrl) runs on one of these.
// Live builds (ORCA_BO_LIVE) keep their own rules (BrawlOnlineAccount.cpp, BoMode.cpp).

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace Orca::BoNet
{
// The host of a host name, "host:port", "[v6]:port" or URL, lowercased, without brackets, port,
// user info, path or trailing dots. Empty when there is none.
std::string HostOfUrl(std::string_view host_or_url);

// Whether `host_or_url`'s host is this machine or on the local network (see above).
bool IsLocalOrLanHost(std::string_view host_or_url);

// The same for a raw IPv4 address as sockets hold it (ENetAddress::host, in_addr::s_addr): the four
// bytes in network order, as they lie in memory.
bool IsLocalOrLanIPv4(std::uint32_t address_network_order);
}  // namespace Orca::BoNet
