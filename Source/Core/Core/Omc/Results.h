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
  // The only keys an account voucher ("omc vouch1") may verify under. Hosted trust pins the
  // hello.omc1 authority: the site signs vouchers with the RESULTS key that also issues T.
  // Being the ticket issuer does not by itself make a key a voucher key.
  std::vector<VoucherKey> voucher_keys;
};

struct ReceiptCheck
{
  std::string_view error;
  omc_receipt_v4 receipt{};
  // OMC1 §6: vouchers follow the receipt ID and only attribute accounts. The site checks them
  // again on its own, so a voucher that fails a check attributes nothing and never refuses the
  // receipt. Local diagnostics only, not a record of the vouchers: bit p is set for a voucher on
  // port p, and in `attributed` for one that verified under a pinned key. OMC1 forbids only
  // identical duplicates, so a port can carry several vouchers, which one bit can't count.
  u8 vouchers = 0;
  u8 attributed = 0;
  // The first check a voucher failed, for one log line. Empty if every voucher attributed.
  std::string_view unattributed;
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
  const omc_receipt_v4* Verified() const { return m_submitted ? &m_verified->receipt : nullptr; }
  // The submitted receipt's voucher diagnostics as well.
  const ReceiptCheck* Checked() const { return m_submitted ? &*m_verified : nullptr; }
  // Runs once, after the attempt's void or receipt has been handed to Signal or Send. `counted`:
  // a receipt went to Send; false for a void.
  void OnReported(std::function<void(bool counted)> reported) { m_reported = std::move(reported); }
  // Project only agreed results into an Orca-owned OMR0 recording.
  bool WriteRecord(omc_record* record) const;

private:
  void Void(std::string_view reason, u32 frame);
  std::string_view Submit();
  void Reported(bool counted);

  Peers m_peers;
  std::string m_room;
  s64 m_revision;
  Send m_send;
  Signal m_signal;
  Panel m_panel;
  std::function<void(bool)> m_reported;
  u32 m_result_frame = 0;
  u8 m_ready = 0;
  bool m_closed = false;
  bool m_submitted = false;
  std::optional<ReceiptCheck> m_verified;
  std::vector<u8> m_result, m_bytes;
};

LiveResults MakeLiveResults(Peers peers, std::string room, s64 revision, bool doubles = false);
}  // namespace Omc
