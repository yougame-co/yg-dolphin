// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <map>

#include "Core/Orca/BoProto/SetupHash.h"

namespace Orca::BoProto
{
struct SetupMemory
{
  using u32 = std::uint32_t;
  using Bytes = std::vector<std::uint8_t>;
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

  SetupMemory()
  {
    Put(Add(SetupRanges::GLOBAL.address, 4), 0, 0x80070000);
    auto& global = Add(0x80070000, 32);
    Put(global, 8, 0x80100000);
    Put(global, 0x1c, 0x80101000);
  }
};

}  // namespace Orca::BoProto
