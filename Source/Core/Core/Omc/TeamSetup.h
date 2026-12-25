// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "Core/Omc/Peers.h"
#include "Core/Omc/Picks.h"

namespace Omc
{
class Guest;
using SetupDigest = std::array<u8, 32>;

// OMC1 section 4. The session supplies H(T), G and the verified start time.
struct SetupContext
{
  SetupDigest ticket{};
  SetupDigest transcript{};
  u64 start_seconds = 0;
};

// Independent pool and seat evidence from the trusted launcher's accepted
// declaration. The ticket authenticates the actual roster, not these bounds.
struct MeshDeclaration
{
  std::string mode, release;
  unsigned k, minimum, max_local, seats;
#ifdef ORCA_VCLOCK_TEST
  std::optional<u32> virtual_seed = {};
#endif
};

// One attempt per committed lineup. Reject admission on a failed final proposal,
// SETUP or BARRIER check. SELECT previews never go into this collection.
class TeamSetup
{
public:
  explicit TeamSetup(const Peers& peers) : m_peers(peers) {}

  bool Commit(u8 peer, const PortPicks& picks);
  bool Complete() const;
  const PortPicks& FinalPicks() const { return m_picks; }
  // Offline vector builder. Live uses FreezeAdmitted with the library-owned envelope.
  // Peer 0 chooses the seed once. Guests reconstruct and check the entire host
  // list, including its ordered roster and initial record, before loading.
  // Supply the game to verify every resolved file before loading. Without
  // RAM the host can only build an offline record with distinct picks.
  bool Freeze(u8 source, u32 seed, const SetupContext& context,
              std::span<const u8> host_setup = {}, const Guest* game = nullptr);
  const std::vector<u8>& SetupBytes() const { return m_setup; }
  const std::vector<u8>& Record() const { return m_record; }
  // At the held start only peer 0 supplies loaded normalizer values. Verify
  // the pinned RAM on every machine before applying those values and voting.
  std::vector<u8> CaptureBarrier(const Guest& g) const;
  bool ApplyBarrier(const Guest& g, std::span<const u8> complete, const SetupDigest& digest) const;
  std::optional<SetupDigest> BarrierHash(std::span<const u8> complete) const;

private:
  friend class MeshSession;
  // Only a successfully constructed session has a ticket-verified roster.
  bool Admit(const omc_session_v4* session, const omc_config_v4& config,
             const MeshDeclaration& declared);
  bool FreezeAdmitted(u32 seed, std::span<const u8> offered, const Guest* game);
  // `wrote`: set once the write itself began (WriteBarrier), so a false return after it left the
  // guest's setup half written.
  bool WriteLoaded(const Guest& g, std::span<const u8> complete, bool* wrote = nullptr) const;
  bool m_admitted = false;
  Peers m_peers;
  PortPicks m_picks;
  std::vector<u8> m_setup;
  std::vector<u8> m_record;
};

struct Ready
{
  // Mesh starts use the same versioned fighter slots as all later checkpoints.
  u64 start_l1 = 0;
  SetupDigest setup{};  // S
  SetupDigest match{};  // H(A)
  bool operator==(const Ready&) const = default;
};

enum class Admission
{
  Waiting,
  Started,
  UpdateRequired,
  Desync,
};

// One local view of the all-to-all barrier. The caller fans out READY (including
// the host's), host GO and any terminal failure. Self is counted at construction.
class ReadyBarrier
{
public:
  ReadyBarrier(const Peers& peers, const Ready& local);
  void ReceiveReady(u8 peer, const Ready& ready);
  void ReceiveGo(u8 peer, const Ready& go);
  std::optional<Ready> TakeGo();
  Admission Status() const;

private:
  bool Matches(const Ready& value);
  bool Unanimous() const;
  u8 m_count;
  u8 m_local;
  Ready m_ready;
  std::array<bool, OMC_MAX_PEERS> m_seen{};
  bool m_go = false;
  Admission m_failure = Admission::Waiting;
};
}  // namespace Omc
