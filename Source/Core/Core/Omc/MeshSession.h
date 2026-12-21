// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "Core/Omc/Results.h"
#include "Core/Omc/TeamSetup.h"

namespace Omc
{
// A pause-menu quit has no v4 result to put the session into finishing.
// Traffic on other links must never extend the missing peer's deadline.
class QuitWait
{
public:
  enum class State { Pending, Confirmed, Timeout };
  State Check(const omc_status_v4& status, u32 frame, u64 now);

private:
  std::array<std::optional<u64>, OMC_MAX_PEERS> m_since{};
};

// One signed commit, one all-to-all session. The CPU thread consumes all
// SAVE/LOAD/ADVANCE events before calling Update again.
class MeshSession final
{
public:
  using ResultsFactory = std::function<LiveResults(const Peers&)>;
  // Takes ownership of link, including on failed admission. `voucher_keys`: the only keys an
  // account voucher on the receipt may attribute under (ReceiptTrust::voucher_keys).
  static std::unique_ptr<MeshSession> Open(omc_config_v4 config, omc_callbacks_v4 link,
                                           const MeshDeclaration& declared,
                                           const ResultsFactory& results,
                                           std::vector<VoucherKey> voucher_keys = {});
  ~MeshSession();
  MeshSession(const MeshSession&) = delete;
  MeshSession& operator=(const MeshSession&) = delete;

  omc_session_v4* Handle() const { return m_session; }
  const Peers& Lineup() const { return m_peers; }
  const TeamSetup& Setup() const { return m_setup; }
  const PortPicks& Previews() const { return m_previews; }
  omc_status_v4 Status() const;
  bool Propose(const PortPicks& picks, bool final = true);
  std::span<const omc_event_v4> Update(u64 now, const Guest* game = nullptr);
  // `wrote`: as TeamSetup::WriteLoaded's.
  bool ApplyBarrier(const Guest& game, bool* wrote = nullptr) const;
  bool Finish(const MatchState& state, u32 frame, bool drawn);
  const LiveResults& Results() const { return *m_results; }
  void Leave(u64 now, bool timeout = false);
  // The last peer may retry its final signature for the full v4 link timeout.
  bool LingerComplete(u64 now) const
  {
    return m_completed && now >= *m_completed && now - *m_completed >= 7'000'000;
  }

private:
  MeshSession(const Peers& peers, omc_callbacks_v4 link);
  void CaptureAgreement(ResultBytes packet);
  void Deliver(const omc_event_v4& event);
  bool CheckPick(const omc_pick_v4& pick, bool final);
  bool CheckSetup(std::span<const u8> record, std::span<const u8> initial);

  Peers m_peers;
  TeamSetup m_setup;
  ReceiptTrust m_trust;
  bool m_have_agreement = false;
  std::optional<LiveResults> m_results;
  omc_callbacks_v4 m_link;
  omc_session_v4* m_session = nullptr;
  const Guest* m_game = nullptr;  // only during Update
  PortPicks m_previews;
#ifdef ORCA_VCLOCK_TEST
  std::optional<u32> m_virtual_seed;
#endif
  bool m_sent_setup = false;
  std::optional<u64> m_completed;
};
}  // namespace Omc
