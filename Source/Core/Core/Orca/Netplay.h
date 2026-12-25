// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <string_view>

#include "Common/CommonTypes.h"
#include "DiscIO/Enums.h"

namespace NetPlay
{
struct NetSettings;
}
namespace ExpansionInterface
{
enum class EXIDeviceType : int;
}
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

// Owned by the server, which outlives the stop/reboot of a late join.
class CardBackup
{
public:
  void BeforeStart(bool host, DiscIO::Platform platform, DiscIO::Region region,
                   const NetPlay::NetSettings& settings);

private:
  bool m_attempted = false;
};

// ENet's MTU in netplay mode: every datagram fits one direct-link payload (DirectLink::MAX_PAYLOAD,
// less the tag byte) and the relay's batches stay small.
constexpr u32 ENET_MTU = 1100;

// While the host is playing, hold new connections until it stops, even on a reused room seat.
bool HoldForRejoin(bool has_proxy, std::string_view datagram);

// ENet's reliable window for Orca netplay peers (NetPlayServer::ThreadFunc), from ORCA_JOIN_WINDOW in bytes; default
// 1 MB, 0 leaves ENet's own 64 KB window. Over the internet (home PC to Azure, 33 ms, Wii state 14.6 MB) 1 MB took a
// join from 12.3 s to 6.6 s and 4 MB bought nothing more. A 2 MB window on the relay (0.3.1005-1007) flooded it; the
// direct link's packet budget (YouGameRoom StartDirect) now takes a 1 MB window without spilling.
u32 JoinWindow();
// Host: whether any joined seat's datagrams go by the room's relay (no direct link up). The tunnel
// (DolphinNoGUI/Netplay.cpp) sets it; while it is set NetPlayServer keeps ENet's own window, since
// the relay carries about 160 KB/s and a bigger window only overflows its queue.
void SetRelayInUse(bool relay);
bool RelayInUse();

// A mid-game joiner's state (NetPlayServer, SyncSaveDataID::OrcaJoinState). ORCA_JOIN_ZSTD is the zstd level (default 3):
// the host saves the state uncompressed and the packet carries it zstd-compressed once. ORCA_JOIN_ZSTD=0 keeps
// Dolphin's own path (an LZ4 state file, LZO on the wire). The packet's first byte says which, so a joiner reads either.
int JoinZstdLevel();
// Host: the state file at `path` into `packet`, as JoinZstdLevel() says. Logs sizes and time. False on any failure.
bool PackJoinState(const std::string& path, sf::Packet& packet);
// Joiner: `packet` (after the sub id) into the state file at `path`. False on any failure, or a state over 512 MB.
bool UnpackJoinState(sf::Packet& packet, const std::string& path);
// What a host may put in a card slot or serial port for every player: a memory card, an empty slot, or the microphone
// and GBA cartridge a host can have in its settings. Not network adapters: they can't stay in sync either.
bool DeviceAllowed(ExpansionInterface::EXIDeviceType device);
// Player: takes out of the host's start settings what no host sends. False if there was any.
bool CheckHostSettings(NetPlay::NetSettings& settings);
// Joiner: what the host sent can't be used. Its Orca then leaves the room ("ended refused_state").
void RefuseJoinState();
bool JoinStateRefused();
}  // namespace Orca::Netplay
