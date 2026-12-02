// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Common/CommonTypes.h"

// Dolphin's own delay-based netplay for any GameCube or Wii game, run by the YouGame app
// (ORCA_NETPLAY=1, never with a rollback session). The app's lobby starts one Orca per player; the
// first in a YouGame room hosts a NetPlayServer on loopback, and every ENet datagram between the
// players goes through the room: a direct link when one is up, the relay otherwise
// (DolphinNoGUI/Netplay.cpp, YouGameRoom::SendNetplay). See ORCA.md, "Dolphin netplay".
namespace Orca::Netplay
{
// ORCA_NETPLAY=1 and no rollback session.
bool Active();

// ENet's MTU in netplay mode: every datagram fits one direct-link payload (DirectLink::MAX_PAYLOAD,
// less the tag byte) and the relay's batches stay small.
constexpr u32 ENET_MTU = 1100;
// ENet's reliable window for Orca netplay peers (NetPlayServer::ThreadFunc). Stock ENet keeps 64 KB in flight per round
// trip, about 1 MB/s through the room's relay, so a mid-game joiner's state took 6 s (GameCube) to 71 s (Wii) to arrive.
constexpr u32 ENET_WINDOW = 2 * 1024 * 1024;
}  // namespace Orca::Netplay
