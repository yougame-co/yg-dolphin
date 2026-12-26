// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/MeshMatch.h"

#include <algorithm>

#include "Core/Omc/YouGameMatch.h"
#include "omc/brawl_pplus0.h"

namespace Omc::YouGame
{
void MeshMatch::NoteDeparture(const picojson::value& players)
{
  const auto& ids = admission->Ids();
  if (!players.is<picojson::array>() || players.get<picojson::array>().size() + 1 != ids.size())
    return;
  std::array<bool, OMC_MAX_PEERS> seen{};
  for (const auto& row : players.get<picojson::array>())
  {
    if (!row.is<picojson::object>() || !row.get("id").is<std::string>())
      return;
    const auto it = std::ranges::find(ids, row.get("id").get<std::string>());
    if (it == ids.end() || std::exchange(seen[it - ids.begin()], true))
      return;
  }
  const auto& lineup = admission->Lineup();
  if (!seen[lineup.LocalPeer()])
    return;
  const auto missing = static_cast<u8>(std::ranges::find(seen, false) - seen.begin());
  u8 port = 0;
  for (const auto& seat : lineup.PortsOf(missing))
  {
    if (port)
      return;  // More than one player on this machine.
    port = static_cast<u8>(seat.port + 1);
  }
  m_left_port = port;
}

std::string MeshMatch::DropMessage() const
{
  if (const u8 port = m_left_port.load())
    return "P" + std::to_string(port) + " left. This match doesn't count.";
  return "This match doesn't count: a player disconnected";
}

std::unique_ptr<MeshSession> MeshMatch::Open(LiveResults live, const Digest& fingerprint, u64 now,
                                             u32 frame_us, u8 prediction, u8 delay)
{
  if (std::exchange(m_taken, true))
    return {};
  // The finder holds this attempt's room until the report below is queued.
  live.OnReported([reported = reported](bool counted) { Reported(reported, counted); });
  const auto& rules = admission->Rules();
  const MeshDeclaration declared{rules.mode, rules.HelloRelease(), rules.k,
                                 rules.min,  rules.max_local,      rules.local_players};
  auto c = admission->Config();
  // Field 10, as TeamSetup::Admit checks: a pool's declared release ("" sends none), none in a
  // private launch. A peer whose own release differs, a kit's none included, refuses it at HELLO.
  // Two Orcas of different builds never get this far in a launch: HELLO binds all four seats to
  // one ticket, the ticket to one offer, and each Orca took that offer only for its own build.
  c.engine_release = rules.HelloRelease();
  c.build = "Orca";
  c.frame_us = frame_us;
  c.first_frame = OMC_BPP0_START_FRAME;
  c.hash_every = OMC_BPP0_EVERY;
  c.delay = delay;
  c.max_prediction = prediction;
  c.unix_time = now;
  std::ranges::copy(fingerprint, c.fingerprint);
  const bool dropped = void_all.load();
  if (!dropped)
  {
    auto session = MeshSession::Open(c, std::exchange(callbacks, {}), declared,
                                     [&](const Peers&) { return std::move(live); },
                                     admission->VoucherKeys());
    if (session)
      return session;
  }
  // Open takes the results only on success, and owns even a rejected link.
  void_all = true;
  omc_event_v4 refused{};
  refused.struct_size = sizeof refused;
  refused.type = dropped ? OMC_VOID_ALL_V4 : OMC_REJECTED;
  live.Event(refused);
  return {};
}
}  // namespace Omc::YouGame
