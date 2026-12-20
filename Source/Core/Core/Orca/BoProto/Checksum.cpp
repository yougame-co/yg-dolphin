// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Checksum.h"

#include <algorithm>
#include <bit>
#include <zlib.h>

namespace Orca::BoProto
{
namespace
{
using Word = std::uint32_t;

Word Crc(Word crc, std::span<const Word> values)
{
  for (Word value : values)
  {
    const Bytef bytes[]{static_cast<Bytef>(value), static_cast<Bytef>(value >> 8),
                        static_cast<Bytef>(value >> 16), static_cast<Bytef>(value >> 24)};
    crc = static_cast<Word>(crc32(crc, bytes, 4));
  }
  return crc;
}
}  // namespace

Checksum FrameChecksum(ReadMemory read, void* context)
{
  // Only follow cached MEM1/MEM2 pointers. Null and stale pointers contribute defaults.
  const auto bytes = [&](Word address, Word length) -> std::span<const std::uint8_t> {
    const auto end = std::uint64_t{address} + length;
    if ((address >= 0x80000000 && end <= 0x81800000) ||
        (address >= 0x90000000 && end <= 0x94000000))
      return read(context, address, length);
    return {};
  };
  const auto word = [&](Word address, Word missing = 0) {
    const auto b = bytes(address, 4);
    return b.size() < 4 ? missing :
                          (Word{b[0]} << 24) | (Word{b[1]} << 16) | (Word{b[2]} << 8) | b[3];
  };
  const auto ptr = [&](Word address) {
    const Word p = word(address);
    return (p >= 0x80000000 && p < 0x81800000) || (p >= 0x90000000 && p < 0x94000000) ? p : 0u;
  };

  Checksum result;
  result.game_frame = word(0x901812A4);
  result.rng = {word(0x805A00BC), word(0x805A0424), word(0x8059FF58)};
  for (auto& fields : result.fighters)
    fields[0] = 0xff;

  // ftEntryManager retains old matches' entries. Limit the scan to active human/CPU
  // slots and take the first live entry with each player number (ports can be sparse).
  const auto mode = bytes(ptr(ptr(0x805A00E0) + 8), 0x320);
  Word ports = 0;
  if (mode.size() >= 0x320)
  {
    for (Word i = 0; i < 4; ++i)
      if (mode[0x99 + 0x5c * i] <= 1)
        ports |= 1u << i;
  }
  const Word entries = ptr(0x80624780);
  const Word count = std::min(word(0x80624784), static_cast<Word>(std::popcount(ports)));
  for (Word i = 0; entries && i < count; ++i)
  {
    const Word entry = entries + 0x244 * i;
    const Word port = word(entry + 0x58, 4);
    if (port >= 4 || !(ports & (1u << port)) || word(entry + 4, ~0u) == ~0u)
      continue;
    ports &= ~(1u << port);
    auto& fields = result.fighters[port];
    const auto instance = bytes(entry + 0x0a, 1);
    if (!instance.empty())
      fields[0] = instance[0];
    const Word data = ptr(ptr(entry + 0x28));
    fields[1] = word(data + 0x24);
    fields[2] = word(data + 0x34);
    if (fields[0] < 4)
    {
      const Word fighter = ptr(entry + 0x34 + 8 * fields[0]);
      const Word enumeration = ptr(ptr(fighter + 0x60) + 0xd8);
      const Word posture = ptr(enumeration + 0x0c);
      fields[3] = word(posture + 0x0c);
      fields[4] = word(posture + 0x10);
      fields[5] = word(ptr(enumeration + 0x70) + 0x34);
    }
  }
  for (const auto& fields : result.fighters)
    result.fighters_crc = Crc(result.fighters_crc, fields);
  result.crc = Crc(0, std::array{result.game_frame, result.rng[0], result.rng[1], result.rng[2],
                                 result.fighters_crc});
  return result;
}
}  // namespace Orca::BoProto
