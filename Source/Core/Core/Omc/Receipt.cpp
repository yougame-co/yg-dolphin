// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Results.h"

#include <algorithm>
#include <array>
#include <limits>

#include "Common/Swap.h"
#include "omc/hash.h"
#include "omc/identity.h"

namespace Omc
{
namespace
{
using Bytes = ResultBytes;

// Consume exactly the expected field. No sorting, skipping or deduplication.
// Every field in the portable format is nonempty.
struct Fields
{
  Bytes rest;
  Bytes Take(u8 key)
  {
    if (rest.size() < 5 || rest[0] != key)
      return {};
    const u32 size = Common::swap32(rest.data() + 1);
    if (!size || size > rest.size() - 5)
      return {};
    const auto field = rest.subspan(5, size);
    rest = rest.subspan(5 + size);
    return field;
  }
};

Digest Hash(Bytes bytes)
{
  Digest digest;
  omc_sha256(bytes.data(), bytes.size(), digest.data());
  return digest;
}

std::string_view Text(Bytes bytes)
{
  return bytes.empty() ? std::string_view{} :
                         std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

bool CopyID(Bytes value, char (&id)[64])
{
  if (value.empty() || value.size() >= sizeof(id) ||
      !std::ranges::all_of(value, [](u8 c) { return c >= 0x20 && c <= 0x7e; }))
    return false;
  std::ranges::copy(value, id);
  return true;
}

bool Matches(const Peers& peers, Bytes roster, Bytes policy)
{
  const auto& r = peers.Roster();
  const auto& p = r.policy;
  if (roster.size() != 2u + r.n_peers + 4u * r.n_ports || roster[0] != r.n_peers ||
      roster[1] != r.n_ports || !std::equal(r.port_mask, r.port_mask + r.n_peers, roster.begin() + 2) ||
      !std::ranges::equal(policy, std::array{p.drop_policy, p.queue, p.friends, p.share_replay}))
    return false;
  roster = roster.subspan(2 + r.n_peers);
  for (const auto& o : std::span(r.ports, r.n_ports))
  {
    if (!std::ranges::equal(roster.first(4), std::array{o.port, o.peer_id, o.local_seat, o.team_id}))
      return false;
    roster = roster.subspan(4);
  }
  return true;
}

bool CheckTicket(Bytes ticket, const ReceiptTrust& trust, Bytes roster, Bytes policy, u64 start,
                 omc_receipt_v4& out)
{
  Fields t{ticket};
  if (ticket.empty() || ticket.size() > 16384)
    return false;
  const auto issuer = Text(t.Take(1));
  if (!trust.Matches(issuer, t.Take(2)) || t.Take(3).size() != 16)
    return false;
  const auto game = t.Take(4);
  const std::string_view profile = out.profile;
  if (game.size() <= 33 + profile.size() ||
      !std::ranges::equal(game.first(32), out.signers[0].fingerprint) ||
      Text(game.subspan(32, profile.size())) != profile || game[32 + profile.size()] != 0 ||
      Text(game.subspan(33 + profile.size())) != out.mode)
    return false;
  for (u8 i = 0; i < out.roster.n_ports; ++i)
  {
    const auto seat = t.Take(5);
    const auto& o = out.roster.ports[i];
    if (seat.size() != 35 || seat[0] != o.peer_id || seat[1] != o.local_seat || seat[2] != o.team_id)
      return false;
    std::ranges::copy(seat.subspan(3), out.players[i]);
  }
  const auto expiry = t.Take(6);
  if (expiry.size() != 8 || Common::swap64(expiry.data()) < start ||
      !std::ranges::equal(t.Take(7), roster) || !std::ranges::equal(t.Take(8), policy) ||
      !std::ranges::equal(t.Take(9), trust.commit))
    return false;
  const size_t signed_size = ticket.size() - t.rest.size();
  const auto signature = t.Take(15);
  return signature.size() == 64 && t.rest.empty() &&
         omc_verify(trust.key.data(), "omc1 ticket", ticket.data(), signed_size, signature.data()) == 0;
}

// OMC1 §6 and IDENTITY.md: the receipt ID ends before the vouchers, and each peer attaches only
// its own. A voucher attributes its port's account only if it names that port's ticket player
// and this profile and verifies under a pinned issuer key at the recorded start. The site that
// issued it checks every voucher again on its own, so one that fails here only attributes
// nothing; it never refuses the all-peer-signed result. Returns the failed check, or empty.
std::string_view CheckVoucher(Bytes field, const ReceiptTrust& trust, u64 start,
                              const omc_receipt_v4& out)
{
  const auto bytes = field.subspan(1);
  omc_voucher v{};
  if (bytes.empty() || omc_voucher_read(&v, bytes.data(), bytes.size()) || !v.subject[0])
    return "unreadable voucher";
  if (std::string_view(v.profile) != out.profile)
    return "voucher for another profile";
  u8 row = 0;
  while (row < out.roster.n_ports && out.roster.ports[row].port != field[0])
    ++row;
  if (row == out.roster.n_ports || !std::ranges::equal(out.players[row], v.player))
    return "voucher for another port's player";
  const auto key = std::ranges::find_if(trust.voucher_keys, [&](const VoucherKey& candidate) {
    return candidate.issuer == v.issuer && std::ranges::equal(candidate.key_id, v.key_id);
  });
  if (key == trust.voucher_keys.end())
    return "voucher issuer or key not pinned";
  // The start is the host's clock, the dates the site's.
  if (start < v.not_before || start > v.not_after)
    return "voucher not valid at the match start";
  if (omc_voucher_check(bytes.data(), bytes.size(), key->key.data(), start))
    return "voucher signature";
  return {};
}
}  // namespace

// D0 declares omc_receipt_read_v4 but ships no implementation. Keep the
// portable reader here and delegate all cryptography to libomc.
ReceiptCheck VerifyReceipt(ResultBytes bytes, const ReceiptTrust& trust, const Peers& peers)
{
  Fields portable{bytes};
  const auto agreement = portable.Take(1);
  const auto body = portable.Take(2);
  Fields a{agreement};
  omc_receipt_v4 out{};
  out.struct_size = sizeof(out);
  const auto format = a.Take(1);
  if (format.size() != 1 || format[0] != 2 || !CopyID(a.Take(2), out.profile) ||
      !CopyID(a.Take(3), out.mode))
    return {"invalid agreement"};
  const auto roster = a.Take(4);
  const auto policy = a.Take(5);
  if (!Matches(peers, roster, policy))
    return {"roster or policy mismatch"};
  out.roster = peers.Roster();
  std::ranges::copy(Hash(roster), out.roster_hash);
  const auto ticket_hash = a.Take(6);
  if (ticket_hash.size() != 32 || a.Take(7).size() != 32)
    return {"invalid ticket or transcript digest"};
  const auto setup = a.Take(8);
  const auto time = a.Take(9);
  if (setup.size() != 32 || time.size() != 8 || a.Take(10).size() != 8)
    return {"invalid setup or start"};
  const u64 start = Common::swap64(time.data());
  if (!start || Hash(agreement) != trust.agreement)
    return {"wrong attempt"};
  std::ranges::copy(ticket_hash, out.ticket_hash);
  std::ranges::copy(setup, out.setup_hash);
  std::copy_n(trust.agreement.begin(), sizeof(out.match_id), out.match_id);
  auto signers = std::span(out.signers, out.roster.n_peers);
  for (u8 i = 0; i < signers.size(); ++i)
  {
    const auto peer = a.Take(11);
    if (peer.size() != 81 || peer[0] != i)
      return {"invalid signer order"};
    auto& signer = signers[i];
    signer.peer_id = i;
    std::ranges::copy(peer.subspan(1, 32), signer.session_key);
    std::ranges::copy(peer.subspan(33, 16), signer.nonce);
    std::ranges::copy(peer.subspan(49), signer.fingerprint);
    for (const auto& other : signers.first(i))
    {
      if (std::ranges::equal(other.session_key, signer.session_key))
        return {"duplicate session key"};
    }
  }
  const auto minor = a.Take(12);
  const auto group = a.Take(13);
  if (minor.size() != 1 || minor[0] > OMC_WIRE_MINOR_V4 || !a.rest.empty() ||
      (!group.empty() && group.size() != 32))
    return {"invalid minor or group"};
  for (const auto& signer : signers)
  {
    if (group.empty() && !std::ranges::equal(signer.fingerprint, signers[0].fingerprint))
      return {"different fingerprints"};
  }
  const auto result = DecodeResult(peers, body);
  if (!result)
    return {"invalid result coverage or placement"};
  out.result = *result;
  std::array<Bytes, OMC_MAX_PORTS> delegations;
  for (u8 i = 0; i < out.roster.n_ports; ++i)
    delegations[i] = portable.Take(3);
  const auto ticket = portable.Take(4);
  if (!std::ranges::equal(Hash(ticket), ticket_hash) ||
      !CheckTicket(ticket, trust, roster, policy, start, out))
    return {"untrusted or mismatched ticket"};
  for (u8 i = 0; i < out.roster.n_ports; ++i)
  {
    const auto field = delegations[i];
    const auto& o = out.roster.ports[i];
    if (field.size() != 73 || field[0] != o.port)
      return {"missing or unordered delegation"};
    omc_seat seat{};
    std::ranges::copy(out.players[i], seat.player);
    seat.not_after = Common::swap64(field.data() + 1);
    std::ranges::copy(field.subspan(9), seat.delegation);
    if (omc_seat_check(&seat, out.profile, signers[o.peer_id].session_key, o.local_seat, start))
      return {"expired or invalid delegation"};
  }
  std::vector<u8> message(trust.agreement.begin(), trust.agreement.end());
  message.insert(message.end(), body.begin(), body.end());
  for (auto& signer : signers)
  {
    const auto field = portable.Take(5);
    if (field.size() != 65 || field[0] != signer.peer_id)
      return {"missing, duplicate or unordered signature"};
    std::ranges::copy(field.subspan(1), signer.signature);
    if (omc_verify(signer.session_key, "omc1 result", message.data(), message.size(), signer.signature))
      return {"invalid peer signature"};
  }
  std::ranges::copy(Hash(bytes.first(bytes.size() - portable.rest.size())), out.id);
  ReceiptCheck check{{}, out};
  // Only the voucher list's structure can refuse the receipt: a field other than 16, or one
  // that is out of order or an identical duplicate.
  Bytes previous;
  while (!portable.rest.empty())
  {
    const auto voucher = portable.Take(16);
    if (voucher.empty() || !std::ranges::lexicographical_compare(previous, voucher))
      return {"malformed, duplicate or unordered voucher"};
    previous = voucher;
    const auto port = static_cast<u8>(voucher[0] < 8 ? 1u << voucher[0] : 0u);
    check.vouchers |= port;
    if (const auto failed = CheckVoucher(voucher, trust, start, out); failed.empty())
      check.attributed |= port;
    else if (check.unattributed.empty())
      check.unattributed = failed;
  }
  return check;
}

std::vector<u8> AssembleReceipt(const Peers& peers, const ReceiptTrust& trust, ResultBytes agreement,
                                const omc_result_v4& result,
                                std::span<const ResultBytes> delegations, ResultBytes ticket,
                                std::span<const omc_signer_v4> signers,
                                std::span<const ResultBytes> vouchers)
{
  std::vector<u8> bytes;
  const auto add = [&](u8 key, Bytes data) {
    if (data.empty() || data.size() > std::numeric_limits<u32>::max())
      return false;
    bytes.push_back(key);
    for (int shift : {24, 16, 8, 0})
      bytes.push_back(static_cast<u8>(data.size() >> shift));
    bytes.insert(bytes.end(), data.begin(), data.end());
    return true;
  };
  if (!add(1, agreement) || !add(2, EncodeResult(result)) || delegations.size() != result.n_ports ||
      signers.size() != peers.PeerCount())
    return {};
  for (const auto field : delegations)
  {
    if (field.size() != 73 || !add(3, field))
      return {};
  }
  if (!add(4, ticket))
    return {};
  for (const auto& signer : signers)
  {
    std::array<u8, 65> field{signer.peer_id};
    std::ranges::copy(signer.signature, field.begin() + 1);
    add(5, field);
  }
  for (const auto field : vouchers)
  {
    if (!add(16, field))
      return {};
  }
  if (!VerifyReceipt(bytes, trust, peers).error.empty())
    return {};
  return bytes;
}
}  // namespace Omc
