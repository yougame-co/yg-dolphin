// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Games/Brawl/PPlus/TeamRules.h"

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <string_view>

#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/Peers.h"
#include "Core/Orca/Games/Brawl/OnlineRules.h"
#include "omc/brawl_pplus0_addr.h"

namespace Orca::UX::TeamRules
{
namespace
{
u8 TeamMask(const Omc::Peers& peers)
{
  std::map<int, int> teams;
  const auto& roster = peers.Roster();
  for (const auto& row : std::span{roster.ports, roster.n_ports})
    teams.emplace(row.port, row.team_id);
  // The same four native ports and two red/two blue constraint as OnlineRules.
  return Rules::RoomTeamsMask(true, teams);
}

bool ValidStart(const omc_bpp0_setup& setup)
{
  // The decoder guarantees unique names. Only scheduler entries are variable.
  struct Field
  {
    std::string_view name;
    u32 min = 0;
    u32 max = 0xffffff;
  };
  constexpr Field fixed[]{
      {"frame_delta", 0x3f800000, 0x3f800000}, {"game_frame", 1, 1}, {Omc::FEEDS_GPU, 1, 1},
      {"app_frame"}, {"persistent_frame"}, {"serial"},
      {"rng.0", 0, UINT32_MAX}, {"rng.1", 0, UINT32_MAX}, {"rng.2", 0, UINT32_MAX},
      {"start_point.0"}, {"start_point.1"}, {"start_point.2"}, {"start_point.3"},
      {"stage_buttons", 0, 0}, {"alt_costume.0", 0, 0}, {"alt_costume.1", 0, 0},
      {"alt_costume.2", 0, 0}, {"alt_costume.3", 0, 0}};
  size_t tasks = 0;
  for (const auto& v : std::span{setup.start, setup.n_start})
  {
    const std::string_view name(v.name);
    if (name.starts_with("task_order."))
    {
      ++tasks;
      continue;
    }
    const auto field = std::ranges::find(fixed, name, &Field::name);
    if (field == std::end(fixed) || v.value < field->min || v.value > field->max)
      return false;
  }
  return setup.n_start == std::size(fixed) + tasks && Omc::ValidTaskOrder(setup, tasks);
}

std::vector<u8> Encode(const omc_bpp0_setup& setup)
{
  std::vector<u8> bytes(OMC_BPP0_MAX_SETUP);
  bytes.resize(omc_bpp0_setup_encode(&setup, bytes.data(), bytes.size()));
  return bytes;
}
}  // namespace

void FillPlayers(omc_bpp0_setup& setup, std::span<const Omc::Picks> picks, u16 stage)
{
  setup.init_block[0x05] = 0x20;
  setup.init_block[0x12] = static_cast<u8>(stage >> 8);
  setup.init_block[0x13] = static_cast<u8>(stage);
  setup.init_block[0x14] = Omc::FixedSubstage(stage);
  for (std::size_t port = 0; port < 4; ++port)
  {
    const bool plays = port < picks.size();
    setup.ports[port].state = plays ? 0 : 3;
    if (plays)
    {
      setup.ports[port].character = picks[port].character;
      setup.ports[port].costume = picks[port].costume;
    }
    const auto& layout = plays ? picks[port].layout : Omc::DEFAULT_LAYOUT;
    std::copy(layout.begin(), layout.end(), setup.pad_layout[port]);
    if (!plays)
      setup.countdown_pad[port][0x38] = 0xFF;  // no controller
  }
}

std::vector<u8> Build(const Omc::Peers& peers, const Omc::PortPicks& picks, u32 seed,
                      const Omc::Guest* game, std::span<const u8> offered)
{
  const u8 teams = TeamMask(peers);
  const auto& roster = peers.Roster();
  const bool individual = std::ranges::all_of(std::span{roster.ports, roster.n_ports},
      [](const auto& row) { return row.team_id == OMC_TEAM_NONE; });
  if ((!teams && !individual) || picks.size() != roster.n_ports || picks.size() > 4 ||
      roster.ports[roster.n_ports - 1].port != roster.n_ports - 1)
    return {};

  // First stage in peer then local-seat order, with the singles fallback.
  u16 stage = Omc::NO_STAGE;
  std::vector<Omc::Picks> players(picks.size());
  for (u8 peer = 0; peer < peers.PeerCount(); ++peer)
  {
    for (const auto& row : peers.PortsOf(peer))
    {
      const auto it = picks.find(row.port);
      if (it == picks.end())
        return {};
      players[row.port] = it->second;
      if (stage == Omc::NO_STAGE)
        stage = it->second.stage;
    }
  }

  // Reserve every distinct pick first, including later ports. The host offers
  // spare files in ascending file-number order. A guest reconstructs that
  // ordering from SETUP, never from its own (possibly larger) cosmetic list.
  std::unique_ptr<omc_bpp0_setup> proposal;
  if (!offered.empty())
  {
    proposal = std::make_unique<omc_bpp0_setup>();
    if (omc_bpp0_setup_decode(proposal.get(), offered.data(), offered.size()) != 0)
      return {};
  }
  for (auto it = players.begin(); it != players.end(); ++it)
  {
    const auto same = [&](const auto& p) {
      return p.character == it->character && p.costume == it->costume;
    };
    if (it->costume > 62)
      return {};
    if (!std::any_of(players.begin(), it, same))
      continue;

    std::vector<u8> spares;
    if (proposal)
    {
      for (const auto& port : proposal->ports)
        if (port.character == it->character && port.costume < 61)
          spares.push_back(port.costume);
    }
    else if (game)
    {
      spares = Omc::CostumeFiles(*game, it->character);
    }
    std::ranges::sort(spares);
    const auto unused = std::ranges::find_if(spares, [&](u8 file) {
      return file < 61 && std::ranges::none_of(players, [&](const auto& p) {
        return p.character == it->character && p.costume == file;
      });
    });
    if (unused == spares.end())
      return {};
    it->costume = *unused;
  }

  auto setup = std::make_unique<omc_bpp0_setup>();
  setup->session_seed = seed;
  FillPlayers(*setup, players, Omc::ChooseStage(stage, Omc::NO_STAGE));
  omc_bpp0_rules(setup.get());
  // The profile defaults clear team mode and every team, so apply these last.
  if (teams)
  {
    setup->init_block[OMC_BPP0_MODE_TEAMS - OMC_BPP0_MODE_INIT] = 1;
    setup->set_rule[0x09] = 1;  // team attack
    for (u8 port = 0; port < 4; ++port)
      setup->ports[port].team = (teams >> port) & 1;
  }
  if (game && !Omc::CanLoadTeamCostumes(*game, *setup))
    return {};
  return Encode(*setup);
}

bool CheckLoaded(std::span<const u8> initial, std::span<const u8> complete)
{
  auto loaded = std::make_unique<omc_bpp0_setup>();
  if (complete.empty() || complete.size() > OMC_BPP0_MAX_SETUP ||
      omc_bpp0_setup_decode(loaded.get(), complete.data(), complete.size()) != 0)
    return false;
  // Only the held start's normalizer values can be added. In particular,
  // reapplying the singles defaults at load would silently clear all teams.
  if (!ValidStart(*loaded))
    return false;
  loaded->n_start = 0;
  return std::ranges::equal(Encode(*loaded), initial);
}

void WritePlayerPads(const Omc::Guest& g, const omc_bpp0_setup& setup)
{
  g.Write(OMC_BPP0_PAD_CONFIG + 0xb5, setup.player_pad, sizeof(setup.player_pad));
}

void PinSelectTeams(const Omc::Guest& g, const Omc::Peers& peers)
{
  const auto scene = Omc::CurrentScene(g, "scSelctCharacter");
  const auto task = scene ? g.Ptr(*scene + 0x400) : std::nullopt;
  if (!task)
    return;
  const u8 teams = TeamMask(peers);
  if (!teams)
    return;
  // As in ApplyRoomTeams, wait for all four areas before touching any colour.
  std::array<u32, 4> areas{};
  for (u32 port = 0; port < 4; ++port)
  {
    const auto area = g.Ptr(*task + 0x44 + 4 * port);
    u32 previous;
    if (!area || !g.Read(*area + 0x1c0, &previous, sizeof(previous)))
      return;
    areas[port] = *area;
  }
  g.Set8(*task + 0x5c8, 1);  // team battle
  g.Set8(*task + 0x5cb, 1);  // native red/blue mode
  for (u32 port = 0; port < 4; ++port)
    g.Set32(areas[port] + 0x1c0, (teams >> port) & 1);
}
}  // namespace Orca::UX::TeamRules
