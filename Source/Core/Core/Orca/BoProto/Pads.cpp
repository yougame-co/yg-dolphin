// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Pads.h"

#include <algorithm>
#include <bit>

namespace Orca::BoProto
{
namespace
{
void Sanitize(Pad& pad)
{
  if (pad[0x3c] || pad[0x3d] || pad[0x3e] || pad[0x3f] > 3)
    std::fill_n(pad.begin() + 0x3c, 4, 0);
  if (pad[0x38] < 0xfd)
    pad[0x38] = 0;
  // The magnitude bits of a big-endian IEEE754 float sort in numerical order.
  // This also removes infinities and NaNs under fast-math.
  for (int i = 0x18; i <= 0x2c; i += 4)
  {
    const std::uint32_t magnitude = ((pad[i] & 0x7fu) << 24) | (pad[i + 1] << 16) |
                                    (pad[i + 2] << 8) | pad[i + 3];
    if (magnitude > std::bit_cast<std::uint32_t>(1000000.0f))
      std::fill_n(pad.begin() + i, 4, 0);
  }
}
}  // namespace

Pad LocalInput(Pad pad)
{
  std::fill_n(pad.begin() + 0x39, 3, 0);
  return pad;
}

AppliedPads NormalizePads(const Pads& raw, const PadRules& rules, int frame)
{
  AppliedPads result;
  const bool multiplayer = UsesDepartureClaims(rules.ports);
  for (int port = 0; port < 4; ++port)
  {
    auto& pad = result.slots[port];
    if (!(rules.ports & (1 << port)))
    {
      pad[0x38] = 0xff;
      continue;
    }
    pad = raw[port];
    Sanitize(pad);
    if (!pad[0x3f])
      pad[0x3f] = (rules.holds[port] >> 12) & 3;
    if (frame < std::clamp(rules.holds_until, 0, 180) - START_GAME_FRAME)
    {
      const auto held = (rules.holds[port] | rules.last_countdown[port]) & 0x0f7f;
      for (int off : {0, 4})
      {
        pad[off + 2] |= static_cast<std::uint8_t>(held >> 8);
        pad[off + 3] |= static_cast<std::uint8_t>(held);
      }
    }
    if (multiplayer && pad[0x39] == 'G' && pad[0x3a] == 'O' && pad[0x3b] == 'N')
    {
      pad = {};
      result.gone[port] = 1;
    }
  }
  return result;
}
}  // namespace Orca::BoProto
