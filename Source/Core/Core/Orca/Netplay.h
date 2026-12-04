// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "Common/CommonTypes.h"

namespace sf
{
class Packet;
}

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

// A mid-game joiner's state (NetPlayServer, SyncSaveDataID::OrcaJoinState). ORCA_JOIN_ZSTD is the zstd level (default 3):
// the host saves the state uncompressed and the packet carries it zstd-compressed once. ORCA_JOIN_ZSTD=0 keeps
// Dolphin's own path (an LZ4 state file, LZO on the wire). The packet's first byte says which, so a joiner reads either.
int JoinZstdLevel();
// Host: the state file at `path` into `packet`, as JoinZstdLevel() says. Logs sizes and time. False on any failure.
bool PackJoinState(const std::string& path, sf::Packet& packet);
// Joiner: `packet` (after the sub id) into the state file at `path`. False on any failure, or a state over 512 MB.
bool UnpackJoinState(sf::Packet& packet, const std::string& path);
}  // namespace Orca::Netplay
