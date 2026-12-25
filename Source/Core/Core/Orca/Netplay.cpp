// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Netplay.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/file.h>
#endif

#include <SFML/Network/Packet.hpp>
#include <enet/enet.h>
#include <xxh3.h>
#include <zstd.h>

#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/SFMLHelper.h"
#include "Common/Random.h"
#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"
#include "Core/Config/MainSettings.h"
#include "Core/HW/EXI/EXI.h"
#include "Core/HW/EXI/EXI_Device.h"
#include "Core/NetPlayCommon.h"
#include "Core/NetPlayProto.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/SoloSave.h"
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

namespace fs = std::filesystem;
using Files = std::map<fs::path, std::pair<u64, u64>>;

// Empty and missing cards are normal. A failed read is never an empty card.
std::optional<Files> InspectCard(const fs::path& path, bool raw, const fs::path& stage = {})
{
  Files files;
  std::error_code ec;
  auto add = [&](const fs::path& file) {
    if (!fs::is_regular_file(fs::symlink_status(file, ec)) || ec)
      return false;
    File::IOFile input(PathToString(file), "rb");
    const auto size = input.GetSizeOnDisk();
    if (!size)
      return false;
    // A zero-length or malformed GCI can persist next to a new valid save.
    // Copy regular files as-is, without allocating their reported size.
    File::IOFile output;
    if (!stage.empty() && !output.Open(PathToString(stage / file.filename()), "wb"))
      return false;
    auto* digest = XXH3_createState();
    if (!digest)
      return false;
    Common::ScopeGuard release([&] { XXH3_freeState(digest); });
    XXH3_64bits_reset(digest);
    std::vector<u8> buffer(64 * 1024);
    for (u64 remaining = *size; remaining;)
    {
      const size_t count = static_cast<size_t>(std::min<u64>(remaining, buffer.size()));
      if (!input.ReadBytes(buffer.data(), count) ||
          (output.IsOpen() && !output.WriteBytes(buffer.data(), count)))
        return false;
      XXH3_64bits_update(digest, buffer.data(), count);
      remaining -= count;
    }
    if (input.GetSizeOnDisk() != size || (output.IsOpen() && !SoloSave::SyncAndClose(output)))
      return false;
    files.emplace(file.filename(), std::pair{*size, XXH3_64bits_digest(digest)});
    return true;
  };
  const auto type = fs::symlink_status(path, ec);
  if (type.type() == fs::file_type::not_found)
    return files;
  if (ec)
    return std::nullopt;
  if (raw)
  {
    if (!add(path))
      return std::nullopt;
  }
  else
  {
    if (!fs::is_directory(type))
      return std::nullopt;
    for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec))
    {
      if (Common::CaseInsensitiveEquals(PathToString(it->path().extension()), ".gci") &&
          !add(it->path()))
        return std::nullopt;
    }
    if (ec)
      return std::nullopt;
  }
  return files;
}

// Only engine-created generations are eligible. Move them out of the numbered
// set first, so an interrupted removal cannot block a later backup.
bool Marked(const fs::path& path)
{
  std::error_code ec;
  return fs::is_directory(fs::symlink_status(path, ec)) && !ec &&
         fs::is_regular_file(fs::symlink_status(path / ".orca-card-backup", ec)) && !ec;
}

bool Retire(const fs::path& generation)
{
  if (!Marked(generation))
    return false;
  std::error_code ec;
  const auto old = generation.parent_path() /
                   fmt::format("old-{:08x}", Common::Random::GenerateValue<u32>());
  if (!SoloSave::InstallHistory(generation, old))
    return false;
  fs::remove_all(old, ec);
  return !ec;
}

bool CopyCard(const std::string& path, bool raw)
{
  std::error_code ec;
  if (!InListing(path) || !InListing(path + ".orca-history/lock"))
    return false;
  const auto live = StringToPath(path);
  const auto before = InspectCard(live, raw);
  const auto history = StringToPath(path + ".orca-history");
  if (!before || (before->empty() && !fs::exists(history, ec)))
    return before.has_value() && !ec;
  fs::create_directory(history, ec);
  if (ec || !fs::is_directory(fs::symlink_status(history, ec)) || ec)
    return false;
  File::IOFile lock(PathToString(history / "lock"), "ab");
  if (!lock)
    return false;
#ifndef _WIN32
  if (flock(fileno(lock.GetHandle()), LOCK_EX | LOCK_NB) != 0)
    return false;
#endif
  std::map<u64, fs::path> copies, recent;
  std::set<u64> occupied;
  for (fs::directory_iterator it(history, ec), end; !ec && it != end; it.increment(ec))
  {
    const auto name = PathToString(it->path().filename());
    const bool protected_copy = name.starts_with("protected-");
    const std::string_view prefix = protected_copy ? "protected-" : "save-";
    u64 number = 0;
    if (!name.starts_with(prefix) || !TryParse(name.substr(prefix.size()), &number) ||
        name != fmt::format("{}{}", prefix, number))
      continue;
    if (Marked(it->path()))
      (protected_copy ? recent : copies).emplace(number, it->path());
    occupied.insert(number);
  }
  if (ec)
    return false;

  const auto inspect = [&](const fs::path& dir) {
    return InspectCard(raw ? dir / live.filename() : dir, raw);
  };
  const auto pinned = history / "protected";
  const auto previous = copies.empty() ? std::nullopt : inspect(copies.rbegin()->second);
  const bool restored = Marked(pinned) && !before->empty() && inspect(pinned) == before;
  const bool lost = previous && std::ranges::any_of(*previous, [&](const auto& entry) {
    const auto current = before->find(entry.first);
    return current == before->end() || current->second.first < entry.second.first;
  });

  // Protect the first and latest incidents independently. Never advance the
  // numbered generation when a move fails, so the next launch can retry.
  const auto protect = [&] {
    if (!lost || restored)
      return true;
    auto prior = std::prev(copies.end());
    const bool first = !fs::exists(pinned, ec);
    const auto dest = first ? pinned : history / fmt::format("protected-{}", prior->first);
    if (ec || !SoloSave::InstallHistory(prior->second, dest))
      return false;
    if (!first)
      recent.emplace(prior->first, dest);
    copies.erase(prior);
    return true;
  };

  if (before->empty())
  {
    if (!protect())
      return false;
  }
  else if (previous != before)
  {
    u64 next = copies.empty() ? 0 : copies.rbegin()->first;
    if (!recent.empty())
      next = std::max(next, recent.rbegin()->first);
    do
    {
      if (next == std::numeric_limits<u64>::max())
        return false;
      ++next;
    } while (occupied.contains(next));
    const auto stage = history / fmt::format("writing-{:08x}", Common::Random::GenerateValue<u32>());
    if (!fs::create_directory(stage, ec))
      return false;
    Common::ScopeGuard cleanup([&] { fs::remove_all(stage, ec); });
    if (InspectCard(live, raw, stage) != before || inspect(stage) != before ||
        InspectCard(live, raw) != before ||
        !SoloSave::Write(PathToString(stage / ".orca-card-backup"), {}))
      return false;
    if (!protect())
      return false;
    const auto dest = history / fmt::format("save-{}", next);
    if (!SoloSave::InstallHistory(stage, dest))
      return false;
    cleanup.Dismiss();
    copies.emplace(next, dest);
  }

  // Retire only after successful verification and installation. An unmarked
  // directory is never included in either set.
  bool ok = true;
  if (restored && !Retire(pinned))
    ok = false;
  if (!recent.empty() && !before->empty() && inspect(recent.rbegin()->second) == before)
  {
    if (!Retire(recent.rbegin()->second))
      ok = false;
    recent.erase(std::prev(recent.end()));
  }
  const auto prune = [&](auto& generations, size_t limit) {
    while (generations.size() > limit)
    {
      if (!Retire(generations.begin()->second))
        ok = false;
      generations.erase(generations.begin());
    }
  };
  prune(copies, 3);
  prune(recent, 1);
  return ok;
}
}  // namespace

void CardBackup::BeforeStart(bool host, DiscIO::Platform platform, DiscIO::Region region,
                             const NetPlay::NetSettings& settings)
{
  if (!host || platform != DiscIO::Platform::GameCubeDisc || std::exchange(m_attempted, true))
    return;
  using Device = ExpansionInterface::EXIDeviceType;
  constexpr auto slot = ExpansionInterface::Slot::A;
  const auto device = settings.exi_device[slot];
  if (device != Device::MemoryCard && device != Device::MemoryCardFolder)
    return;
  const bool raw = device == Device::MemoryCard;
  const int size = settings.memcard_size_override;
  const u16 mbits = size >= 0 && size <= 4 ? static_cast<u16>(4 << size) : 128;
  const auto path = raw ? Config::GetMemcardPath(slot, region, mbits) :
                          Config::GetGCIFolderPath(slot, Config::ToGameCubeRegion(region));
  if (!CopyCard(path, raw))
    WARN_LOG_FMT(NETPLAY, "Could not back up the memory card before play.");
}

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
