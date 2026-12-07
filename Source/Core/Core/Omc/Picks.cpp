// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Picks.h"

#include <algorithm>
#include <memory>
#include <random>


namespace Omc
{
namespace
{
constexpr u8 NO_TEAM = 0xFF;
constexpr std::size_t PORT = 3, LAYOUT = PORT + 4, STAGE = LAYOUT + 12, PICKS_BYTES = STAGE + 2;
}  // namespace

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

u16 ChooseStage(u16 host, u16 guest)
{
  constexpr u16 BATTLEFIELD = 0x01;
  return host != NO_STAGE ? host : guest != NO_STAGE ? guest : BATTLEFIELD;
}

std::vector<u8> EncodePicks(const Picks& p, u8 port)
{
  std::vector<u8> out{0, p.ready ? u8{1} : u8{0}, 1, port, p.character, p.costume, NO_TEAM};
  out.insert(out.end(), p.layout.begin(), p.layout.end());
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

std::vector<u8> BuildSetup(const std::array<Picks, 2>& picks, u16 stage)
{
  constexpr u16 SMASHVILLE = 0x21;
  auto s = std::make_unique<omc_bpp0_setup>();
  s->session_seed = std::random_device{}();
  s->init_block[0x05] = 0x20;
  s->init_block[0x12] = static_cast<u8>(stage >> 8);
  s->init_block[0x13] = static_cast<u8>(stage);
  s->init_block[0x14] = stage == SMASHVILLE ? 6 : 0;  // its time of day
  for (std::size_t port = 0; port < 4; ++port)
  {
    const bool plays = port < picks.size();
    s->ports[port].state = plays ? 0 : 3;
    if (plays)
    {
      s->ports[port].character = picks[port].character;
      s->ports[port].costume = picks[port].costume;
    }
    const auto& layout = plays ? picks[port].layout : DEFAULT_LAYOUT;
    std::copy(layout.begin(), layout.end(), s->pad_layout[port]);
    if (!plays)
      s->countdown_pad[port][0x38] = 0xFF;  // no controller
  }
  omc_bpp0_rules(s.get());
  std::vector<u8> out(OMC_BPP0_MAX_SETUP);
  out.resize(omc_bpp0_setup_encode(s.get(), out.data(), out.size()));
  return out;
}
}  // namespace Omc
