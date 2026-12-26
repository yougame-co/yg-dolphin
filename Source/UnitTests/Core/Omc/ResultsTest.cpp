// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Results.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gtest/gtest.h>
#include <imgui.h>

#include "Common/ScopeGuard.h"
#include "Common/Swap.h"
#include "Core/Omc/JoinPanel.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Omc/MatchState.h"
#include "Core/Omc/TeamMenu.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/Controllers.h"
#include "Core/Orca/UX/DialogInput.h"
#include "Core/Orca/UX/Kit.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Orca/UX/TextEntry.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "omc/hash.h"

namespace
{
using namespace Omc;
using Bytes = std::span<const u8>;

Peers Lineup(bool teams, u8 count = 4)
{
  omc_roster_v4 r{};
  r.struct_size = sizeof(r);
  r.n_peers = r.n_ports = count;
  r.policy.friends = 1;
  for (u8 i = 0; i < count; ++i)
  {
    r.ports[i] = {i, i, 0, static_cast<u8>(teams ? i % 2 : OMC_TEAM_NONE)};
    r.port_mask[i] = 1 << i;
  }
  return Peers::FromRoster(r, 1).value();
}

TEST(OmcResults, LegacyRecordBytes)
{
  for (const std::string name : {"fox-marth", "zelda-sheik-fox"})
  {
    SCOPED_TRACE(name);
    std::ifstream file(std::string(OMC1_VECTORS "/../brawl-pplus@0/") + name + ".omr",
                       std::ios::binary);
    ASSERT_TRUE(file);
    const std::vector<u8> bytes(std::istreambuf_iterator<char>{file}, {});
    std::unique_ptr<omc_record, decltype(&omc_record_free)> record(
        omc_record_load(bytes.data(), bytes.size()), omc_record_free);
    ASSERT_TRUE(record);
    u8* saved = nullptr;
    size_t size = 0;
    ASSERT_EQ(omc_record_save(record.get(), &saved, &size), 0);
    EXPECT_TRUE(std::ranges::equal(bytes, Bytes(saved, size)));
    omc_free(saved);
  }
}

TEST(OmcResults, TeamStageUsesFinalChoicesInPeerOrder)
{
  auto roster = Lineup(true).Roster();
  PortPicks picks;
  const auto peers = Lineup(true);
  EXPECT_EQ(JoinPanel::TeamStageLine(peers, picks), "P1 picks the stage");
  picks[1].stage = 31;
  EXPECT_EQ(JoinPanel::TeamStageLine(peers, picks), "P1 picks the stage");
  picks[0].stage = 6;
  EXPECT_EQ(JoinPanel::TeamStageLine(peers, picks), "Bowser's Castle");
  picks[0].stage = NO_STAGE;
  EXPECT_EQ(JoinPanel::TeamStageLine(peers, picks), "Fountain of Dreams");
  picks[1].stage = NO_STAGE;
  EXPECT_EQ(JoinPanel::TeamStageLine(peers, picks), "P3 picks the stage");
  picks[2].stage = NO_STAGE;
  EXPECT_EQ(JoinPanel::TeamStageLine(peers, picks), "P4 picks the stage");
  picks[3].stage = NO_STAGE;
  EXPECT_EQ(JoinPanel::TeamStageLine(peers, picks), "Battlefield");
  picks[3].stage = 17;
  EXPECT_TRUE(JoinPanel::TeamStageLine(peers, picks).empty());
  std::swap(roster.ports[0].peer_id, roster.ports[2].peer_id);
  std::swap(roster.port_mask[0], roster.port_mask[2]);
  const auto reordered = Peers::FromRoster(roster, 1);
  ASSERT_TRUE(reordered);
  EXPECT_EQ(JoinPanel::TeamStageLine(*reordered, {}), "P3 picks the stage");
}

TEST(OmcResults, TeamWinnerNeedsLocalReceiptAndALateVoidReplacesIt)
{
  using JoinPanel::TeamResultLine;
  EXPECT_TRUE(TeamResultLine(nullptr, false).empty());
  omc_receipt_v4 receipt{};
  auto& result = receipt.result;
  result.n_ports = 4;
  for (u8 i = 0; i < 4; ++i)
  {
    result.ports[i].owner.team_id = i % 2;
    result.ports[i].placement = i % 2 ? 3 : 1;
  }
  EXPECT_EQ(TeamResultLine(&receipt, false), "Red team wins");
  for (auto& row : result.ports)
    row.placement = row.owner.team_id ? 1 : 2;
  EXPECT_EQ(TeamResultLine(&receipt, false), "Blue team wins");
  EXPECT_EQ(TeamResultLine(&receipt, true), "This match doesn't count");
  for (auto& row : result.ports)
    row.placement = 1;
  EXPECT_EQ(TeamResultLine(&receipt, false), "No contest");
  result.ports[0].placement = 2;
  EXPECT_TRUE(TeamResultLine(&receipt, false).empty());
  result.ports[0].owner.team_id = OMC_TEAM_NONE;
  EXPECT_TRUE(TeamResultLine(&receipt, false).empty());
}

TEST(OmcResults, TeamsAndFfaRoundTrip)
{
  MatchState state{};
  state.count = 4;
  for (u8 i = 0; i < 4; ++i)
  {
    state.Fighter(i).stocks = i == 3 ? 1 : 2;
    state.Fighter(i).damage = std::bit_cast<u32>(i == 0 ? 5.f : 10.f);
  }
  for (bool teams : {true, false})
  {
    const Peers peers = Lineup(teams);
    auto result = MakeResult(peers, state, 123, state.Hash(), false);
    ASSERT_TRUE(result);
    LiveResults live(peers, "room23", 77, [](Bytes) { FAIL(); }, [](std::string_view) { FAIL(); });
    omc_result_v4 over{};
    over.struct_size = sizeof(over);
    ASSERT_TRUE(live.Over(state, 123, false, &over));
    EXPECT_EQ(EncodeResult(over), EncodeResult(*result));
    ASSERT_TRUE(live.Over(state, 123, true, &over));
    for (const auto& row : std::span(over.ports, over.n_ports))
      EXPECT_EQ(row.placement, 1);
    result->input_hash = 9876;
    result->inputs_sha256[31] = 42;
    auto encoded = EncodeResult(*result);
    ASSERT_EQ(encoded.size(), 93u);
    const auto decoded = DecodeResult(peers, encoded);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(EncodeResult(*decoded), encoded);
    EXPECT_EQ(decoded->final_l1, state.Hash());
    EXPECT_EQ(decoded->final_frame, 123u);
    EXPECT_EQ(decoded->input_hash, 9876u);
    EXPECT_EQ(decoded->inputs_sha256[31], 42);
    const auto projected = ProjectResult(*decoded);
    for (u8 i = 0; i < 4; ++i)
    {
      const auto& p = decoded->ports[i];
      EXPECT_EQ(p.owner.port, i);
      EXPECT_EQ(p.owner.team_id, teams ? i % 2 : OMC_TEAM_NONE);
      EXPECT_EQ(p.placement, (teams ? "1212" : "1224")[i] - '0');
      EXPECT_EQ(projected.ports[i].placement, p.placement);
      EXPECT_EQ(p.damage_bits, state.Fighter(i).damage);
    }
    encoded[53 + 4] = 0;
    EXPECT_FALSE(DecodeResult(peers, encoded));
    encoded[53 + 4] = 1;
    encoded[53 + 3] ^= 1;
    EXPECT_FALSE(DecodeResult(peers, encoded));
  }
}

TEST(OmcResults, UnversionedMultiplayerKeepsLegacyCheckpoints)
{
  const std::array<u8, 4> ports{0, 1, 2, 3};
  using Record = std::unique_ptr<omc_record, decltype(&omc_record_free)>;
  for (u8 n : std::array<u8, 2>{3, 4})
  {
    Record original(omc_record_new(), omc_record_free);
    Record replay(omc_record_new(), omc_record_free);
    ASSERT_EQ(omc_record_input_format(original.get(), 120, ports.data(), n, OMC_BPP0_PAD_BYTES), 0);
    const auto slots = ReplayL1Slots(original.get(), n);
    ASSERT_TRUE(slots);
    MatchState state{};
    state.count = std::min(n, *slots);
    for (u32 frame : {120u, 150u})
    {
      for (u8 i = 0; i < n; ++i)
        state.Fighter(i).damage = frame + i;
      ASSERT_EQ(omc_record_add_hash(original.get(), frame, omc_bpp0_l1_hash(&state.base)), 0);
      ASSERT_EQ(omc_record_add_hash(replay.get(), frame, state.Hash()), 0);
    }
    omc_compare comparison{};
    EXPECT_EQ(omc_record_compare(original.get(), replay.get(), &comparison), 0);
    EXPECT_EQ(comparison.compared_hashes, 2u);
    ASSERT_TRUE(SetProofFormat(replay.get(), 120, Bytes(ports).first(n), *slots));
    omc_proof_column column;
    u32 offset;
    ASSERT_EQ(omc_record_proof_column(replay.get(), std::size(omc_bpp0_proof_columns), &column,
                                      &offset), 0);
    EXPECT_EQ(offset, u32{OMC_BPP0_PROOF_BYTES});
    EXPECT_STREQ(column.name, "p0.mem.entry");
  }
}

TEST(OmcResults, VersionedProofAndLegacyL1)
{
  MatchState state{};
  state.count = 2;
  state.Fighter(1).stocks = 3;
  EXPECT_EQ(state.Hash(), omc_bpp0_l1_hash(&state.base));
  std::array<u8, OMC_BPP0_PROOF_BYTES> original{};
  omc_bpp0_proof_row(&state.base, original.data());
  EXPECT_TRUE(std::ranges::equal(state.Proof(), original));
  for (u8 n : std::array<u8, 2>{3, 4})
  {
    state.count = n;
    auto before = state.Hash();
    state.Fighter(n - 1).damage = 67;
    EXPECT_NE(before, state.Hash());
    const auto proof = state.Proof();
    ASSERT_EQ(proof.size(), 23u + 22u * n);
    EXPECT_EQ(proof[0], 1);
    EXPECT_EQ(proof[1], n);
    const std::array<u8, 4> ports = {0, 1, static_cast<u8>(n == 3 ? 3 : 2), 3};
    using Record = std::unique_ptr<omc_record, decltype(&omc_record_free)>;
    Record r(omc_record_new(), omc_record_free);
    ASSERT_EQ(omc_record_set(r.get(), "orca_l1", "1"), 0);
    ASSERT_EQ(ReplayL1Slots(r.get(), n), n);
    ASSERT_TRUE(SetProofFormat(r.get(), 120, Bytes(ports).first(n), n));
    std::vector<u8> row(proof.begin(), proof.end());
    u32 first, frames, width;
    int columns;
    ASSERT_EQ(omc_record_proof_info(r.get(), &first, &frames, &columns, &width), 0);
    ASSERT_GT(width, row.size());
    row.resize(width);
    ASSERT_EQ(omc_record_add_proof(r.get(), 120, row.data()), 0);
    u8* saved;
    size_t len;
    ASSERT_EQ(omc_record_save(r.get(), &saved, &len), 0);
    Record loaded(omc_record_load(saved, len), omc_record_free);
    omc_free(saved);
    ASSERT_TRUE(loaded);
    const auto* data = omc_record_proof(loaded.get(), 120);
    ASSERT_NE(data, nullptr);
    EXPECT_TRUE(std::ranges::equal(row, Bytes(data, width)));
    omc_proof_column column;
    u32 offset;
    ASSERT_EQ(omc_record_proof_column(loaded.get(), 8 + 7 * (n - 1) + 2, &column, &offset), 0);
    EXPECT_STREQ(column.name, "p3.damage");
    EXPECT_EQ(Common::swap32(data + offset), 67u);
  }
}

std::vector<u8> Unhex(std::string_view text)
{
  std::vector<u8> bytes;
  while (text.size() >= 2)
  {
    u8 value;
    auto [end, ec] = std::from_chars(text.data(), text.data() + 2, value, 16);
    if (ec != std::errc{} || end != text.data() + 2)
      return {};
    bytes.push_back(value);
    text.remove_prefix(2);
  }
  return text.empty() ? bytes : std::vector<u8>{};
}

std::vector<Bytes> FieldsOf(Bytes data, u8 key)
{
  std::vector<Bytes> result;
  while (data.size() >= 5)
  {
    const auto size = Common::swap32(data.data() + 1);
    if (size > data.size() - 5)
      return {};
    if (data.front() == key)
      result.push_back(data.subspan(5, size));
    data = data.subspan(5 + size);
  }
  return result;
}

void CheckAssembly(Bytes bytes, const omc_receipt_v4& verified, const ReceiptTrust& trust)
{
  const auto agreement = FieldsOf(bytes, 1);
  const auto ticket = FieldsOf(bytes, 4);
  ASSERT_EQ(agreement.size(), 1u);
  ASSERT_EQ(ticket.size(), 1u);
  const auto peers = Peers::FromRoster(verified.roster, 0).value();
  const auto body = EncodeResult(verified.result);
  std::vector<u8> message(trust.agreement.begin(), trust.agreement.end());
  message.insert(message.end(), body.begin(), body.end());
  // Simulate the independent signers using the public D0 test fixtures.
  std::vector<omc_signer_v4> signers(peers.PeerCount());
  for (u8 i = 0; i < peers.PeerCount(); ++i)
  {
    Digest seed;
    seed.fill(40 + i);
    omc_key session;
    omc_key_load(&session, seed.data());
    signers[i].peer_id = i;
    ASSERT_EQ(omc_sign(&session, "omc1 result", message.data(), message.size(), signers[i].signature),
              0);
  }
  const auto assemble = [&] {
    return AssembleReceipt(peers, trust, agreement[0], verified.result, FieldsOf(bytes, 3),
                           ticket[0], signers, FieldsOf(bytes, 16));
  };
  EXPECT_TRUE(std::ranges::equal(assemble(), bytes));
  signers.back().signature[0] ^= 1;
  EXPECT_TRUE(assemble().empty());
  signers.pop_back();
  EXPECT_TRUE(assemble().empty());
}

TEST(OmcResults, PacketTraces)
{
  for (const std::string name : {"1+1", "2+1", "2+2", "2+1+1", "4x1"})
  {
    SCOPED_TRACE(name);
    std::ifstream file(std::string(OMC1_VECTORS "/") + name + ".txt");
    std::string label, hex;
    std::vector<u8> receipt, id;
    while (file >> label >> hex)
    {
      if (label == "COMPLETE")
        receipt = Unhex(hex);
      if (label == "RECEIPT_ID")
        id = Unhex(hex);
    }
    ASSERT_FALSE(receipt.empty());
    const Bytes a = FieldsOf(receipt, 1).at(0);
    const auto peers = Peers::Parse(FieldsOf(a, 4).at(0), FieldsOf(a, 5).at(0), 0);
    ASSERT_TRUE(peers);
    ReceiptTrust trust{};
    trust.issuer = "pool.example";
    Digest seed;
    seed.fill(90);
    omc_key issuer;
    omc_key_load(&issuer, seed.data());
    std::ranges::copy(issuer.id, trust.key.begin());
    std::copy_n(issuer.id, 8, trust.key_id.begin());
    omc_sha256(name.data(), name.size(), trust.commit.data());
    omc_sha256(a.data(), a.size(), trust.agreement.data());
    const auto check = VerifyReceipt(receipt, trust, *peers);
    ASSERT_TRUE(check.error.empty()) << check.error;
    EXPECT_TRUE(std::ranges::equal(check.receipt.id, id));
    CheckAssembly(receipt, check.receipt, trust);
    EXPECT_EQ(peers->IsRanked(), name == "4x1");
    EXPECT_EQ(peers->IsFriends(), name == "2+1" || name == "2+2");
    std::vector<u8> sent;
    LiveResults live(*peers, "", 0, [&](Bytes data) { sent.assign(data.begin(), data.end()); },
                     [](std::string_view) { FAIL(); });
    ASSERT_TRUE(live.Receipt(receipt, trust).empty());
    EXPECT_TRUE(sent.empty());
    omc_event_v4 event{};
    event.struct_size = sizeof(event);
    event.type = OMC_RESULT;
    event.result = &check.receipt.result;
    live.Event(event);
    EXPECT_EQ(sent, receipt);
    std::unique_ptr<omc_record, decltype(&omc_record_free)> record(omc_record_new(), omc_record_free);
    ASSERT_TRUE(live.WriteRecord(record.get()));
    EXPECT_STREQ(omc_record_get(record.get(), "queue"),
                 peers->IsFriends() ? "friends" : peers->IsRanked() ? "ranked" : "unranked");
    omc_result projected{};
    ASSERT_EQ(omc_record_result(record.get(), &projected), 0);
    EXPECT_EQ(projected.n_ports, peers->Roster().n_ports);
    trust.agreement[0] ^= 1;
    EXPECT_FALSE(VerifyReceipt(receipt, trust, *peers).error.empty());
  }
}

ReceiptTrust RoomTrust()
{
  ReceiptTrust trust{};
  trust.issuer = "rooms.example";
  std::array<u8, 32> seed;
  seed.fill(91);  // Public synthetic fixture from OMC1 section 10.
  omc_key issuer;
  omc_key_load(&issuer, seed.data());
  std::ranges::copy(issuer.id, trust.key.begin());
  std::copy_n(issuer.id, 8, trust.key_id.begin());
  trust.voucher_keys.push_back({trust.issuer, trust.key_id, trust.key});
  return trust;
}

std::vector<u8> PrivateRoomReceipt(ReceiptTrust& trust)
{
  std::ifstream file(OMC1_VECTORS "/receipt-cases.txt");
  std::string kind, name, hex;
  while (file >> kind >> name >> hex)
  {
    if (name != "private_room")
      continue;
    const auto bytes = Unhex(hex);
    if (kind == "OFFER")
      omc_sha256(bytes.data(), bytes.size(), trust.commit.data());
    if (kind == "ACCEPT")
    {
      const auto agreement = FieldsOf(bytes, 1).at(0);
      omc_sha256(agreement.data(), agreement.size(), trust.agreement.data());
      return bytes;
    }
  }
  return {};
}

TEST(OmcResults, ReceiptRequiresPinnedTicketIssuerAndKeyId)
{
  auto trust = RoomTrust();
  const auto bytes = PrivateRoomReceipt(trust);
  const auto peers = Lineup(true);
  ASSERT_TRUE(VerifyReceipt(bytes, trust, peers).error.empty());
  const auto issuer = trust.issuer;
  trust.issuer = "other.example";
  EXPECT_EQ(VerifyReceipt(bytes, trust, peers).error, "untrusted or mismatched ticket");
  trust.issuer = issuer;
  trust.key_id[0] ^= 1;
  EXPECT_EQ(VerifyReceipt(bytes, trust, peers).error, "untrusted or mismatched ticket");
}

TEST(OmcResults, IndependentVoucherIssuer)
{
  auto trust = RoomTrust();
  const auto bytes = PrivateRoomReceipt(trust);
  const auto peers = Lineup(true);
  const auto check = VerifyReceipt(bytes, trust, peers);
  ASSERT_TRUE(check.error.empty()) << check.error;
  const auto& verified = check.receipt;
  const auto vouchers = FieldsOf(bytes, 16);
  ASSERT_EQ(vouchers.size(), 2u);
  const auto original = vouchers.front().subspan(1);
  omc_voucher voucher{};
  ASSERT_EQ(omc_voucher_read(&voucher, original.data(), original.size()), 0);

  // Keep the player, subject, profile and validity interval from the public fixture.
  Digest seed;
  seed.fill(92);
  omc_key accounts;
  omc_key_load(&accounts, seed.data());
  std::ranges::copy("accounts.example", voucher.issuer);
  std::copy_n(accounts.id, 8, voucher.key_id);
  VoucherKey key{voucher.issuer};
  std::ranges::copy(voucher.key_id, key.key_id.begin());
  std::ranges::copy(accounts.id, key.key.begin());
  trust.voucher_keys.push_back(key);
  std::array<u8, 1024> field{};
  field[0] = vouchers.front()[0];
  const auto size = omc_voucher_write(&voucher, &accounts, field.data() + 1, field.size() - 1);
  ASSERT_GT(size, 0u);
  const std::array<Bytes, 2> mixed{Bytes(field).first(size + 1), vouchers.back()};
  const auto assembled = AssembleReceipt(
      peers, trust, FieldsOf(bytes, 1).at(0), verified.result, FieldsOf(bytes, 3),
      FieldsOf(bytes, 4).at(0), std::span(verified.signers, peers.PeerCount()), mixed);
  ASSERT_FALSE(assembled.empty());
  const auto accepted = VerifyReceipt(assembled, trust, peers);
  ASSERT_TRUE(accepted.error.empty()) << accepted.error;
  EXPECT_TRUE(std::ranges::equal(accepted.receipt.id, verified.id));
  EXPECT_EQ(accepted.vouchers, 0b11);
  EXPECT_EQ(accepted.attributed, 0b11);
  EXPECT_TRUE(accepted.unattributed.empty());
  constexpr std::string_view refused = "malformed, duplicate or unordered voucher";
  const auto unattributed = [&](Bytes receipt, u8 present, u8 ports, std::string_view why) {
    const auto result = VerifyReceipt(receipt, trust, peers);
    ASSERT_TRUE(result.error.empty()) << result.error;
    EXPECT_TRUE(std::ranges::equal(result.receipt.id, verified.id));
    EXPECT_EQ(result.vouchers, present);
    EXPECT_EQ(result.attributed, ports);
    EXPECT_EQ(result.unattributed, why);
  };

  // OMC1 §6: a voucher follows the receipt ID and only attributes an account, and the site
  // checks every voucher on its own. One that fails a check here attributes nothing and never
  // voids the all-peer-signed result. Its issuer key isn't pinned:
  trust.voucher_keys.back().key_id[0] ^= 1;
  unattributed(assembled, 0b11, 0b10, "voucher issuer or key not pinned");
  // It names a pinned issuer and keyId, but another key signed it:
  trust.voucher_keys.back() = key;
  trust.voucher_keys.back().key = trust.key;
  unattributed(assembled, 0b11, 0b10, "voucher signature");
  trust.voucher_keys.back() = key;
  // A fresh voucher, not yet valid at the start in A (field 9), the host's clock:
  const auto agreement_fields = FieldsOf(FieldsOf(bytes, 1).at(0), 9);
  ASSERT_EQ(agreement_fields.size(), 1u);
  const u64 start = Common::swap64(agreement_fields[0].data());
  auto early = voucher;
  early.not_before = start + 60;
  early.not_after = start + 7 * OMC_DAY;
  std::array<u8, 1024> early_field{};
  early_field[0] = field[0];
  const auto early_size =
      omc_voucher_write(&early, &accounts, early_field.data() + 1, early_field.size() - 1);
  ASSERT_GT(early_size, 0u);
  const std::array<Bytes, 2> fresh{Bytes(early_field).first(early_size + 1), vouchers.back()};
  const auto late = AssembleReceipt(
      peers, trust, FieldsOf(bytes, 1).at(0), verified.result, FieldsOf(bytes, 3),
      FieldsOf(bytes, 4).at(0), std::span(verified.signers, peers.PeerCount()), fresh);
  ASSERT_FALSE(late.empty());
  unattributed(late, 0b11, 0b10, "voucher not valid at the match start");
  // No voucher key at all:
  trust.voucher_keys.clear();
  unattributed(bytes, 0b11, 0, "voucher issuer or key not pinned");

  // To attribute, each voucher names its own port's ticket player and this profile. Only the
  // list's structure refuses the receipt: a field other than 16, or vouchers out of port and
  // byte order or identical.
  trust.voucher_keys = {{trust.issuer, trust.key_id, trust.key}};
  const size_t core = static_cast<size_t>(vouchers.front().data() - 5 - bytes.data());
  const auto with = [&](std::initializer_list<std::vector<u8>> fields) {
    std::vector<u8> out(bytes.begin(), bytes.begin() + core);
    for (const auto& field : fields)
    {
      out.push_back(16);
      for (int shift : {24, 16, 8, 0})
        out.push_back(static_cast<u8>(field.size() >> shift));
      out.insert(out.end(), field.begin(), field.end());
    }
    return out;
  };
  const std::vector<u8> port0(vouchers.front().begin(), vouchers.front().end());
  const std::vector<u8> port1(vouchers.back().begin(), vouchers.back().end());
  auto as_port = [](std::vector<u8> field, u8 port) {
    field[0] = port;
    return field;
  };
  unattributed(with({port0, port1}), 0b11, 0b11, "");
  unattributed(with({port1}), 0b10, 0b10, "");
  unattributed(with({as_port(port1, 0), as_port(port0, 1)}), 0b11, 0,
               "voucher for another port's player");
  unattributed(with({as_port(port0, 4)}), 0b10000, 0, "voucher for another port's player");
  unattributed(with({as_port(port0, 200)}), 0, 0, "voucher for another port's player");
  auto other_profile = port0;
  const auto at = std::ranges::search(other_profile, std::string_view(verified.profile)).begin();
  ASSERT_NE(at, other_profile.end());
  *at ^= 1;
  unattributed(with({other_profile, port1}), 0b11, 0b10, "voucher for another profile");
  unattributed(with({{0}, port1}), 0b11, 0b10, "unreadable voucher");
  EXPECT_EQ(VerifyReceipt(with({port1, port0}), trust, peers).error, refused);
  EXPECT_EQ(VerifyReceipt(with({port0, port0}), trust, peers).error, refused);
  auto other_field = with({port0});
  other_field[core] = 17;
  EXPECT_EQ(VerifyReceipt(other_field, trust, peers).error, refused);
  auto truncated = with({port0});
  truncated.pop_back();
  EXPECT_EQ(VerifyReceipt(truncated, trust, peers).error, refused);
}

TEST(OmcResults, PortableReceipts)
{
  std::ifstream file(OMC1_VECTORS "/receipt-cases.txt");
  ASSERT_TRUE(file);
  std::string kind, name, hex;
  int accepted = 0, refused = 0;
  auto trust = RoomTrust();
  Digest room{};
  while (file >> kind >> name >> hex)
  {
    SCOPED_TRACE(name);
    const auto bytes = Unhex(hex);
    ASSERT_FALSE(bytes.empty());
    if (kind == "OFFER")
    {
      omc_sha256(bytes.data(), bytes.size(), trust.commit.data());
      if (name == "private_room")
        room = trust.commit;
      continue;
    }
    if (name != "friends_ranked")
      trust.commit = room;
    const Bytes agreement = Bytes(bytes).subspan(5, Common::swap32(bytes.data() + 1));
    omc_sha256(agreement.data(), agreement.size(), trust.agreement.data());
    std::vector<u8> sent;
    LiveResults live(Lineup(true), "room23", 9, [&](Bytes data) {
      sent.assign(data.begin(), data.end());
    }, [](std::string_view) { FAIL(); });
    auto result = DecodeResult(Lineup(true), FieldsOf(bytes, 2).at(0));
    const auto check = VerifyReceipt(bytes, trust, Lineup(true));
    EXPECT_EQ(check.error.empty(), kind == "ACCEPT") << check.error;
    omc_event_v4 event{};
    event.struct_size = sizeof(event);
    event.type = OMC_RESULT;
    if (result)
    {
      event.result = &*result;
      live.Event(event);
    }
    const auto error = live.Receipt(bytes, trust);
    if (kind == "ACCEPT")
    {
      ASSERT_TRUE(error.empty()) << error;
      EXPECT_EQ(sent, bytes);
      ASSERT_TRUE(live.Verified());
      CheckAssembly(bytes, *live.Verified(), trust);
      EXPECT_EQ(live.Verified()->roster.policy.friends, 1);
      EXPECT_EQ(live.Verified()->roster.policy.share_replay, 0);
      EXPECT_EQ(live.Verified()->signers[3].peer_id, 3);
      EXPECT_EQ(live.Verified()->result.n_ports, 4);
      EXPECT_STREQ(live.Verified()->mode, "teams");
      sent.clear();
      EXPECT_FALSE(live.Receipt(bytes, trust).empty());
      EXPECT_TRUE(sent.empty());
      auto truncated = bytes;
      truncated.pop_back();
      EXPECT_FALSE(VerifyReceipt(truncated, trust, Lineup(true)).error.empty());
      auto trailing = bytes;
      trailing.push_back(0);
      EXPECT_FALSE(VerifyReceipt(trailing, trust, Lineup(true)).error.empty());
      trust.commit[0] ^= 1;
      EXPECT_FALSE(VerifyReceipt(bytes, trust, Lineup(true)).error.empty());
      ++accepted;
    }
    else
    {
      EXPECT_FALSE(error.empty());
      EXPECT_TRUE(sent.empty());
      EXPECT_FALSE(live.Verified());
      ++refused;
    }
  }
  EXPECT_EQ(accepted, 1);
  EXPECT_EQ(refused, 10);
}

constexpr std::string_view DESYNC_LINES =
    "yg {\"matchVoid\":{\"reason\":\"desync\",\"frame\":456,\"room\":\"room23\",\"rev\":77}}\n"
    "yg {\"match\":0}\n";

TEST(OmcResults, InvalidResultVoidsOnce)
{
  std::string lines;
  LiveResults live(Lineup(true), "room23", 77, [](Bytes) { FAIL(); },
                   [&](std::string_view text) { lines += text; });
  omc_event_v4 event{};
  event.struct_size = sizeof(event);
  event.frame = 456;
  event.type = OMC_RESULT;
  live.Event(event);
  EXPECT_EQ(lines, DESYNC_LINES);
  event.type = OMC_LEFT;
  live.Event(event);
  EXPECT_EQ(lines, DESYNC_LINES);
  EXPECT_FALSE(live.Verified());
}

TEST(OmcResults, DisagreementVoidsOnceInEitherOrder)
{
  auto trust = RoomTrust();
  const auto bytes = PrivateRoomReceipt(trust);
  ASSERT_FALSE(bytes.empty());
  auto result = DecodeResult(Lineup(true), FieldsOf(bytes, 2).at(0));
  ASSERT_TRUE(result);
  result->final_l1 ^= 1;
  for (bool receipt_first : {false, true})
  {
    std::string lines;
    LiveResults live(Lineup(true), "room23", 77, [](Bytes) { FAIL(); },
                     [&](std::string_view text) { lines += text; });
    omc_event_v4 event{};
    event.struct_size = sizeof(event);
    event.frame = 456;
    event.type = OMC_RESULT;
    event.result = &*result;
    if (receipt_first)
      ASSERT_TRUE(live.Receipt(bytes, trust).empty());
    live.Event(event);
    if (!receipt_first)
      EXPECT_EQ(live.Receipt(bytes, trust), "receipt disagrees with final result");
    EXPECT_EQ(lines, DESYNC_LINES);
    event.type = OMC_VOID_ALL_V4;
    live.Event(event);
    EXPECT_EQ(lines, DESYNC_LINES);
    EXPECT_FALSE(live.Verified());
  }
}

TEST(OmcResults, VoidOnceAndClose)
{
  EXPECT_FALSE(VoidLines("quit", 1, "room23", 0));
  EXPECT_FALSE(VoidLines("drop", -1, "room23", 0));
  EXPECT_FALSE(VoidLines("drop", 0, "room23", -1));
  for (auto bad : {"", "abcde", "abcdefghijklm", "Room23", "abc$12", "abcde\n"})
    EXPECT_FALSE(VoidLines("drop", 0, bad, 0));
  EXPECT_TRUE(VoidLines("drop", 0, "abcdefghijkl", 0));
  for (auto reason : {"drop", "desync", "timeout", "admission"})
  {
    std::string lines;
    LiveResults live(Lineup(true), "room23", 77, [](Bytes) { FAIL(); },
                     [&](std::string_view text) { lines += text; });
    omc_event_v4 event{};
    event.struct_size = sizeof(event);
    event.frame = 456;
    event.type = OMC_VOID_ALL_V4;
    event.text = "void_all";
    if (std::string_view(reason) == "desync")
      event.type = OMC_DESYNC;
    if (std::string_view(reason) == "timeout")
      event.text = "timeout";
    if (std::string_view(reason) == "admission")
      event.type = OMC_REJECTED;
    live.Event(event);
    event.type = OMC_VOID_ALL_V4;
    live.Event(event);
    EXPECT_EQ(lines, std::string("yg {\"matchVoid\":{\"reason\":\"") + reason +
                         "\",\"frame\":456,\"room\":\"room23\",\"rev\":77}}\nyg {\"match\":0}\n");
  }
}

TEST(OmcResults, ReadyEventsAndStart)
{
  std::vector<std::optional<u8>> updates;
  LiveResults live(Lineup(true), "room23", 7, [](Bytes) { FAIL(); }, [](std::string_view) { FAIL(); },
                   [&](const Peers&, std::optional<u8> ready) { updates.push_back(ready); });
  omc_event_v4 event{};
  event.struct_size = sizeof(event);
  event.type = OMC_PEER_READY_V4;
  event.peer_id = 3;
  live.Event(event);
  event.peer_id = 1;
  live.Event(event);
  event.type = OMC_START;
  live.Event(event);
  EXPECT_EQ(updates, (std::vector<std::optional<u8>>{0, 8, 10, std::nullopt}));
}

TEST(OmcResults, RosterLeavesPadInGameUntilLocalReady)
{
  using namespace Orca::UX;
  const bool gate = ControlReference::GetInputGate();
  const Common::ScopeGuard cleanup([gate] {
    JoinPanel::Close();
    StopControllerStream();
    ControlReference::SetInputGate(gate);
  });
  ControlReference::SetInputGate(true);
  DialogInput::ResetForTest();
  JoinPanel::Arm();
  JoinPanel::WaitForSearch();
  const auto peers = Lineup(true);
  JoinPanel::WaitRoster(peers, 0);
  EXPECT_TRUE(TextEntry::Capturing());
  EXPECT_FALSE(TextEntry::PadCaptured());
  JoinPanel::ReachMenus();
  EXPECT_FALSE(TextEntry::PadCaptured());
  JoinPanel::WaitRoster(peers, 1);  // A remote peer finished first.
  EXPECT_TRUE(TextEntry::Capturing());
  Snapshot snapshot{.session = "roster", .held = true, .pads = {{.seat = 0}}};
  const auto sample = [&](bool pressed) {
    snapshot.pads.front().pressed[0] = pressed;
    ++snapshot.sequence;
    AcceptAppPads(snapshot);
    return MenuPad(MapStandardPad(snapshot.pads.front()));
  };
  sample(false);
  const auto pick = sample(true);
  ASSERT_TRUE(pick);
  EXPECT_NE(pick->button & PAD_BUTTON_A, 0);
  sample(false);
  JoinPanel::WaitRoster(peers, 3);
  EXPECT_TRUE(TextEntry::PadCaptured());
  const auto waiting = sample(true);
  ASSERT_TRUE(waiting);
  EXPECT_EQ(waiting->button & PAD_BUTTON_A, 0);
  sample(false);
}

TEST(OmcResults, CancelSurvivesReadyUpdate)
{
  namespace TE = Orca::UX::TextEntry;
  ImGuiContext* context = ImGui::CreateContext();
  auto& io = ImGui::GetIO();
  io.DisplaySize = {1280, 720};
  io.IniFilename = nullptr;
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
  io.Fonts->AddFontDefault();
  for (u8 n : std::array<u8, 2>{3, 4})
  {
    const auto peers = Lineup(true, n);
    Orca::UX::AcceptAppPads(Orca::UX::Snapshot{
        .session = "omc1-test", .sequence = n, .held = true, .pads = {{.seat = 0}}});
    JoinPanel::WaitRoster(peers, 1);
    TE::ForgetPressesForTest();
    TE::Press(TE::Key::Escape, false);
    ImGui::NewFrame();
    Orca::UX::Kit::BeginFrame();
    JoinPanel::Draw(true);
    ImGui::Render();
    EXPECT_GT(ImGui::GetDrawData()->TotalVtxCount, 0);
    JoinPanel::WaitRoster(peers, 3);
    EXPECT_EQ(JoinPanel::Take().choice, JoinPanel::Choice::Cancel);
    JoinPanel::Close();
    JoinPanel::Draw(true);
    EXPECT_FALSE(TE::Capturing());
  }
  Orca::UX::StopControllerStream();
  ImGui::DestroyContext(context);
}

TEST(OmcResults, TheStageTimeFillsTheHeadersGapAtEverySize)
{
  ImGuiContext* context = ImGui::CreateContext();
  auto& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
  io.Fonts->AddFontDefault();
  JoinPanel::Close();
  const auto draw = [] {
    ImGui::NewFrame();
    Orca::UX::Kit::BeginFrame();
    JoinPanel::Draw(true);
    ImVec2 min{1e9f, 1e9f}, max{};
    for (const auto& vertex : ImGui::GetForegroundDrawList()->VtxBuffer)
    {
      min = {std::min(min.x, vertex.pos.x), std::min(min.y, vertex.pos.y)};
      max = {std::max(max.x, vertex.pos.x), std::max(max.y, vertex.pos.y)};
    }
    ImGui::Render();
    return std::pair{min, max};
  };
  const std::array<ImVec2, 4> sizes{{{1280, 720}, {1920, 1080}, {2560, 1440}, {960, 720}}};
  for (const auto size : sizes)
  {
    for (const std::string them : {"Ivy", "The other player", "WWWWWWWWWWWWWWWWWWWWWWWWWWWWWW"})
    {
      SCOPED_TRACE(fmt::format("{}x{} {}", size.x, size.y, them));
      io.DisplaySize = size;
      for (const u32 seconds : {45u, 5u})
      {
        JoinPanel::StagePick(them, seconds);
        const auto [min, max] = draw();
        // Clear of STAGE SELECT, the stocks, and the stage's picture, which starts at 0.133.
        EXPECT_GT(min.x, 0.41f * size.x);
        EXPECT_LT(max.x, 0.69f * size.x);
        EXPECT_GT(min.y, 0.01f * size.y);
        EXPECT_LT(max.y, 0.13f * size.y);
        if (size.x > size.y * 1.5f && them == "Ivy")
        {
          EXPECT_GT(max.y - min.y, 0.085f * size.y);
        }
      }
    }
  }
  JoinPanel::StagePick({}, 0);
  EXPECT_LT(draw().second.y, 1);  // Nothing.
  ImGui::DestroyContext(context);
}

// The longest texts with a page address stay inside the panel, in the menu and while searching.
TEST(OmcResults, TheOutOfDateLineFitsItsPanelAtEverySize)
{
  ImGuiContext* context = ImGui::CreateContext();
  auto& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
  io.Fonts->AddFontDefault();
  // The search page asks whether there is a controller; no pad is set up here as in the game.
  Orca::UX::AcceptAppPads(Orca::UX::Snapshot{
      .session = "fit-test", .sequence = 1, .held = true, .pads = {{.seat = 0}}});
  const auto draw = [] {
    ImGui::NewFrame();
    Orca::UX::Kit::BeginFrame();
    JoinPanel::Draw(true);
    std::vector<ImVec2> at;
    for (const auto& vertex : ImGui::GetForegroundDrawList()->VtxBuffer)
      at.push_back(vertex.pos);
    ImGui::Render();
    return at;
  };
  const std::string begin = "This version is out of date. Get the new one at ";
  const std::array<std::string, 3> lines{
      begin + "yougame.co/g/project-rollback.",
      begin + "staging.yougame.co/g/" + std::string(64, 'w') + ".",
      "Online play isn't available right now. Restart the YouGame app and try again."};
  const std::array<ImVec2, 4> sizes{{{1280, 720}, {1920, 1080}, {960, 720}, {640, 480}}};
  for (const auto size : sizes)
  {
    io.DisplaySize = size;
    const float centre = size.x / 2, middle = size.y / 2;
    for (const auto& line : lines)
    {
      SCOPED_TRACE(fmt::format("{}x{} {}", size.x, size.y, line));
      // The menu draws its message last.
      const float menu = std::min(Orca::UX::OverlayUnit(size.y), size.x / 124);
      JoinPanel::OnlineMenu({});
      draw();
      const auto without = draw().size();
      JoinPanel::OnlineMenu(line);
      draw();
      const auto with = draw();
      ASSERT_GT(with.size(), without);
      for (std::size_t i = without; i < with.size(); ++i)
      {
        ASSERT_GE(with[i].x, centre - 60 * menu);
        ASSERT_LE(with[i].x, centre + 60 * menu);
        ASSERT_GE(with[i].y, middle + 28 * menu);  // under the buttons
        ASSERT_LE(with[i].y, middle + 38 * menu);
      }
      JoinPanel::Close();
      draw();

      // The search page grows with its lines and keeps its width.
      const float unit = Orca::UX::OverlayUnit(size.y);
      const float half = std::min(size.x - 4 * unit, 70 * unit) / 2 + unit;
      JoinPanel::WaitForSearch();
      ASSERT_TRUE(JoinPanel::NewVersion(line));
      draw();
      draw();
      std::vector<ImVec2> page;
      for (const ImDrawList* list : ImGui::GetDrawData()->CmdLists)
        for (const auto& vertex : list->VtxBuffer)
          if (vertex.pos.x > 0 && vertex.pos.x < size.x)  // not the dimmed screen's corners
            page.push_back(vertex.pos);
      ASSERT_FALSE(page.empty());
      for (const auto& at : page)
      {
        ASSERT_GE(at.x, centre - half);
        ASSERT_LE(at.x, centre + half);
        ASSERT_GE(at.y, 0);
        ASSERT_LE(at.y, size.y);
      }
      JoinPanel::Close();
      draw();
    }
  }
  Orca::UX::StopControllerStream();
  ImGui::DestroyContext(context);
}

TEST(OmcResults, DoublesRosterMatchesNativeRedAndBlueTeams)
{
  auto roster = Lineup(true).Roster();
  roster.policy.friends = 0;
  for (u8 port = 0; port < 4; ++port)
    roster.ports[port].team_id = port / 2;
  const auto peers = Peers::FromRoster(roster, 2);
  ASSERT_TRUE(peers);
  const auto seats = JoinPanel::Seats(*peers, 0);
  ASSERT_EQ(seats.size(), 4u);
  EXPECT_TRUE(seats[2].local);
  EXPECT_EQ(seats[0].colour, 0);
  EXPECT_EQ(seats[1].colour, 0);
  EXPECT_EQ(seats[2].colour, 1);
  EXPECT_EQ(seats[3].colour, 1);
}

TEST(OmcResults, TeamNamesAndReadyFollowThePeerAtEachPort)
{
  auto roster = Lineup(true).Roster();
  std::swap(roster.ports[0].peer_id, roster.ports[2].peer_id);
  std::swap(roster.port_mask[0], roster.port_mask[2]);
  const auto peers = Peers::FromRoster(roster, 2);
  ASSERT_TRUE(peers);
  const std::array<std::string, 4> names{"First", "Second", "Third", ""};
  const auto seats = JoinPanel::Seats(*peers, 4, names);
  ASSERT_EQ(seats.size(), 4u);
  EXPECT_EQ(seats[0].name, "Third");
  EXPECT_TRUE(seats[0].local);
  EXPECT_TRUE(seats[0].ready);
  EXPECT_EQ(seats[2].name, "First");
  EXPECT_FALSE(seats[2].ready);
  EXPECT_EQ(seats[3].name, "Player 4");
  JoinPanel::TeamLineup(&*peers, names);
  JoinPanel::WaitForSearch(OnlineMode::Room, "YKFB");
  JoinPanel::WaitRoster(*peers, 0, true);
  EXPECT_FALSE(JoinPanel::JoiningRoom());
  JoinPanel::Close();
  JoinPanel::WaitRoster(*peers, 2, true);
  EXPECT_FALSE(JoinPanel::WantsMappedA());
  JoinPanel::TeamLineup(nullptr);
}

TEST(OmcResults, ReadySeats)
{
  for (u8 count : std::array<u8, 2>{3, 4})
  {
    const auto seats = JoinPanel::Seats(Lineup(true, count), 5);
    ASSERT_EQ(seats.size(), count);
    EXPECT_TRUE(seats[0].ready);
    EXPECT_FALSE(seats[1].ready);
    EXPECT_TRUE(seats[1].local);
    EXPECT_TRUE(seats[2].ready);
    EXPECT_EQ(seats[0].colour, seats[2].colour);
    EXPECT_NE(seats[0].colour, seats[1].colour);
  }
}
}  // namespace
