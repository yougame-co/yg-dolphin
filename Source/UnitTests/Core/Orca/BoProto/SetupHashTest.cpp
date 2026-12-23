// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/SetupHash.h"

#include <algorithm>
#include <array>
#include <map>
#include <string_view>

#include <gtest/gtest.h>
#include <xxhash.h>

namespace Orca::BoProto
{
namespace
{
using Bytes = std::vector<std::uint8_t>;
using u32 = std::uint32_t;

struct Memory
{
  std::map<u32, Bytes> blocks;
  SetupRead read = [this](u32 addr, u32 size) -> std::span<const std::uint8_t> {
    auto it = blocks.upper_bound(addr);
    if (it == blocks.begin())
      return {};
    --it;
    const auto offset = addr - it->first;
    if (offset + size > it->second.size())
      return {};
    return std::span(it->second).subspan(offset, size);
  };

  static void Put(Bytes& data, size_t pos, u32 value, size_t n = 4)
  {
    while (n)
    {
      data[pos + --n] = static_cast<std::uint8_t>(value);
      value >>= 8;
    }
  }

  Bytes& Add(u32 addr, size_t size)
  {
    auto& region = blocks[addr];
    region.resize(size);
    return region;
  }

  Bytes& melee = Add(0x80100000, 0x320);
  Bytes& rule = Add(0x80101000, 0x20);
  Bytes& pads = Add(SetupRanges::PADS.address, 0xb9);

  Memory()
  {
    Put(Add(SetupRanges::GLOBAL.address, 4), 0, 0x80070000);
    auto& global = Add(0x80070000, 32);
    Put(global, 8, 0x80100000);
    Put(global, 0x1c, 0x80101000);
  }
};

TEST(BoSetup, NormalizationAndMenu)
{
  Memory ram;
  ram.melee[0x98] = 7;
  ram.melee[0x29] = 0xff;
  ram.rule[12] = 7;
  auto& menu = ram.Add(SetupRanges::MENU.address, 65536);
  Memory::Put(menu, 4, SetupRanges::MENU.address + 0x40);
  size_t pos = 0x54;
  for (std::string_view name : {"P1 Character Select: %", "Volume Ratio: %",
                                "Autoskip Results Screen: %", "Rules: %", "No terminator"})
  {
    Memory::Put(menu, pos, 0x40, 2);
    menu[pos + 2] = 1;
    menu[pos + 6] = 0x20;
    menu[pos + 8] = 9;
    menu[pos + 16] = 4;
    std::copy(name.begin(), name.end(), menu.begin() + pos + 32);
    pos += 0x40;
  }
  auto key = BuildSetupKey(ram.read, 0);
  Bytes expected(133);
  expected[3] = 2;
  expected[32] = 7;
  expected[116] = 0x20;
  expected.insert(expected.end(), {0x42, 0x48, 0, 0, 4, 0, 0, 0, 9, 0, 0, 0});
  EXPECT_EQ(key, expected);
  EXPECT_TRUE(BuildSetupKey([](u32, u32) { return std::span<const std::uint8_t>{}; }, 0).empty());
}

TEST(BoSetup, WiiTeamStockAndSpecial)
{
  Memory ram;
  ram.pads[0xb5] = 5;
  ram.melee[0x13] = 1;
  ram.melee[0xa3] = 2;
  ram.rule[5] = 2;
  ram.melee[0xbe] = 5;
  ram.rule[0x1f] = 2;
  ram.melee[0xb3] = 0x41;
  ram.Add(SetupRanges::ALL_STAR.address, 0x280);
  Memory::Put(ram.Add(SetupRanges::SPECIAL_HOOK.address, 4), 0, 0x48000000);
  const auto key = BuildSetupKey(ram.read, 0);
  ASSERT_EQ(key.size(), 133 + 4 + 8 + 8 + 4 * 18 + 4);
  EXPECT_EQ(key[36], 2);
  EXPECT_EQ(key[120], 5);
  EXPECT_EQ(key[153], 1);
  auto h = XXH3_128bits(ram.pads.data() + 0x51, 0x21);
  for (size_t i = 0; i < 12; ++i)
    EXPECT_EQ(key[64 + i], ((i < 8 ? h.high64 : h.low64) >> (56 - (i % 8) * 8)) & 255);
}

TEST(BoSetup, RelSessionAndRestore)
{
  Memory ram;
  auto& rel = ram.Add(0x80200000, 0x40);
  Memory::Put(ram.Add(SetupRanges::MODULES.address, 4), 0, 0x80200000);
  Memory::Put(rel, 0, 20560);
  Memory::Put(rel, 12, 1);
  Memory::Put(rel, 16, 0x80201000);
  auto& section = ram.Add(0x80201000, 8);
  Memory::Put(section, 0, 0x80202000);
  Memory::Put(section, 4, 0x1000);
  auto& ppom = ram.Add(0x80202000, 0x1000);
  Memory::Put(ppom, 0, 0x50504f4d);
  Memory::Put(ppom, 6, 0x1000, 2);
  Memory::Put(ppom, 8, 0x00240410);
  Memory::Put(ppom, 12, 0x600, 2);
  Memory::Put(ppom, 16, 0x434, 2);
  constexpr std::array<u32, 4> sizes{0xf8, 0x180, 0x1a0, 0x1a4};
  for (u32 i = 0; i < 4; ++i)
  {
    Memory::Put(ppom, 4, i + 12, 2);
    Memory::Put(ppom, 14, i ? 0x640 : 0x420, 2);
    Memory::Put(ppom, 18, sizes[i], 2);
    EXPECT_EQ(FindSession(ram.read), 0x80202600u);
  }
  ppom[0x600 + 0x21f] = 1;
  ppom[0x600 + 0x48] = 3;
  ppom[0x600 + 0x88] = 0x40;
  ppom[0x600 + 0x237] = 5;
  auto key = BuildSetupKey(ram.read, FindSession(ram.read));
  ASSERT_EQ(key.size(), 133 + 24);
  EXPECT_EQ(key[133], 3);
  EXPECT_EQ(key[134], 0x40);
  EXPECT_EQ(key.back(), 5);
  ppom[5] = 16;
  EXPECT_EQ(FindSession(ram.read), 0u);
}
}  // namespace
}  // namespace Orca::BoProto
