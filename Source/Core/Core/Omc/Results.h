// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Omc/Peers.h"

namespace Omc
{
struct MatchState;
using Digest = std::array<u8, 32>;
using ResultBytes = std::span<const u8>;

std::optional<omc_result_v4> MakeResult(const Peers& peers, const MatchState& state, u32 frame,
                                        u64 hash, bool drawn);
std::vector<u8> EncodeResult(const omc_result_v4& result);
std::optional<omc_result_v4> DecodeResult(const Peers& peers, ResultBytes bytes);
omc_result ProjectResult(const omc_result_v4& result);

struct VoucherKey
{
  std::string issuer;
  std::array<u8, 8> key_id{};
  Digest key{};
};

struct TicketAuthority
{
  std::string issuer;
  std::array<u8, 8> key_id{};
  Digest key{};

  bool Matches(std::string_view name, ResultBytes id) const
  {
    return !issuer.empty() && name == issuer && std::ranges::equal(id, key_id);
  }
};

// Frozen independently at admission and READY. Never derive trust from the
// receipt being submitted. H(A) binds T, setup, mode, policy and every signer.
struct ReceiptTrust : TicketAuthority
{
  Digest commit{}, agreement{};
  // Ticket authority alone never grants account attribution.
  std::vector<VoucherKey> voucher_keys;
};

struct ReceiptCheck
{
  std::string_view error;
  omc_receipt_v4 receipt{};
};

ReceiptCheck VerifyReceipt(ResultBytes bytes, const ReceiptTrust& trust, const Peers& peers);

// Manual-session equivalent of the driver's portable receipt callback.
// Fields 3 and 16 include their port byte. Never collect remote private keys.
std::vector<u8> AssembleReceipt(const Peers& peers, const ReceiptTrust& trust, ResultBytes agreement,
                                const omc_result_v4& result,
                                std::span<const ResultBytes> delegations, ResultBytes ticket,
                                std::span<const omc_signer_v4> signers,
                                std::span<const ResultBytes> vouchers);

std::optional<std::string> VoidLines(std::string_view reason, s64 frame, std::string_view room,
                                     s64 revision);

// One CPU-thread instance per frozen attempt. The driver may deliver the
// portable bytes before or after OMC_RESULT. Neither alone can be submitted.
class LiveResults
{
public:
  using Send = std::function<void(ResultBytes)>;
  using Signal = std::function<void(std::string_view)>;
  using Panel = std::function<void(const Peers&, std::optional<u8>)>;
  LiveResults(Peers peers, std::string room, s64 revision, Send send, Signal signal,
              Panel panel = {});
  // Fill the driver over callback's rows. The driver supplies input digests.
  bool Over(const MatchState& state, u32 frame, bool drawn, omc_result_v4* result) const;
  void Event(const omc_event_v4& event);
  std::string_view Receipt(ResultBytes bytes, const ReceiptTrust& trust);
  const omc_receipt_v4* Verified() const { return m_submitted ? &*m_verified : nullptr; }
  // Project only agreed results into an Orca-owned OMR0 recording.
  bool WriteRecord(omc_record* record) const;

private:
  void Void(std::string_view reason, u32 frame);
  std::string_view Submit();

  Peers m_peers;
  std::string m_room;
  s64 m_revision;
  Send m_send;
  Signal m_signal;
  Panel m_panel;
  u32 m_result_frame = 0;
  u8 m_ready = 0;
  bool m_closed = false;
  bool m_submitted = false;
  std::optional<omc_receipt_v4> m_verified;
  std::vector<u8> m_result, m_bytes;
};

LiveResults MakeLiveResults(Peers peers, std::string room, s64 revision);
}  // namespace Omc
