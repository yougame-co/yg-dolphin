// Copyright 2015 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
#pragma once

#include <memory>

#include <SFML/Network/Packet.hpp>
#include <enet/enet.h>
#ifdef ORCA_BRAWL_ONLINE
#include <string>
#if __has_include(<enet_ipv6.h>)
#include <enet_ipv6.h>
#endif
#endif

#include "Common/CommonTypes.h"

namespace Common::ENet
{
struct ENetHostDeleter
{
  void operator()(ENetHost* host) const noexcept { enet_host_destroy(host); }
};
using ENetHostPtr = std::unique_ptr<ENetHost, ENetHostDeleter>;

void WakeupThread(ENetHost* host);
int ENET_CALLBACK InterceptCallback(ENetHost* host, ENetEvent* event);
bool SendPacket(ENetPeer* socket, const sf::Packet& packet, u8 channel_id);

#ifdef ORCA_BRAWL_ONLINE
// Brawl Online core API surface, inert until the online port wires it: nothing is sent, and no
// IPv6 address is made or met.
inline void PunchLowPorts(ENetHost*, const ENetAddress&)
{
}
inline void OpenOurRouter(ENetSocket, const ENetAddress&)
{
}
inline bool HasIpv6()
{
  return false;
}
inline bool IsIpv6(const ENetAddress&)
{
  return false;
}
// "a.b.c.d" (ENetAddress::host is in network byte order).
inline std::string HostText(const ENetAddress& address)
{
  const u8* b = reinterpret_cast<const u8*>(&address.host);
  return std::to_string(b[0]) + '.' + std::to_string(b[1]) + '.' + std::to_string(b[2]) + '.' +
         std::to_string(b[3]);
}
// "a.b.c.d:port".
inline std::string EndpointText(const ENetAddress& address)
{
  return HostText(address) + ':' + std::to_string(address.port);
}
#endif

// used for traversal packets and wake-up packets
constexpr int SKIPPABLE_EVENT = 42;
}  // namespace Common::ENet
