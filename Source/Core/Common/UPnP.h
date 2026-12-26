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
#endif
}  // namespace Common::UPnP

#endif
