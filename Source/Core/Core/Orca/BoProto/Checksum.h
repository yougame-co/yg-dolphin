// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace Orca::BoProto
{
struct Checksum
{
  std::uint32_t game_frame = 0;
  std::array<std::uint32_t, 3> rng{};
  std::array<std::array<std::uint32_t, 6>, 4> fighters{};
  std::uint32_t fighters_crc = 0;
  std::uint32_t crc = 0;
};

// Reader returns guest-order bytes or an empty span if the mapping is invalid.
using ReadMemory = std::span<const std::uint8_t> (*)(void*, std::uint32_t, std::uint32_t);
Checksum FrameChecksum(ReadMemory read, void* context);
}  // namespace Orca::BoProto
