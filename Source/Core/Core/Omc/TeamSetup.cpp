// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/TeamSetup.h"

#include <algorithm>
#include <bit>
#include <string_view>
#include <utility>

#include "Common/Swap.h"
#include "Core/Orca/Games/Brawl/PPlus/TeamRules.h"
#include "omc/hash.h"

namespace Omc
{
namespace
{
void Field(std::vector<u8>& list, u8 key, std::span<const u8> bytes)
{
  list.push_back(key);
  for (int shift = 24; shift >= 0; shift -= 8)
    list.push_back(static_cast<u8>(bytes.size() >> shift));
  list.insert(list.end(), bytes.begin(), bytes.end());
}

std::vector<u8> SetupPrefix(const Peers& peers, const SetupContext& context)
{
  const auto& r = peers.Roster();
  std::vector<u8> roster{r.n_peers, r.n_ports};
  roster.insert(roster.end(), r.port_mask, r.port_mask + r.n_peers);
  for (const auto& row : std::span{r.ports, r.n_ports})
    roster.insert(roster.end(), {row.port, row.peer_id, row.local_seat, row.team_id});

  const auto& p = peers.Policy();
  const u8 policy[]{p.drop_policy, p.queue, p.friends, p.share_replay};
  std::vector<u8> list;
  Field(list, 1, roster);
  Field(list, 2, policy);
  Field(list, 3, context.ticket);
  Field(list, 4, context.transcript);
  return list;
}

void FinishSetup(std::vector<u8>& list, const SetupContext& context, std::span<const u8> record)
{
  Field(list, 5, record);
  std::array<u8, 8> seconds{};
  for (size_t i = 0; i < seconds.size(); ++i)
    seconds[i] = static_cast<u8>(context.start_seconds >> (56 - 8 * i));
  Field(list, 16, seconds);
}
}  // namespace

bool TeamSetup::Admit(const omc_session_v4* session, const omc_config_v4& config,
                      const MeshDeclaration& declared)
{
  omc_status_v4 status{};
  status.struct_size = sizeof status;
  SetupDigest digest;
  if (omc_get_status_v4(session, &status) || status.local_peer != m_peers.LocalPeer() ||
      omc_roster_hash_v4(&m_peers.Roster(), digest.data()) ||
      !std::ranges::equal(digest, status.roster_hash))
    return false;
  // The session's engine release (HELLO field 10) is the declared one exactly. A pool may declare
  // none (the kits' pools), and a private launch states none here (MeshPool::HelloRelease): then
  // the session sends none, and admits only peers that send none.
  const std::string_view release = config.engine_release ? config.engine_release : "";
  if (!config.mode || declared.mode != config.mode || declared.release != release ||
      declared.minimum < 2 || declared.k > 4 || status.roster.n_ports < declared.minimum ||
      status.roster.n_ports > declared.k || declared.max_local < 1 || declared.max_local > 2 ||
      declared.seats != std::ranges::distance(m_peers.LocalSeats()))
    return false;
  // The ticket binds every seat and mask. Apply the declared limit on *every*
  // machine, including a guest with only one local controller.
  for (u8 peer = 0; peer < status.roster.n_peers; ++peer)
    if (static_cast<unsigned>(std::popcount(status.roster.port_mask[peer])) > declared.max_local)
      return false;
  m_admitted = true;
  return true;
}

bool TeamSetup::FreezeAdmitted(u32 seed, std::span<const u8> offered, const Guest* game)
{
  if (!m_admitted || !Complete() || !m_record.empty() || m_peers.IsHost() != offered.empty())
    return false;
  auto record = Orca::UX::TeamRules::Build(m_peers, m_picks, seed, game, offered);
  if (record.empty() || (!offered.empty() && !std::ranges::equal(record, offered)))
    return false;
  m_record = std::move(record);
  return true;
}

bool TeamSetup::Commit(u8 peer, const PortPicks& picks)
{
  if (!m_record.empty() || picks.empty() || !ValidProposal(m_peers, peer, picks) ||
      m_picks.contains(picks.begin()->first))
    return false;
  m_picks.insert(picks.begin(), picks.end());
  return true;
}

bool TeamSetup::Complete() const
{
  return m_picks.size() == m_peers.Roster().n_ports;
}

bool TeamSetup::Freeze(u8 source, u32 seed, const SetupContext& context,
                       std::span<const u8> host_setup, const Guest* game)
{
  if (m_admitted || source != 0 || !m_setup.empty() || !Complete())
    return false;
  auto setup = SetupPrefix(m_peers, context);
  std::span<const u8> offered;
  if (!m_peers.IsHost())
  {
    // Only the host can offer spare files for duplicates. The full SETUP
    // (including the reconstructed record) is still compared below.
    if (host_setup.size() < setup.size() + 5 ||
        !std::ranges::equal(host_setup.first(setup.size()), setup))
      return false;
    const auto field = host_setup.subspan(setup.size());
    const u32 size = Common::swap32(field.data() + 1);
    if (field[0] != 5 || !size || size > field.size() - 5 || size > OMC_BPP0_MAX_SETUP)
      return false;
    offered = field.subspan(5, size);
  }
  auto record = Orca::UX::TeamRules::Build(m_peers, m_picks, seed, game, offered);
  if (record.empty())
    return false;
  FinishSetup(setup, context, record);
  if (!host_setup.empty() && !std::ranges::equal(host_setup, setup))
    return false;

  m_record = std::move(record);
  m_setup = std::move(setup);
  return true;
}

std::optional<SetupDigest> TeamSetup::BarrierHash(std::span<const u8> complete) const
{
  if (m_setup.empty() || !Orca::UX::TeamRules::CheckLoaded(m_record, complete))
    return std::nullopt;

  constexpr std::string_view domain = "omc1 setup";
  omc_sha256_ctx hash;
  omc_sha256_init(&hash);
  omc_sha256_update(&hash, domain.data(), domain.size());
  SetupDigest digest;
  for (const auto bytes : {std::span<const u8>(m_setup), complete})
  {
    omc_sha256(bytes.data(), bytes.size(), digest.data());
    omc_sha256_update(&hash, digest.data(), digest.size());
  }
  omc_sha256_final(&hash, digest.data());
  return digest;
}

ReadyBarrier::ReadyBarrier(const Peers& peers, const Ready& local)
    : m_count(peers.PeerCount()), m_local(peers.LocalPeer()), m_ready(local)
{
  m_seen[m_local] = true;
}

bool ReadyBarrier::Matches(const Ready& value)
{
  // H(A) also covers the start L1. A different start with the same S is a desync.
  if (value.setup != m_ready.setup)
    m_failure = Admission::UpdateRequired;
  else if (value.start_l1 != m_ready.start_l1 && m_failure != Admission::UpdateRequired)
    m_failure = Admission::Desync;
  else if (value.match != m_ready.match)
    m_failure = Admission::UpdateRequired;
  return m_failure == Admission::Waiting;
}

void ReadyBarrier::ReceiveReady(u8 peer, const Ready& ready)
{
  if (peer >= m_count)
    m_failure = Admission::UpdateRequired;
  else if (Matches(ready))
    m_seen[peer] = true;
}

void ReadyBarrier::ReceiveGo(u8 peer, const Ready& go)
{
  if (peer != 0 || m_local == 0)
    m_failure = Admission::UpdateRequired;
  else if (Matches(go))
    m_go = true;
}

bool ReadyBarrier::Unanimous() const
{
  return m_failure == Admission::Waiting &&
         std::all_of(m_seen.begin(), m_seen.begin() + m_count, [](bool seen) { return seen; });
}

std::optional<Ready> ReadyBarrier::TakeGo()
{
  if (m_local != 0 || m_go || !Unanimous())
    return std::nullopt;
  m_go = true;
  return m_ready;
}

Admission ReadyBarrier::Status() const
{
  if (m_failure != Admission::Waiting)
    return m_failure;
  return m_go && Unanimous() ? Admission::Started : Admission::Waiting;
}
}  // namespace Omc
