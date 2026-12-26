// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/VirtualScript.h"

#include <algorithm>
#include <charconv>
#include <cstring>

#include <fmt/format.h>

#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Omc/Match.h"
#include "Core/Omc/MatchState.h"
#include "Core/Orca/Games/Brawl/PPlus/TeamRules.h"
#include "omc/hash.h"

namespace Omc
{
namespace
{
constexpr char ROOM[] = "vclock";
constexpr s64 REVISION = 1;

// Public test material, as in the OMC1 vectors. Nothing is loaded from disk.
omc_key TestKey(u8 value)
{
  Digest seed;
  seed.fill(value);
  omc_key key{};
  omc_key_load(&key, seed.data());
  return key;
}

void Field(std::vector<u8>& out, u8 tag, ResultBytes bytes)
{
  out.push_back(tag);
  for (int shift = 24; shift >= 0; shift -= 8)
    out.push_back(static_cast<u8>(bytes.size() >> shift));
  out.insert(out.end(), bytes.begin(), bytes.end());
}

Picks Pick(u8 port)
{
  constexpr u8 characters[]{0, 2, 1, 3};
  Picks pick;
  pick.ready = true;
  pick.character = characters[port];
  pick.stage = 1;  // Battlefield
  return pick;
}

bool Number(const char* key, u32& out)
{
  const auto text = EnvVar(key);
  const auto end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, out);
  return parsed.ec == std::errc{} && parsed.ptr == end;
}
}  // namespace

std::unique_ptr<VirtualScript> VirtualScript::Create()
{
  auto script = std::make_unique<VirtualScript>();
  auto& owners = script->m_owners;
  owners = EnvVar("YG_VCLOCK_SCRIPT");
  u32 seat = 0;
  if (!VirtualLink::Enabled() || EnvVar("YOUGAME_AGENT_TEST") != "1" ||
      (owners != "01" && owners != "0011" && owners != "0012" && owners != "0123") ||
      !Number("OMC_PORT", seat) || seat >= script->Machines() ||
      !Number("YG_VCLOCK_SEED", script->m_seed) || !Number("YG_VCLOCK_LAST", script->m_last) ||
      script->m_last < OMC_BPP0_START_FRAME || script->m_last > 36000 ||
      script->m_last % OMC_BPP0_EVERY ||
      !Number("YG_VCLOCK_DROP", script->m_drop) ||
      (script->m_drop && (script->m_drop < OMC_BPP0_START_FRAME || script->m_drop >= script->m_last)))
    return {};
  script->m_seat = static_cast<u8>(seat);
  return script;
}

PortPicks VirtualScript::PicksFor(const Peers& peers) const
{
  PortPicks picks;
  for (const auto& row : peers.LocalSeats())
    picks.emplace(row.port, Pick(row.port));
  return picks;
}

std::array<u8, OMC_BPP0_PAD_BYTES> VirtualScript::Input(u8 port, u32 frame) const
{
  // Counter-based so a stall or replay cannot consume another random number.
  // Hold a direction for twelve frames and tap attack, special, jump, grab or shield.
  u32 x = m_seed ^ (0x9e3779b9u * (port + 1)) ^ (0x85ebca6bu * (frame / 12));
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  x *= 0x846ca68bu;
  x ^= x >> 16;
  constexpr u16 buttons[]{PAD_BUTTON_A, PAD_BUTTON_A, PAD_BUTTON_B, PAD_BUTTON_X,
                          PAD_TRIGGER_Z, PAD_TRIGGER_L, 0, 0};
  GCPadStatus pad{};
  pad.stickX = x & 1 ? 216 : 40;
  if (x & 2)
    pad.stickX = 128;
  pad.stickY = (x & 12) == 4 ? 60 : 128;
  if (frame % 12 < 3)
  {
    pad.button = buttons[(x >> 4) & 7];
    if (pad.button == PAD_TRIGGER_L)
      pad.triggerLeft = 255;
  }
  return GamePad(pad, DEFAULT_LAYOUT);
}

bool VirtualScript::FillPair(omc_record* record) const
{
  // Feed the original OMC0 recorded-input path from memory, without reference hashes.
  if (!record || m_owners != "01" || m_drop)
    return false;
  auto setup = std::make_unique<omc_bpp0_setup>();
  setup->session_seed = m_seed;
  Orca::UX::TeamRules::FillPlayers(*setup, std::array{Pick(0), Pick(1)}, Pick(0).stage);
  omc_bpp0_rules(setup.get());
  std::vector<u8> bytes(OMC_BPP0_MAX_SETUP);
  const auto length = omc_bpp0_setup_encode(setup.get(), bytes.data(), bytes.size());
  const u8 ports[]{0, 1};
  if (!length || omc_record_set_setup(record, bytes.data(), length) ||
      omc_record_set(record, "mode", OMC_BPP0_1V1) ||
      omc_record_input_format(record, OMC_BPP0_START_FRAME, ports, 2, OMC_BPP0_PAD_BYTES))
    return false;
  for (u32 frame = OMC_BPP0_START_FRAME; frame <= m_last; ++frame)
  {
    const std::array row{Input(0, frame), Input(1, frame)};
    if (omc_record_add_input(record, frame, row.data()))
      return false;
  }
  return true;
}

std::unique_ptr<MeshSession> VirtualScript::Open(VirtualLink& link, const Digest& fingerprint,
                                                 u32 frame_us, u8 prediction)
{
  omc_config_v4 c{};
  c.struct_size = sizeof c;
  c.local_peer = m_seat;
  c.unix_time = 1800000000;
  c.profile = OMC_BPP0_PROFILE;
  c.mode = m_owners.size() == 2 ? "1v1" : "teams";
  c.engine_release = "orca-vclock-test";
  c.first_frame = OMC_BPP0_START_FRAME;
  c.hash_every = OMC_BPP0_EVERY;
  c.frame_us = frame_us;
  c.max_prediction = prediction;
  std::ranges::copy(fingerprint, c.fingerprint);
  const auto offer = fmt::format("vclock:{}:{}:{}", m_owners, m_seed, m_last);
  omc_sha256(offer.data(), offer.size(), c.commit_digest);

  auto& roster = c.roster;
  roster.struct_size = sizeof roster;
  roster.n_peers = static_cast<u8>(Machines());
  roster.n_ports = static_cast<u8>(m_owners.size());
  roster.policy = {OMC_DROP_VOID_ALL, OMC_QUEUE_UNRANKED, 0, 0};
  const auto issuer = TestKey(90);
  std::ranges::copy(issuer.id, c.issuer);
  omc_identity me{};
  me.session = TestKey(40 + m_seat);
  std::memset(me.nonce, 60 + m_seat, sizeof me.nonce);
  c.me = &me;
  omc_ticket ticket{};
  std::strcpy(ticket.matchmaker, "vclock.invalid");
  std::strcpy(ticket.profile, c.profile);
  std::strcpy(ticket.mode, c.mode);
  std::copy_n(issuer.id, sizeof ticket.key_id, ticket.key_id);
  std::copy_n(c.commit_digest, sizeof ticket.id, ticket.id);
  std::ranges::copy(fingerprint, ticket.fingerprint);
  ticket.not_after = c.unix_time + 3600;
  std::array<u8, 4> seats{};
  for (u8 port = 0; port < roster.n_ports; ++port)
  {
    const auto owner = static_cast<u8>(m_owners[port] - '0');
    const auto local = seats[owner]++;
    const auto team = static_cast<u8>(roster.n_ports == 2 ? OMC_TEAM_NONE : port / 2);
    roster.port_mask[owner] |= 1u << port;
    roster.ports[port] = {port, owner, local, team};
    const auto player = TestKey(10 + port);
    auto& row = ticket.seats[ticket.n_seats++];
    row.machine = owner;
    row.seat = local;
    row.team = team;
    std::ranges::copy(player.id, row.player);
    if (owner == m_seat && omc_seat_sign(&me.seats[me.n_seats++], &player, c.profile,
                                          me.session.id, local, ticket.not_after))
      return {};
  }

  // As in libomc's mesh_launch test, keep common fields 1-6 and sign the v4 extension.
  std::vector<u8> bytes(2048);
  const size_t size = omc_ticket_write(&ticket, &issuer, bytes.data(), bytes.size());
  if (size <= 69)
    return {};
  bytes.resize(size - 69);
  std::vector<u8> encoded{roster.n_peers, roster.n_ports};
  encoded.insert(encoded.end(), roster.port_mask, roster.port_mask + roster.n_peers);
  for (const auto& row : std::span(roster.ports, roster.n_ports))
    encoded.insert(encoded.end(), {row.port, row.peer_id, row.local_seat, row.team_id});
  Field(bytes, 7, encoded);
  const auto& p = roster.policy;
  Field(bytes, 8, std::array{p.drop_policy, p.queue, p.friends, p.share_replay});
  Field(bytes, 9, c.commit_digest);
  u8 signature[64];
  if (omc_sign(&issuer, "omc1 ticket", bytes.data(), bytes.size(), signature))
    return {};
  Field(bytes, 15, signature);
  c.ticket = bytes.data();
  c.ticket_len = bytes.size();
  omc_pair_v4 pairs[3]{};
  c.pairs = pairs;
  for (u8 peer = 0; peer < roster.n_peers; ++peer)
  {
    if (peer == m_seat)
      continue;
    auto& pair = pairs[c.n_pairs++];
    pair.peer_id = peer;
    std::memset(pair.pair_secret, 16 * std::min(peer, m_seat) + std::max(peer, m_seat), 32);
  }
  omc_callbacks_v4 io{};
  io.struct_size = sizeof io;
  io.ctx = &link;
  io.send = [](void* ctx, u8 to, const void* data, size_t n) {
    static_cast<VirtualLink*>(ctx)->SendTo(to, data, n);
  };
  io.read = [](void* ctx, u8* from, u8* path, void* data, size_t cap) {
    *path = OMC_PATH_DIRECT;
    return static_cast<VirtualLink*>(ctx)->ReadFrom(from, data, cap);
  };
  MeshDeclaration declared{c.mode, c.engine_release, roster.n_ports, roster.n_ports, 2,
                           seats[m_seat], m_seed};
  auto session = MeshSession::Open(c, io, declared, [this](const Peers& peers) {
    return LiveResults(peers, ROOM, REVISION, [this](ResultBytes receipt) {
      m_duplicate |= !m_receipt.empty();
      m_receipt.assign(receipt.begin(), receipt.end());
    }, [this](std::string_view signal) { m_signals += signal; });
  });
  // Disable automatic delay. Both protocols must consume the same frame-indexed input.
  if (!session || omc_set_delay_v4(session->Handle(), 0))
    return {};
  return session;
}

void VirtualScript::Observe(u32 frame, const MatchState& state, VirtualLink& link)
{
  if (frame == m_drop && !m_partitioned)
  {
    link.Partition();
    m_partitioned = true;
  }
  // Discard the speculative suffix on the first pass after LOAD.
  const size_t index = frame - OMC_BPP0_START_FRAME;
  if (index > m_l1.size() || frame > m_last || state.count != m_owners.size())
  {
    ERROR_LOG_FMT(ROLLBACK, "omc: invalid frame {} after {} rows, {} fighters", frame,
                  m_l1.size(), state.count);
    m_invalid = true;
    return;
  }
  m_l1.resize(index);
  m_l1.push_back(state.Hash());
  if (index == 0)
  {
    for (u8 i = 0; i < state.count; ++i)
    {
      if (!state.Fighter(i).found)
      {
        ERROR_LOG_FMT(ROLLBACK, "omc: missing fighter {} on frame {}", i, frame);
        m_invalid = true;
      }
    }
  }
}

bool VirtualScript::Report(const std::string& path, const omc_record* record,
                           const MeshSession* mesh, u32 equal) const
{
  const auto reject = [](std::string_view why) {
    ERROR_LOG_FMT(ROLLBACK, "omc: script rejected: {}", why);
    return false;
  };
  if (m_invalid || m_duplicate || m_l1.empty() || !record || m_partitioned != (m_drop != 0))
    return reject("invalid trace, duplicate receipt or missing partition");

  // libomc only appends corrected, confirmed inputs. Observe can also contain a
  // predicted suffix when a link times out, so never publish past the recording.
  constexpr u32 first = OMC_BPP0_START_FRAME, every = OMC_BPP0_EVERY;
  u32 start, count;
  u8 ports[OMC_MAX_PORTS]{};
  int players;
  u16 width;
  if (omc_record_inputs(record, &start, &count, ports, &players, &width) || start != first ||
      !count || count > m_l1.size() || players != static_cast<int>(m_owners.size()) ||
      width != OMC_BPP0_PAD_BYTES)
    return reject(fmt::format("inputs first {}, count {}, ports {}, width {}", start, count,
                              players, width));
  const u32 last = first + count - 1;
  const u32 expected = (last - first) / every + 1;
  if (omc_record_hash_count(record) != expected)
    return reject("incomplete recorded checkpoints");

  std::string report;
  const bool voided = !m_signals.empty();
  if (voided)
  {
    if (!mesh || !m_receipt.empty() || mesh->Results().Verified())
      return reject("unexpected void or receipt");
    const auto status = mesh->Status();
    if (m_void_peer >= status.roster.n_peers || m_void_peer == m_seat ||
        status.stats.confirmed != last + 1)
      return reject("missing void peer or incomplete confirmed trace");
    report = fmt::format("void {} {} {} {} {}\n{}", m_seat, m_drop, last, m_void_peer,
                         status.peers[m_void_peer].link_state, m_signals);
  }
  else
  {
    omc_result result{};
    if (m_drop || last != m_last || count != m_l1.size() || omc_record_result(record, &result) ||
        result.final_frame != m_last || result.final_l1 != m_l1.back() ||
        equal != expected)
      return reject(fmt::format("end frame {}, {} L1 rows, {} recorded, {} agreed",
                                result.final_frame, m_l1.size(), omc_record_hash_count(record), equal));
    report = fmt::format("result {} {} {}\nfixture {} {}\n", m_seat, m_last, equal, ROOM, REVISION);
    if (mesh)
    {
      const auto status = mesh->Status();
      if (!mesh->Results().Verified() || m_receipt.empty() || status.roster.n_peers != Machines())
        return reject("missing verified receipt or signer");
      for (u8 i = 0; i < status.roster.n_peers; ++i)
      {
        const auto& peer = status.peers[i];
        if (peer.checks_equal != expected || !peer.signed_result)
          return reject(fmt::format("peer {} agreed {}, signed {}", i, peer.checks_equal,
                                    peer.signed_result));
        report += fmt::format("signed {} {}\n", i, peer.checks_equal);
      }
    }
  }
  for (u32 frame = first; frame <= last; ++frame)
  {
    const u8* row = omc_record_input(record, frame);
    for (u8 port = 0; port < players; ++port)
    {
      if (!row || ports[port] != port ||
          std::memcmp(row + port * width, Input(port, frame).data(), width))
        return reject(fmt::format("wrong input at frame {} port {}", frame, port));
    }
    const u64 hash = m_l1[frame - first];
    report += fmt::format("l1 {} {:016x}", frame, hash);
    if (voided)
      report += " " + Common::BytesToHexString({row, static_cast<size_t>(players) * width});
    if (frame % every == 0)
    {
      u32 at;
      u64 checkpoint;
      if (omc_record_hash_at(record, (frame - first) / every, &at, &checkpoint) ||
          at != frame || hash != checkpoint)
        return reject(fmt::format("wrong checkpoint at frame {}", frame));
      if (voided)
        report += fmt::format(" {:016x}", checkpoint);
    }
    report += '\n';
  }
  if (mesh && !voided && !File::WriteStringToFile(
                  path + ".receipt",
                  {reinterpret_cast<const char*>(m_receipt.data()), m_receipt.size()}))
    return reject("receipt write failed");
  return File::WriteStringToFile(path, report);
}
}  // namespace Omc
