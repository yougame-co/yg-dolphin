// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A Project+ pick per game port. OMC0 keeps its single-seat proposal format.
// OMC1 collects one exact set of owned ports per peer in TeamSetup.

#pragma once

#include <array>
#include <map>
#include <span>
#include <vector>

#include "Common/CommonTypes.h"
#include "omc/brawl_pplus0.h"

namespace Omc
{
constexpr u16 NO_STAGE = 0xFFFF;
using PadLayout = std::array<u8, 12>;
constexpr PadLayout DEFAULT_LAYOUT{0x03, 0x03, 0x04, 0x0A, 0x0B, 0x0C,
                                   0x00, 0x01, 0x05, 0x02, 0x02, 0x80};

PadLayout CleanLayout(std::span<const u8, 12> bytes);
bool ValidLayout(std::span<const u8, 12> bytes);

struct Picks
{
  bool ready = false;
  u8 character = 0xFF, costume = 0;  // the costume: its file's number
  PadLayout layout = DEFAULT_LAYOUT;
  u16 stage = NO_STAGE;
};

class Peers;
// OMC1 final picks are indexed by game port. Ownership comes only from Peers.
using PortPicks = std::map<u8, Picks>;
bool ValidProposal(const Peers& peers, u8 peer, const PortPicks& picks);

std::vector<u8> EncodePicks(const Picks& picks, u8 port);
// Not ready when it can't be read.
Picks DecodePicks(std::span<const u8> in);

// The other machine's values index the game's own tables: only what Project+ has.
bool ValidCharacter(u8 character);
bool ValidStage(u32 stage);

// The substage a stage with no random roll always loads, for the host's setup.
u8 FixedSubstage(u16 stage);
// The host's pick, else the guest's, else Battlefield.
u16 ChooseStage(u16 host, u16 guest);

// Port 0's and port 1's match, with `rules` (1v1's unless a friends match says otherwise).
// The rules a host's match plays. "1v1-friends": the values its setup took from the host's own Rules menu
// (what omc_bpp0_friends_rules left in it, so applying them again gives the same setup); else 1v1's.
struct MatchRules
{
  bool friends = false;
  std::array<u8, 0x10> rule{};
  u8 items = 0, hazards = 0x20;
  bool stage_hazards = false;  // Standard 1v1, both sides offered the stage 31 rule.
};
void ApplyRules(omc_bpp0_setup* setup, const MatchRules& rules);

std::vector<u8> BuildSetup(const std::array<Picks, 2>& picks, u16 stage, const MatchRules& rules = {});
}  // namespace Omc
