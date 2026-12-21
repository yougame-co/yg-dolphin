// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace Orca::BoProto
{
// Guest bytes in big-endian order, valid for the duration of BuildSetupKey. Return an empty
// span for unmapped memory. The caller freezes the guest at the first simulation frame.
using SetupRead = std::function<std::span<const std::uint8_t>(std::uint32_t, std::uint32_t)>;

struct SetupRange
{
  std::uint32_t address;
  std::uint32_t size;
};

namespace SetupRanges
{
inline constexpr SetupRange GLOBAL{0x805a00e0, 4};
inline constexpr SetupRange PADS{0x805b7480, 0xb9};
inline constexpr SetupRange MENU{0x804e0000, 0x10000};
inline constexpr SetupRange SPECIAL_HOOK{0x806df23c, 4};
inline constexpr SetupRange ALL_STAR{0x80588000, 0x280};
inline constexpr SetupRange ALL_STAR_MORE{0x80588300, 0x1c0};
inline constexpr SetupRange MODULES{0x800030c8, 4};
// Offsets relative to *GLOBAL, then relative to the rule or PPOnline.rel SESSION.
inline constexpr SetupRange MELEE_PTR{8, 4}, RULE_PTR{0x1c, 4};
inline constexpr SetupRange MELEE{0, 0x320}, RULE{0, 16}, SPECIAL_ROWS{0x18, 8};
inline constexpr SetupRange RESTORE{0x21f, 1}, FRAMES{0x234, 4};
// Per port relative to SESSION + 0x0c + port * 0x80.
inline constexpr SetupRange STOCKS{0x3c, 1}, DAMAGE{0x7c, 4};
}  // namespace SetupRanges

// Pass the bridge's cached SESSION address if available. FindSession walks the linked REL
// sections once per boot for schedulers without a bridge. 0 means no restore section.
std::uint32_t FindSession(const SetupRead& read);
std::vector<std::uint8_t> BuildSetupKey(const SetupRead& read, std::uint32_t session);
std::uint64_t SetupHash(std::span<const std::uint8_t> key);
}  // namespace Orca::BoProto
