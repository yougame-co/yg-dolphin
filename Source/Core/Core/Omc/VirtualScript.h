// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "Core/Omc/MeshSession.h"
#include "Core/Omc/VirtualLink.h"

namespace Omc
{
// Only linked into ORCA_VCLOCK_TEST. No launcher, finder, socket credentials or real identities.
class VirtualScript
{
public:
  static std::unique_ptr<VirtualScript> Create();
  unsigned Machines() const { return m_owners.back() - '0' + 1; }
  u8 Seat() const { return m_seat; }
  u32 Last() const { return m_last; }
  PortPicks PicksFor(const Peers& peers) const;
  std::array<u8, OMC_BPP0_PAD_BYTES> Input(u8 port, u32 frame) const;
  bool FillPair(omc_record* record) const;
  std::unique_ptr<MeshSession> Open(VirtualLink& link, const Digest& fingerprint, u32 frame_us,
                                    u8 prediction);
  void Observe(u32 frame, const MatchState& state, VirtualLink& link);
  void SetVoidPeer(u8 peer) { m_void_peer = peer; }
  bool Report(const std::string& path, const omc_record* record, const MeshSession* mesh,
              u32 equal) const;

private:
  std::string m_owners;
  u8 m_seat = 0;
  u32 m_seed = 0, m_last = 0, m_drop = 0;
  bool m_partitioned = false;
  u8 m_void_peer = OMC_NO_PEER;
  std::vector<u64> m_l1;
  std::vector<u8> m_receipt;
  std::string m_signals;
  bool m_duplicate = false, m_invalid = false;
};
}  // namespace Omc
