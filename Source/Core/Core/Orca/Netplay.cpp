// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Netplay.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <SFML/Network/Packet.hpp>
#include <enet/enet.h>
#include <zstd.h>

#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/SFMLHelper.h"
#include "Core/Config/MainSettings.h"
#include "Core/HW/EXI/EXI.h"
#include "Core/HW/EXI/EXI_Device.h"
#include "Core/NetPlayCommon.h"
#include "Core/NetPlayProto.h"
#include "Core/Orca/Profile.h"
#include "DiscIO/Enums.h"

namespace Orca::Netplay
{
namespace
{
enum class JoinCodec : u8
{
  Lzo = 0,
  Zstd = 1,
};
// A joiner never allocates more than this for a state (a Wii state is about 100 MB raw).
constexpr u64 MAX_JOIN_STATE = 512ull * 1024 * 1024;
}  // namespace

bool Active()
{
  static const bool active = GetEnv("ORCA_NETPLAY") == "1" && !SessionActive();
  return active;
}

bool HoldForRejoin(bool has_proxy, std::string_view datagram)
{
  if (!has_proxy)
    return true;

  // The loopback proxy outlives its player. ENet sends CONNECT with the unassigned peer ID
  // until the handshake completes. Keep forwarding established peers' input during the save.
  enet_uint16 header;
  if (datagram.size() < sizeof(header))
    return false;
  std::memcpy(&header, datagram.data(), sizeof(header));
  const auto id = ENET_NET_TO_HOST_16(header) &
                  ~(ENET_PROTOCOL_HEADER_FLAG_MASK | ENET_PROTOCOL_HEADER_SESSION_MASK);
  return id == ENET_PROTOCOL_MAXIMUM_PEER_ID;
}

int JoinZstdLevel()
{
  static const int level = [] {
    const std::string v = GetEnv("ORCA_JOIN_ZSTD");
    if (v.empty())
      return 3;
    const int n = std::atoi(v.c_str());
    return n < 0 ? 0 : std::min(n, 19);
  }();
  return level;
}

bool JoinLong()
{
  // On unless ORCA_JOIN_LONG=0: a Wii state goes from 52 MB to 38 MB for ~40 ms more (12.6 s -> 10.2 s joins).
  static const bool on = GetEnv("ORCA_JOIN_LONG") != "0";
  return on;
}

u32 JoinWindow()
{
  static const u32 window = [] {
    const std::string v = GetEnv("ORCA_JOIN_WINDOW");
    const long long n = v.empty() ? 1024ll * 1024 : std::strtoll(v.c_str(), nullptr, 10);
    return n <= 0 ? 0u : static_cast<u32>(std::min<long long>(n, 8ll * 1024 * 1024));
  }();
  return window;
}

namespace
{
std::atomic<bool> s_relay_in_use{true};
}

void SetRelayInUse(bool relay)
{
  s_relay_in_use.store(relay, std::memory_order_relaxed);
}

bool RelayInUse()
{
  return s_relay_in_use.load(std::memory_order_relaxed);
}

bool DeviceAllowed(ExpansionInterface::EXIDeviceType device)
{
  using ExpansionInterface::EXIDeviceType;
  switch (device)
  {
  case EXIDeviceType::None:
  case EXIDeviceType::Dummy:
  case EXIDeviceType::MemoryCard:
  case EXIDeviceType::MemoryCardFolder:
  case EXIDeviceType::Microphone:
  case EXIDeviceType::AGP:
    return true;
  default:
    return false;
  }
}

bool CheckHostSettings(NetPlay::NetSettings& settings)
{
  bool allowed = true;
  for (const auto slot : ExpansionInterface::SLOTS)
  {
    auto& device = settings.exi_device[slot];
    if (DeviceAllowed(device))
      continue;
    ERROR_LOG_FMT(NETPLAY, "Orca netplay: the host's settings have device {} in slot {}",
                  static_cast<int>(device), static_cast<int>(slot));
    device = ExpansionInterface::EXIDeviceType::None;
    allowed = false;
  }
  // It becomes part of a card's file name (NetPlayConfigLoader).
  const auto regions = {DiscIO::Region::NTSC_J, DiscIO::Region::NTSC_U, DiscIO::Region::PAL,
                        DiscIO::Region::DEV};
  if (std::ranges::none_of(regions, [&](DiscIO::Region region) {
        return settings.save_data_region == Config::GetDirectoryForRegion(region);
      }))
  {
    ERROR_LOG_FMT(NETPLAY, "Orca netplay: the host's settings have no known save region");
    settings.save_data_region = Config::GetDirectoryForRegion(DiscIO::Region::NTSC_U);
    allowed = false;
  }
  return allowed;
}

static std::atomic<bool> s_join_state_refused{false};

void RefuseJoinState()
{
  s_join_state_refused = true;
}

bool JoinStateRefused()
{
  return s_join_state_refused;
}

bool PackJoinState(const std::string& path, sf::Packet& packet)
{
  const int level = JoinZstdLevel();
  if (level == 0)
  {
    packet << static_cast<u8>(JoinCodec::Lzo);
    return NetPlay::CompressFileIntoPacket(path, packet);
  }
  const auto t0 = std::chrono::steady_clock::now();
  File::IOFile f(path, "rb");
  const u64 size = f.GetSize();
  if (!f || size == 0 || size > MAX_JOIN_STATE)
    return false;
  std::vector<u8> raw(size);
  if (!f.ReadBytes(raw.data(), raw.size()))
    return false;
  std::vector<u8> out(ZSTD_compressBound(raw.size()));
  ZSTD_CCtx* const cctx = ZSTD_createCCtx();
  if (!cctx)
    return false;
  ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, level);
  ZSTD_CCtx_setParameter(cctx, ZSTD_c_nbWorkers, 4);
  if (JoinLong())
  {
    // Long-distance matching over a 128 MB window: the joiner's plain ZSTD_decompress reads it
    // (its default window limit is the same 2^27), so the format needs no change.
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_enableLongDistanceMatching, 1);
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_windowLog, 27);
  }
  const size_t n = ZSTD_compress2(cctx, out.data(), out.size(), raw.data(), raw.size());
  ZSTD_freeCCtx(cctx);
  if (ZSTD_isError(n))
    return false;
  // The compressed bytes go last: the joiner finds them from the packet's end.
  packet << static_cast<u8>(JoinCodec::Zstd);
  packet << static_cast<u64>(size) << static_cast<u64>(n);
  packet.append(out.data(), n);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
  NOTICE_LOG_FMT(NETPLAY, "Orca netplay: join state zstd {}{} {} -> {} bytes in {} ms", level,
                 JoinLong() ? " long" : "", size, n, ms);
  return true;
}

bool UnpackJoinState(sf::Packet& packet, const std::string& path)
{
  u8 codec = 0;
  packet >> codec;
  if (!packet)
    return false;
  if (codec == static_cast<u8>(JoinCodec::Lzo))
    return NetPlay::DecompressPacketIntoFile(packet, path);
  if (codec != static_cast<u8>(JoinCodec::Zstd))
    return false;
  const u64 size = Common::PacketReadU64(packet);
  const u64 n = Common::PacketReadU64(packet);
  // Codec byte, two u64s, then exactly n bytes to the end.
  if (!packet || size == 0 || size > MAX_JOIN_STATE || n == 0 || n > ZSTD_compressBound(size) ||
      packet.getDataSize() < n + 17)
    return false;
  const auto* in = static_cast<const u8*>(packet.getData()) + (packet.getDataSize() - n);
  std::vector<u8> raw(size);
  const size_t got = ZSTD_decompress(raw.data(), raw.size(), in, n);
  if (ZSTD_isError(got) || got != size)
    return false;
  File::IOFile f(path, "wb");
  return f.WriteBytes(raw.data(), raw.size()) && f.Close();
}
}  // namespace Orca::Netplay
