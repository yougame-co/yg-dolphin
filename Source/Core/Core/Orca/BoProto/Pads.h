// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Core/Orca/BoProto/Types.h"

namespace Orca::BoProto
{
using Pads = std::array<Pad, 4>;

struct PadRules
{
  std::uint8_t ports = 0;
  std::array<std::uint16_t, 4> holds{};  // bits 12-13 carry the agreed controller type
  std::array<std::uint16_t, 4> last_countdown{};
  int holds_until = 140;  // exclusive guest frame, zero for older peers
};

struct AppliedPads
{
  Pads slots{};
  std::array<std::uint8_t, 4> gone{};
};

// Wire inputs stay raw for prediction. Only the copy going to the guest is normalized.
Pad LocalInput(Pad pad);
AppliedPads NormalizePads(const Pads& raw, const PadRules& rules, int frame);
}  // namespace Orca::BoProto
