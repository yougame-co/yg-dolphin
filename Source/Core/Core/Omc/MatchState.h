// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <span>
#include <vector>

#include "Common/CommonTypes.h"
#include "omc/brawl_pplus0.h"

namespace Omc
{
// Fighters are dense in occupied game-port order. Keep the library's exact
// two-fighter layout for OMC0 and the common fields of larger matches.
struct MatchState
{
  omc_bpp0_l1 base{};
  std::array<omc_bpp0_fighter, 2> extra{};
  u8 count = 0;

  omc_bpp0_fighter& Fighter(size_t i) { return i < 2 ? base.fighter[i] : extra[i - 2]; }
  const omc_bpp0_fighter& Fighter(size_t i) const { return i < 2 ? base.fighter[i] : extra[i - 2]; }
  std::vector<u8> Proof() const;
  u64 Hash() const;
};

// Whether a player's own record says its match had no pausing (ApplyNoPause). One without the
// key, from before Orca wrote it, plays with the normal pause rule.
bool ReplayNoPause(const omc_record* in);
// Unversioned OMR0 always has two L1 slots, even with more input ports.
// Version 1 prepends version and count to the common 21 bytes and M x 22 fighter bytes.
std::optional<u8> ReplayL1Slots(const omc_record* in, size_t ports);
bool SetProofFormat(omc_record* out, u32 first, std::span<const u8> ports, u8 l1_slots);
}  // namespace Omc
