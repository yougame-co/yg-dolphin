// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <vector>

#include "Core/Omc/Picks.h"

namespace Omc
{
class Guest;
}

namespace Orca::UX::TeamRules
{
void FillPlayers(omc_bpp0_setup& setup, std::span<const Omc::Picks> picks, u16 stage);
std::vector<u8> Build(const Omc::Peers& peers, const Omc::PortPicks& picks, u32 seed,
                      const Omc::Guest* game, std::span<const u8> offered);
bool CheckLoaded(std::span<const u8> initial, std::span<const u8> complete);
void WritePlayerPads(const Omc::Guest& g, const omc_bpp0_setup& setup);
void PinSelectTeams(const Omc::Guest& g, const Omc::Peers& peers);
}  // namespace Orca::UX::TeamRules
