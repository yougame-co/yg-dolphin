// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Results.h"

#include <algorithm>
#include <bit>
#include <utility>

#include <fmt/format.h>

#include "Common/Swap.h"
#include "Core/Omc/MatchState.h"

namespace Omc
{
std::optional<omc_result_v4> MakeResult(const Peers& peers, const MatchState& state, u32 frame,
                                        u64 hash, bool drawn)
{
  if (state.count > 4 || state.count != peers.Roster().n_ports)
    return std::nullopt;

  omc_result_v4 result{};
  result.struct_size = sizeof(result);
  result.final_frame = frame;
  result.final_l1 = hash;
  result.n_ports = state.count;
  struct Score
  {
    int stocks = 0;
    double damage = 0;
  };
  std::array<Score, 4> scores{};
  std::array<u8, 4> group{};
  u8 groups = 0;
  for (u8 i = 0; i < state.count; ++i)
  {
    const auto& owner = peers.Roster().ports[i];
    const auto& fighter = state.Fighter(i);
    const auto stocks = static_cast<u8>(std::min<u32>(fighter.stocks, 255));
    result.ports[i] = {owner, 1, stocks, fighter.damage};
    u8 j = 0;
    while (j < i && (owner.team_id == OMC_TEAM_NONE ||
                     result.ports[j].owner.team_id != owner.team_id))
      ++j;
    group[i] = j == i ? groups++ : group[j];
    auto& score = scores[group[i]];
    score.stocks += stocks;
    score.damage += std::bit_cast<float>(fighter.damage);
  }
  // Competition ranking. Count better teams once, and each individual once.
  for (u8 i = 0; !drawn && i < state.count; ++i)
  {
    const auto& own = scores[group[i]];
    for (const auto& other : std::span(scores).first(groups))
    {
      if (other.stocks > own.stocks || (other.stocks == own.stocks && other.damage < own.damage))
        ++result.ports[i].placement;
    }
  }
  return result;
}

std::vector<u8> EncodeResult(const omc_result_v4& result)
{
  if (result.struct_size != sizeof(result) || result.n_ports < 2 || result.n_ports > OMC_MAX_PORTS)
    return {};
  std::vector<u8> bytes;
  const auto put = [&](u64 value, int width) {
    for (int i = width - 1; i >= 0; --i)
      bytes.push_back(static_cast<u8>(value >> (8 * i)));
  };
  put(result.final_frame, 4);
  put(result.final_l1, 8);
  bytes.insert(bytes.end(), std::begin(result.inputs_sha256), std::end(result.inputs_sha256));
  put(result.input_hash, 8);
  bytes.push_back(result.n_ports);
  for (const auto& p : std::span(result.ports, result.n_ports))
  {
    const auto& o = p.owner;
    bytes.insert(bytes.end(), {o.port, o.peer_id, o.local_seat, o.team_id, p.placement, p.stocks});
    put(p.damage_bits, 4);
  }
  return bytes;
}

std::optional<omc_result_v4> DecodeResult(const Peers& peers, ResultBytes bytes)
{
  const auto& roster = peers.Roster();
  if (bytes.size() != 53u + 10u * roster.n_ports || bytes[52] != roster.n_ports)
    return std::nullopt;
  omc_result_v4 result{};
  result.struct_size = sizeof(result);
  result.final_frame = Common::swap32(bytes.data());
  result.final_l1 = Common::swap64(bytes.data() + 4);
  std::copy_n(bytes.begin() + 12, 32, result.inputs_sha256);
  result.input_hash = Common::swap64(bytes.data() + 44);
  result.n_ports = roster.n_ports;
  for (u8 i = 0; i < result.n_ports; ++i)
  {
    const auto* row = bytes.data() + 53 + i * 10;
    const auto& owner = roster.ports[i];
    if (row[0] != owner.port || row[1] != owner.peer_id || row[2] != owner.local_seat ||
        row[3] != owner.team_id || row[4] == 0 || row[4] > result.n_ports)
      return std::nullopt;
    for (u8 j = 0; j < i; ++j)
    {
      const auto& prior = result.ports[j];
      if (owner.team_id != OMC_TEAM_NONE && owner.team_id == prior.owner.team_id &&
          row[4] != prior.placement)
        return std::nullopt;
    }
    result.ports[i] = {owner, row[4], row[5], Common::swap32(row + 6)};
  }
  return result;
}

omc_result ProjectResult(const omc_result_v4& result)
{
  omc_result out{};
  if (result.struct_size != sizeof(result) || result.n_ports > OMC_MAX_PORTS)
    return out;
  out.final_frame = result.final_frame;
  out.final_l1 = result.final_l1;
  out.input_hash = result.input_hash;
  for (const auto& p : std::span(result.ports, result.n_ports))
    out.ports[out.n_ports++] = {p.owner.port, p.placement, p.stocks, p.damage_bits};
  return out;
}

std::optional<std::string> VoidLines(std::string_view reason, s64 frame, std::string_view room,
                                     s64 revision)
{
  if ((reason != "drop" && reason != "desync" && reason != "timeout" && reason != "admission") ||
      frame < 0 || revision < 0 || room.size() < 6 || room.size() > 12 ||
      !std::ranges::all_of(room, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); }))
    return std::nullopt;
  return fmt::format("yg {{\"matchVoid\":{{\"reason\":\"{}\",\"frame\":{},\"room\":\"{}\","
                     "\"rev\":{}}}}}\nyg {{\"match\":0}}\n",
                     reason, frame, room, revision);
}

LiveResults::LiveResults(Peers peers, std::string room, s64 revision, Send send, Signal signal,
                         Panel panel)
    : m_peers(peers), m_room(std::move(room)), m_revision(revision), m_send(std::move(send)),
      m_signal(std::move(signal)), m_panel(std::move(panel))
{
  if (m_panel)
    m_panel(m_peers, m_ready);
}

bool LiveResults::Over(const MatchState& state, u32 frame, bool drawn, omc_result_v4* result) const
{
  if (m_closed || !result || result->struct_size != sizeof(*result))
    return false;
  const auto rows = MakeResult(m_peers, state, frame, state.Hash(), drawn);
  if (!rows)
    return false;
  *result = *rows;
  return true;
}

void LiveResults::Event(const omc_event_v4& event)
{
  if (event.struct_size != sizeof(event) || m_closed)
    return;
  if (event.type == OMC_PEER_READY_V4 && event.peer_id < m_peers.PeerCount())
  {
    m_ready |= static_cast<u8>(1u << event.peer_id);
    if (m_panel)
      m_panel(m_peers, m_ready);
    return;
  }
  if (event.type == OMC_START && m_panel)
  {
    m_panel(m_peers, std::nullopt);
    m_panel = {};
  }
  if (event.type == OMC_RESULT)
  {
    m_result = event.result ? EncodeResult(*event.result) : std::vector<u8>{};
    if (!DecodeResult(m_peers, m_result))
    {
      Void("desync", event.frame);
      return;
    }
    m_result_frame = event.frame;
    Submit();
    return;
  }
  if (event.type != OMC_REJECTED && event.type != OMC_VOID_ALL_V4 && event.type != OMC_DESYNC &&
      event.type != OMC_LEFT)
    return;
  const std::string_view text = event.text ? event.text : "";
  std::string_view reason = "drop";
  if (event.type == OMC_REJECTED || event.admission_error || text == "update_required")
    reason = "admission";
  else if (event.type == OMC_DESYNC || text == "desync")
    reason = "desync";
  else if (text == "timeout")
    reason = "timeout";
  Void(reason, event.frame);
}

void LiveResults::Void(std::string_view reason, u32 frame)
{
  m_closed = true;
  if (m_panel)
    m_panel(m_peers, std::nullopt);
  m_verified.reset();
  m_bytes.clear();
  if (const auto lines = VoidLines(reason, frame, m_room, m_revision))
    m_signal(*lines);
  Reported(false);
}

void LiveResults::Reported(bool counted)
{
  if (auto reported = std::exchange(m_reported, {}))
    reported(counted);
}

std::string_view LiveResults::Receipt(ResultBytes bytes, const ReceiptTrust& trust)
{
  if (m_closed || m_verified)
    return "attempt already ended";
  const auto check = VerifyReceipt(bytes, trust, m_peers);
  if (!check.error.empty())
    return check.error;
  m_verified = check;
  m_bytes.assign(bytes.begin(), bytes.end());
  return Submit();
}

std::string_view LiveResults::Submit()
{
  if (!m_verified || m_result.empty())
    return {};
  if (m_result != EncodeResult(m_verified->receipt.result))
  {
    Void("desync", m_result_frame);
    return "receipt disagrees with final result";
  }
  m_closed = true;
  m_submitted = true;
  m_send(m_bytes);
  Reported(true);
  return {};
}

bool LiveResults::WriteRecord(omc_record* record) const
{
  if (!record || !Verified())
    return false;
  const auto& receipt = *Verified();
  const auto projected = ProjectResult(receipt.result);
  const char* mode = m_peers.IsFriends() ? "friends" : m_peers.IsRanked() ? "ranked" : "unranked";
  std::string teams;
  for (const auto& row : std::span(receipt.roster.ports, receipt.roster.n_ports))
    teams += fmt::format("{}{}", teams.empty() ? "" : ",", row.team_id);
  return omc_record_set(record, "mode", receipt.mode) == 0 &&
         omc_record_set(record, "queue", mode) == 0 &&
         omc_record_set(record, "teams", teams.c_str()) == 0 &&
         omc_record_set(record, "share_replay", m_peers.Policy().share_replay ? "1" : "0") == 0 &&
         (projected.n_ports <= 2 || omc_record_set(record, "orca_l1", "1") == 0) &&
         omc_record_set_result(record, &projected) == 0;
}
}  // namespace Omc
