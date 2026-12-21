// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/MeshSession.h"

#include <algorithm>
#include <array>
#include <random>
#include <span>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Common/Swap.h"
#include "Core/Omc/MatchState.h"
#ifdef ORCA_VCLOCK_TEST
#include "Core/Omc/VirtualLink.h"
#endif
#include "Core/Orca/Games/Brawl/PPlus/TeamRules.h"

namespace Omc
{
QuitWait::State QuitWait::Check(const omc_status_v4& status, u32 frame, u64 now)
{
  bool waiting = false;
  for (u8 i = 0; i < status.roster.n_peers; ++i)
  {
    // The local cursor includes completed corrections only.
    const auto& stats = status.stats;
    if (status.peers[i].next_input > frame &&
        (i != status.local_peer || stats.frame - stats.wrong_frames > frame))
      continue;
    waiting = true;
    if (!m_since[i])
      m_since[i] = now;
    if (now - *m_since[i] >= 7'000'000)
      return State::Timeout;
  }
  return waiting ? State::Pending : State::Confirmed;
}

MeshSession::MeshSession(const Peers& peers, omc_callbacks_v4 link)
    : m_peers(peers), m_setup(peers), m_link(link)
{
}

MeshSession::~MeshSession()
{
  omc_session_free_v4(m_session);
  if (m_link.done)
    m_link.done(m_link.ctx);
}

std::unique_ptr<MeshSession> MeshSession::Open(omc_config_v4 c, omc_callbacks_v4 link,
                                               const MeshDeclaration& declared,
                                               const ResultsFactory& results,
                                               std::vector<VoucherKey> voucher_keys)
{
  const auto peers = Peers::FromRoster(c.roster, c.local_peer);
  const std::string_view mode = c.mode ? c.mode : "";
  const bool teams = mode == "teams" || mode == "2v2";
  bool singles = false;
#ifdef ORCA_VCLOCK_TEST
  singles = declared.virtual_seed && mode == "1v1" && c.roster.n_ports == 2;
#endif
  if (!peers || !results || link.struct_size != sizeof link || !link.read || !link.send ||
      (!singles && !teams && mode != "ffa") ||
      (!singles && c.roster.n_ports < 3) || c.roster.n_ports > 4 ||
      (teams && c.roster.n_ports != 4) ||
      std::ranges::any_of(std::span{c.roster.ports, c.roster.n_ports}, [&](const auto& row) {
        return row.port >= c.roster.n_ports ||
               (teams ? row.team_id > 1 : row.team_id != OMC_TEAM_NONE);
      }))
  {
    if (link.done)
      link.done(link.ctx);
    return {};
  }
  auto self = std::unique_ptr<MeshSession>(new MeshSession(*peers, link));
#ifdef ORCA_VCLOCK_TEST
  self->m_virtual_seed = declared.virtual_seed;
#endif
  c.input_schema = OMC_BPP0_INPUT_SCHEMA;
  c.input_bytes = OMC_BPP0_PAD_BYTES;
  c.picks_schema = "brawl-port-picks-v1";
  c.pacing = 1;
  omc_callbacks_v4 cb{};
  cb.struct_size = sizeof cb;
  cb.ctx = self.get();
  cb.send = [](void* ctx, u8 to, const void* bytes, size_t len) {
    auto& session = *static_cast<MeshSession*>(ctx);
    session.CaptureAgreement({static_cast<const u8*>(bytes), len});
    const auto& io = session.m_link;
    io.send(io.ctx, to, bytes, len);
  };
  cb.clean = [](void*, u8, u8* pad, size_t) { omc_bpp0_clean(pad); };
  cb.check_pick = [](void* ctx, const omc_roster_v4*, const omc_pick_v4* pick, int final) -> int {
    return !static_cast<MeshSession*>(ctx)->CheckPick(*pick, final != 0);
  };
  cb.check_setup = [](void* ctx, const omc_roster_v4*, const omc_pick_v4*, size_t,
                      const void* bytes, size_t n, const void* initial, size_t len) -> int {
    return !static_cast<MeshSession*>(ctx)->CheckSetup({static_cast<const u8*>(bytes), n},
                                                       {static_cast<const u8*>(initial), len});
  };
  self->m_session = omc_session_new_v4(&c, &cb);
  if (!self->m_session || !self->m_setup.Admit(self->m_session, c, declared))
    return {};
  // The constructor has verified this ticket against the launcher's key and
  // commit. Freeze these before Live clears the launch storage.
  omc_ticket ticket{};
  if (omc_ticket_read(&ticket, c.ticket, c.ticket_len))
    return {};
  auto& trust = self->m_trust;
  trust.issuer = ticket.matchmaker;
  std::ranges::copy(ticket.key_id, trust.key_id.begin());
  std::ranges::copy(c.issuer, trust.key.begin());
  std::ranges::copy(c.commit_digest, trust.commit.begin());
  trust.voucher_keys = std::move(voucher_keys);
  self->m_results.emplace(results(*peers));
  return self;
}

void MeshSession::CaptureAgreement(ResultBytes packet)
{
  // ABI v4 exposes S in status but H(A) only in the local READY control.
  // OMC1 sections 3-4: header, control sequence, three TLVs, link MAC.
  // READY fits a single fragment. Never learn H(A) from the incoming receipt.
  constexpr size_t prefix = 26 + 4, mac = 8;
  constexpr u8 ready = 4, last = 2;
  if (m_have_agreement || packet.size() != prefix + 13 + 37 + 37 + mac ||
      packet[5] != ready || packet[6] != last || packet[24] != m_peers.LocalPeer())
    return;
  auto fields = packet.subspan(prefix);
  for (u8 key = 1; key <= 3; ++key)
  {
    const size_t length = key == 1 ? 8 : 32;
    if (fields[0] != key || Common::swap32(fields.data() + 1) != length)
      return;
    if (key == 3)
      std::ranges::copy(fields.subspan(5, length), m_trust.agreement.begin());
    fields = fields.subspan(5 + length);
  }
  m_have_agreement = true;
}

bool MeshSession::Finish(const MatchState& state, u32 frame, bool drawn)
{
  omc_result_v4 result{};
  result.struct_size = sizeof result;
  if (!m_results->Over(state, frame, drawn, &result))
    return false;
  // The result this seat signs, for comparing seats and the screen afterwards. A rollback that
  // runs this frame again logs the same line again.
  std::string rows;
  for (const auto& p : std::span(result.ports, result.n_ports))
  {
    rows += fmt::format("{}port {}", rows.empty() ? "" : "; ", p.owner.port);
    if (p.owner.team_id != OMC_TEAM_NONE)
      rows += fmt::format(" team {}", p.owner.team_id);
    rows += fmt::format(" place {} stocks {}", p.placement, p.stocks);
  }
  NOTICE_LOG_FMT(ROLLBACK, "omc1: finishing at frame {}{} (clock {}): {}", frame,
                 drawn ? ", a draw" : "", state.base.timer, rows);
  return !omc_finish_v4(m_session, &result);
}

void MeshSession::Deliver(const omc_event_v4& event)
{
  auto e = event;
  if (e.type == OMC_RESULT && e.result)
    e.frame = e.result->final_frame;
  if (e.type == OMC_VOID_ALL_V4 && !e.frame)
  {
    const auto status = Status();
    e.frame = status.stats.frame;
    if (e.peer_id < status.roster.n_peers && status.peers[e.peer_id].link_state == OMC_LINK_DOWN)
      e.text = "timeout";
  }
  m_results->Event(e);
  if (e.type != OMC_RESULT)
    return;
  size_t size = 0;
  const auto* bytes = static_cast<const u8*>(omc_session_receipt_v4(m_session, &size));
  std::string_view refused = !m_have_agreement ? "no local agreement" :
                             !bytes            ? "no portable receipt" :
                                                 m_results->Receipt({bytes, size}, m_trust);
  if (refused.empty())
  {
    // Public digests, counts and port masks only.
    if (const auto* check = m_results->Checked())
    {
      const auto id = Common::BytesToHexString(std::span(check->receipt.id).first(8));
      NOTICE_LOG_FMT(ROLLBACK,
                     "omc1: group receipt {} verified: {} signers, {} bytes, voucher ports {:#x}, "
                     "attributed {:#x}",
                     id, check->receipt.roster.n_peers, size, check->vouchers, check->attributed);
      // The site checks vouchers itself. This one only loses the account attribution here.
      if (!check->unattributed.empty())
        WARN_LOG_FMT(ROLLBACK, "omc1: group receipt {} stands; a voucher attributes no account: {}",
                     id, check->unattributed);
    }
    return;
  }
  // The reason names the failed check, never a key, a secret or the receipt bytes.
  ERROR_LOG_FMT(ROLLBACK, "omc1: group receipt refused: {} ({} bytes)", refused, size);
  e.type = OMC_DESYNC;
  m_results->Event(e);
}

omc_status_v4 MeshSession::Status() const
{
  omc_status_v4 status{};
  status.struct_size = sizeof status;
  omc_get_status_v4(m_session, &status);
  return status;
}

bool MeshSession::Propose(const PortPicks& picks, bool final)
{
  if (!ValidProposal(m_peers, m_peers.LocalPeer(), picks))
    return false;
  std::vector<u8> bytes;
  for (const auto& [port, pick] : picks)
  {
    const auto row = EncodePicks(pick, port);
    bytes.insert(bytes.end(), row.begin(), row.end());
  }
  const auto submit = final ? omc_propose_v4 : omc_select_v4;
  return submit(m_session, bytes.data(), bytes.size()) == 0;
}

bool MeshSession::CheckPick(const omc_pick_v4& pick, bool final)
{
  // One canonical encoding per owned port, in local-seat order. Reject
  // normalized invalid values, extra bytes and any change of ownership.
  std::span bytes{pick.data, pick.len};
  PortPicks picks;
  for (const auto& row : m_peers.PortsOf(pick.peer_id))
  {
    const auto value = DecodePicks(bytes);
    const auto encoded = EncodePicks(value, row.port);
    if (bytes.size() < encoded.size() || !std::ranges::equal(encoded, bytes.first(encoded.size())))
      return false;
    picks.emplace(row.port, value);
    bytes = bytes.subspan(encoded.size());
  }
  if (!bytes.empty() || !ValidProposal(m_peers, pick.peer_id, picks) ||
      (final && !m_setup.Commit(pick.peer_id, picks)))
    return false;
  if (pick.peer_id != m_peers.LocalPeer())
    for (const auto& [port, value] : picks)
      m_previews[port] = value;
  return true;
}

bool MeshSession::CheckSetup(std::span<const u8> record, std::span<const u8> initial)
{
  // v4 checks T, G, start time and delegations before this callback. Its
  // BARRIER callback also checks S against the entire signed SETUP envelope.
  if (!initial.empty())
    return std::ranges::equal(initial, m_setup.Record()) &&
           Orca::UX::TeamRules::CheckLoaded(initial, record);
  if (m_peers.IsHost())
    return std::ranges::equal(m_setup.Record(), record);
  auto setup = std::make_unique<omc_bpp0_setup>();
  return !omc_bpp0_setup_decode(setup.get(), record.data(), record.size()) &&
         m_setup.FreezeAdmitted(setup->session_seed, record, m_game);
}

std::span<const omc_event_v4> MeshSession::Update(u64 now, const Guest* game)
{
  m_game = game;
  std::array<u8, 1200> packet;
  unsigned limit = 256;
#ifdef ORCA_VCLOCK_TEST
  // The next relay tick requires the entire bounded delivery to have been consumed.
  if (m_virtual_seed)
    limit = VirtualLink::MAX_PACKETS;
#endif
  for (unsigned i = 0; i < limit; ++i)
  {
    u8 from = OMC_NO_PEER, path = 0;
    const auto len = m_link.read(m_link.ctx, &from, &path, packet.data(), packet.size());
    if (!len)
      break;
    if (len <= packet.size())
      omc_receive_v4(m_session, from, path, packet.data(), len, now);
  }
  size_t n = 0;
  const auto* events = omc_update_v4(m_session, now, &n);
  if (m_peers.IsHost() && !m_sent_setup && m_setup.Complete())
  {
    m_sent_setup = true;
#ifdef ORCA_VCLOCK_TEST
    if (m_virtual_seed)
      m_setup.FreezeAdmitted(*m_virtual_seed, {}, game);
    else
#endif
      m_setup.FreezeAdmitted(std::random_device{}(), {}, game);
    const auto& record = m_setup.Record();
    // An empty record makes v4 send a group admission refusal.
    omc_setup_v4(m_session, record.data(), record.size());
  }
  m_game = nullptr;
  for (const auto& event : std::span{events, n})
  {
    Deliver(event);
    if (event.type == OMC_RESULT && m_results->Verified())
      m_completed = now;
  }
  return {events, n};
}

bool MeshSession::ApplyBarrier(const Guest& game, bool* wrote) const
{
  // The library publishes this record only after checking the barrier.
  const auto* record = omc_session_record_v4(m_session);
  if (!record)
    return false;
  size_t len = 0;
  const auto* data = omc_record_setup(record, &len);
  return data && m_setup.WriteLoaded(game, {data, len}, wrote);
}

void MeshSession::Leave(u64 now, bool timeout)
{
  omc_leave_v4(m_session);
  size_t n = 0;
  const auto* events = omc_update_v4(m_session, now, &n);
  for (auto event : std::span{events, n})
  {
    if (timeout && event.type == OMC_VOID_ALL_V4)
      event.text = "timeout";
    Deliver(event);
  }
}
}  // namespace Omc
