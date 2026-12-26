// Copyright 2017 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef USE_UPNP

#ifdef ORCA_BRAWL_ONLINE
#include <chrono>
#include <string>
#endif

#include "Common/CommonTypes.h"

namespace Common::UPnP
{
void TryPortmapping(u16 port);
void StopPortmapping();

#ifdef ORCA_BRAWL_ONLINE
// Brawl Online core API surface, inert until the online port wires it: no discovery, and no
// mapping is ever made.
inline void StartDiscovery()
{
}
constexpr int MAP_SLOTS = 2;
inline bool MapUdpPort(u16, std::chrono::milliseconds, int = 0)
{
  return false;
}
inline void UnmapUdpPort(u16 = 0)
{
}
inline std::string ExternalAddress()
{
  return {};
}
// Her 0.2.59: whether the router answered UPnP without an IPv4 address of its own (a DS-Lite
// line). Never here: there is no discovery, as for her own build without a router answer.
inline bool RouterHasNoIPv4Address()
{
  return false;
}
#endif
}  // namespace Common::UPnP

#endif
