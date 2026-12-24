// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca's stand-in for the Brawl Online core's Core/Rollback/ReplayKeyframes.h (ORCA_BRAWL_ONLINE
// builds only): no keyframe is ever taken, so a replay seek always plays from the start.

#pragma once

#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

namespace Core
{
class System;
}

namespace Gprb::Replay
{
class Keyframes
{
public:
  Keyframes() = default;
  Keyframes(const Keyframes&) = delete;
  Keyframes& operator=(const Keyframes&) = delete;

  void Reset(std::vector<std::pair<u32, u32>>) {}
  void Clear() {}
  bool Empty() const { return true; }

  void Capture(Core::System&, s64) {}
  bool Has(s64) const { return false; }
  std::optional<s64> AtOrBefore(s64) const { return std::nullopt; }
  bool Restore(Core::System&, s64) { return false; }

  u64 Bytes() const { return 0; }
  size_t Count() const { return 0; }
  static constexpr u64 MAX_BYTES = 768ull << 20;
};
}  // namespace Gprb::Replay
