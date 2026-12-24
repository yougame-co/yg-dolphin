// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/JoinHash.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <mbedtls/sha256.h>

#include "Common/Swap.h"

namespace Orca::Brawl
{
namespace
{
// brawl-gp-v29-pplus, OMC 637819db26 (GPL-2.0-or-later). Compile the one profile's
// constants here. No room field can supply a range, a profile name or a resolver.
using Range = std::pair<u32, u32>;  // address, length
constexpr Range FIXED[] = {
    {0x805a00b8, 0x8},
    {0x805a0420, 0x8},
    {0x8059ff58, 0x4},
    {0x804977b4, 0xc},
    {0x807824d4, 0x4},
    {0x80494f20, 0x40},
    {0x80494fa0, 0x20},
    {0x8049e020, 0x40},
    {0x8049ede0, 0x60},
    {0x804a3de0, 0x60},
    {0x804a3e60, 0x20},
    {0x804a3ec0, 0x40},
    {0x804a3f20, 0x20},
    {0x804a3f60, 0x20},
    {0x804a3fe0, 0x20},
    {0x804a4580, 0x40},
    {0x804a4680, 0x20},
    {0x804a56c0, 0x20},
    {0x804a5700, 0x20},
    {0x804a5740, 0x20},
    {0x804a7f40, 0x40},
    {0x804a9a80, 0xb20},
    {0x804aa640, 0x40},
    {0x804aa6e0, 0x40},
    {0x804aa740, 0x2e0},
    {0x804adb20, 0x140},
    {0x804adc80, 0x100},
    {0x804afa80, 0x20},
    {0x805baf04, 0x700},
    {0x805bb608, 0x238},
    {0x805bbfc0, 0x100},
    {0x805a0000, 0x40},
    {0x805a0100, 0x80},
    {0x805a0280, 0x80},
    {0x805a0340, 0x40},
    {0x805a03c0, 0x40},
    {0x8059c480, 0x40},
    {0x8059e900, 0x40},
    {0x805b8a00, 0x140},
    {0x805b6200, 0x200},
    {0x805b4e80, 0x2e0},
    {0x935f0000, 0x2000},
    {0x805a7400, 0x2000},
    {0x805b6d20, 0x740},
    {0x804953b0, 0x20},
    {0x805a0080, 0x8},
    {0x8059c690, 0x8},
    {0x8049e570, 0x30},
    {0x8049ee40, 0x20},
    {0x805b69e0, 0x280},
    {0x8049dedc, 0xc},
    {0x805bf860, 0x5760},
    {0x805ca1c0, 0xa0},
    {0x805bb860, 0x20},
    {0x80494e00, 0x3c0},
    {0x805b7480, 0x1e0},
    {0x8049edd8, 0x5068},
    {0x804a3e70, 0x20},
    {0x80584080, 0x20},
    {0x80588000, 0x4c0},
    {0x800030c8, 0x8},
    {0x805bc0c0, 0x3c8},
    {0x8059c668, 0x4},
    {0x8059c66c, 0x4},
};
constexpr Range HOLES[] = {
    {0x80611f40, 0x20},
    {0x805b7660, 0x20},
    {0x804a3e90, 0x578},
    {0x805b5034, 0x20},
};
constexpr std::string_view HEAPS[] = {
    "System",
    "Effect",
    "Fighter1Instance",
    "Fighter2Instance",
    "Fighter3Instance",
    "Fighter4Instance",
    "FighterTechqniq",
    "StageInstance",
    "ItemInstance",
    "WeaponInstance",
    "EnemyInstance",
    "Physics",
    "InfoInstance",
    "GameGlobal",
    "GlobalMode",
    "FighterEffect",
    "Fighter1Resoruce",
    "Fighter2Resoruce",
    "Fighter3Resoruce",
    "Fighter4Resoruce",
    "Fighter1Resoruce2",
    "Fighter2Resoruce2",
    "Fighter3Resoruce2",
    "Fighter4Resoruce2",
    "StageResoruce",
    "IteamResource",
    "PokemonResource",
    "AssistFigureResource",
    "ItemExtraResource",
    "WiiPad",
    "Replay",
    "Tmp",
    "MenuInstance",
    "OverlayFighter1",
    "OverlayFighter2",
    "OverlayFighter3",
    "OverlayFighter4",
    "FighterKirbyResource1",
    "FighterKirbyResource2",
    "FighterKirbyResource3",
    "CommonResource",
};
}  // namespace

std::string JoinHash(std::span<const u8> mem1, std::span<const u8> mem2)
{
  if (mem1.size() < (24u << 20) || mem2.size() != (64u << 20))
    return {};
  const auto read = [&](u64 address, u64 size) -> const u8* {
    if (address >= 0x80000000 && address + size <= 0x81800000)
      return mem1.data() + (address - 0x80000000);
    if (address >= 0x90000000 && address + size <= 0x94000000)
      return mem2.data() + (address - 0x90000000);
    return nullptr;
  };
  bool valid = true;
  const auto word = [&](u64 address) -> u32 {
    const u8* p = read(address, 4);
    if (!p)
    {
      valid = false;
      return 0;
    }
    return Common::swap32(p);
  };
  if (word(0x80017504) != 0x90170100)
    return {};

  std::vector<Range> spans(std::begin(FIXED), std::end(FIXED));
  std::set<std::string_view> found;
  for (u32 i = 1; i < 72; ++i)
  {
    const u32 entry = 0x80494958 + 16 * i;
    const u32 name = word(entry), start = word(entry + 4), size = word(entry + 8);
    if (!name || !start || !size)
      continue;
    const u8* p = read(name, 40);
    if (!p)
      return {};
    const auto length = std::find(p, p + 40, 0) - p;
    const std::string_view label(reinterpret_cast<const char*>(p), static_cast<size_t>(length));
    if (std::ranges::find(HEAPS, label) != std::end(HEAPS))
    {
      if (!found.insert(label).second)
        return {};
      spans.emplace_back(start, size);
    }
  }
  if (found.empty())
    return {};

  // REL data and BSS sections. Reject cyclic lists and malformed section tables.
  std::set<u64> modules;
  const size_t before = spans.size();
  for (u64 mod = word(0x800030c8); mod; mod = word(mod + 4))
  {
    const u32 count = word(mod + 12);
    const u64 table = word(mod + 16);
    if (!modules.insert(mod).second || modules.size() > 64 || !count || count > 64 ||
        !read(table, count * 8))
      return {};
    for (u32 i = 0; i < count; ++i)
    {
      const u32 start = word(table + i * 8), size = word(table + i * 8 + 4);
      if (size && !(start & 1))
        spans.emplace_back(start, size);
    }
  }
  if (spans.size() == before)
    return {};

  const u64 sound = word(0x805a01d0);
  const u64 heap = word(sound + 720);
  const u64 groups = word(sound + 416);
  const u32 count = word(groups);
  if (!read(heap, 1284) || !count || count > 65536)
    return {};
  spans.emplace_back(static_cast<u32>(groups), count * 8 + 4);
  spans.emplace_back(static_cast<u32>(heap), 600);
  spans.emplace_back(static_cast<u32>(heap + 1128), 156);
  bool allocated = false;
  for (u32 i = 0; i < 12; ++i)
  {
    spans.emplace_back(static_cast<u32>(heap + 628 + i * 44), 16);
    const u32 start = word(heap + 1140 + i * 4), size = word(heap + 1188 + i * 4);
    if (start && size)
    {
      if (size > (16u << 20))
        return {};
      spans.emplace_back(start, size);
      allocated = true;
    }
  }
  if (!valid || !allocated)
    return {};

  // Merge overlaps once. The manifest's sole removal is also an exclusion.
  std::ranges::sort(spans);
  std::vector<Range> merged;
  for (const auto& [start, size] : spans)
  {
    if (!size || !read(start, size))
      return {};
    if (!merged.empty() && start <= merged.back().first + merged.back().second)
      merged.back().second = std::max(merged.back().second, start + size - merged.back().first);
    else
      merged.emplace_back(start, size);
  }
  auto holes = std::to_array(HOLES);
  std::ranges::sort(holes);
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  bool ok = mbedtls_sha256_starts_ret(&ctx, 0) == 0;
  for (const auto& [start, size] : merged)
  {
    u32 pos = start;
    const u32 end = start + size;
    for (const auto& [hole, length] : holes)
    {
      if (hole >= end)
        break;
      if (hole > pos)
        ok &= mbedtls_sha256_update_ret(&ctx, read(pos, hole - pos), hole - pos) == 0;
      pos = std::max(pos, hole + length);
    }
    if (pos < end)
      ok &= mbedtls_sha256_update_ret(&ctx, read(pos, end - pos), end - pos) == 0;
  }
  std::array<u8, 32> digest{};
  ok &= mbedtls_sha256_finish_ret(&ctx, digest.data()) == 0;
  mbedtls_sha256_free(&ctx);
  std::string result;
  if (ok)
    for (const u8 byte : digest)
      result += fmt::format("{:02x}", byte);
  return result;
}
}  // namespace Orca::Brawl
