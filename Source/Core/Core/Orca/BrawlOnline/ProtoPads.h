// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Core/Orca/BoProto/Pads.h"
#include "Core/Orca/Session/PadCodec.h"

namespace Orca::BoProto
{
// The pad thread installs the full BO records (including Wii devices). Keep the
// ring's SI reads in sync with those same normalized records on every pass.
// A gone player has a neutral pad. Only SESSION marks that player as gone.
inline Net::Pads RingPads(const AppliedPads& applied)
{
  Net::Pads result{};
  for (size_t port = 0; port < result.size(); ++port)
  {
    const auto& pad = applied.slots[port];
    if (pad[0x38] || pad[0x3f])
      result[port] = Net::UNPLUGGED_PAD;
    else
      result[port] = {static_cast<u8>(pad[2] & (Net::PAD_WIRE_BUTTONS >> 8)),
                      static_cast<u8>(pad[3] & Net::PAD_WIRE_BUTTONS), pad[0x30], pad[0x31],
                      pad[0x32], pad[0x33], pad[0x34], pad[0x35]};
  }
  return result;
}
}  // namespace Orca::BoProto
