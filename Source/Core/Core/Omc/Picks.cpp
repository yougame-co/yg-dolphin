// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Picks.h"

#include <algorithm>
#include <memory>
#include <random>

#include "Core/Omc/Peers.h"
#include "Core/Orca/Games/Brawl/PPlus/TeamRules.h"

namespace Omc
{
namespace
{
constexpr u8 NO_TEAM = 0xFF;
constexpr std::size_t PORT = 3, LAYOUT = PORT + 4, STAGE = LAYOUT + 12, PICKS_BYTES = STAGE + 2;
}  // namespace

// Same action range and GameCube flag mask as the game's online layoutByte.
// The low Save bit belongs to the tag on this machine.
PadLayout CleanLayout(std::span<const u8, 12> bytes)
{
  PadLayout layout = DEFAULT_LAYOUT;
  for (size_t i = 0; i + 1 < layout.size(); ++i)
    if (bytes[i] <= 0x0e)
      layout[i] = bytes[i];
  layout.back() = bytes.back() & 0xf0;
  return layout;
}

bool ValidLayout(std::span<const u8, 12> bytes)
{
  return std::ranges::equal(bytes, CleanLayout(bytes));
}

bool ValidProposal(const Peers& peers, u8 peer, const PortPicks& picks)
{
  if (peer >= peers.PeerCount())
    return false;
  auto it = picks.begin();
  for (const auto& row : peers.PortsOf(peer))
  {
    if (it == picks.end() || it->first != row.port)
      return false;
    const auto& pick = it->second;
    if (!pick.ready || !ValidCharacter(pick.character) || !ValidLayout(pick.layout) ||
        (pick.stage != NO_STAGE && !ValidStage(pick.stage)))
      return false;
    ++it;
  }
  return it == picks.end();
}

bool ValidCharacter(u8 character)
{
  return character <= 0x11 || (character >= 0x13 && character <= 0x2B) || character == 0x32 ||
         character == 0x33 || character == 0x35;
}

bool ValidStage(u32 stage)
{
  // Not a versus stage: the rules menu, the results, the single-player modes.
  return stage >= 0x01 && stage <= 0x7F && !(stage >= 0x26 && stage <= 0x28) &&
         !(stage >= 0x34 && stage <= 0x36) && !(stage >= 0x38 && stage <= 0x3F);
}

u8 FixedSubstage(u16 stage)
{
  // The substage each stage loads with no buttons held on its pick, on both games. A host's setup that says
  // another is refused at its own start barrier (Lylat and Siege vs BO, 12-07). P+'s stage loader
  // (Net-StageFiles.asm, HOOK @ $80949C20) loads the param's +0x17 byte for operation 0 or 0xFF and
  // DUAL_LOAD stages, rolls below it for operation 1 (pinned by BrawlMatch PinSubstage), and keeps the
  // game's own for KEEP_SUBSTAGE. A scan of every 3.2.1b default stage param (12-07) found only these three
  // non-zero for versus stages. A held alt-stage button loads another param; not covered here.
  switch (stage)
  {
  case 0x21:  // Smashville.param KEEP_SUBSTAGE: the clock, pinned to midnight by Orca/Profile.cpp (_04_Midnight)
    return 6;
  case 0x13:  // Lylat_Cruise.param: DUAL_LOAD, operation 0xFF, +0x17 = 4
    return 4;
  case 0x19:  // Castle_Siege.param: DUAL_LOAD, operation 0xFF, +0x17 = 1
    return 1;
  default:
    return 0;
  }
}

u16 ChooseStage(u16 host, u16 guest)
{
  constexpr u16 BATTLEFIELD = 0x01;
  return host != NO_STAGE ? host : guest != NO_STAGE ? guest : BATTLEFIELD;
}

std::vector<u8> EncodePicks(const Picks& p, u8 port)
{
  std::vector<u8> out{0, p.ready ? u8{1} : u8{0}, 1, port, p.character, p.costume, NO_TEAM};
  const auto layout = CleanLayout(p.layout);
  out.insert(out.end(), layout.begin(), layout.end());
  out.push_back(static_cast<u8>(p.stage >> 8));
  out.push_back(static_cast<u8>(p.stage));
  return out;
}

Picks DecodePicks(std::span<const u8> in)
{
  Picks p;
  if (in.size() < PICKS_BYTES || in[0] != 0 || in[2] != 1)
    return p;
  if (!ValidCharacter(in[PORT + 1]))
    return p;
  p.ready = in[1] == 1;
  p.character = in[PORT + 1];
  p.costume = in[PORT + 2];
  std::copy_n(in.begin() + LAYOUT, p.layout.size(), p.layout.begin());
  const u16 stage = static_cast<u16>(in[STAGE] << 8 | in[STAGE + 1]);
  if (ValidStage(stage))
    p.stage = stage;
  return p;
}

void ApplyRules(omc_bpp0_setup* setup, const MatchRules& rules)
{
  if (rules.friends)
    omc_bpp0_friends_rules(setup, rules.rule.data(), rules.items, rules.hazards);
  else
  {
    omc_bpp0_rules(setup);
    if (rules.stage_hazards)
      omc_bpp0_stage_hazards(setup);
  }
}

std::vector<u8> BuildSetup(const std::array<Picks, 2>& picks, u16 stage, const MatchRules& rules)
{
  auto s = std::make_unique<omc_bpp0_setup>();
  s->session_seed = std::random_device{}();
  Orca::UX::TeamRules::FillPlayers(*s, picks, stage);
  ApplyRules(s.get(), rules);
  std::vector<u8> out(OMC_BPP0_MAX_SETUP);
  out.resize(omc_bpp0_setup_encode(s.get(), out.data(), out.size()));
  return out;
}
}  // namespace Omc
