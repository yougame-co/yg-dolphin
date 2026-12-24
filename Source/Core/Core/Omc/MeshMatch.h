// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <utility>

#include "Core/Omc/Mesh.h"
#include "Core/Omc/MeshSession.h"

namespace Omc::YouGame
{
// One verified attempt. After handoff the finder signals a drop and, when known, its port.
// The CPU thread owns SETUP, result events and the transport until session creation.
struct MeshMatch
{
  explicit MeshMatch(std::shared_ptr<const Admission> verified, bool settled_by_room = false)
      : admission(std::move(verified)), room_settles(settled_by_room)
  {
  }
  ~MeshMatch()
  {
    if (callbacks.done)
      callbacks.done(callbacks.ctx);
  }

  // The finder creates the transport once. Only the CPU thread consumes it. The session's engine
  // release (OMC1 HELLO field 10) is the pool's declared one, none when it declares none or in a
  // private launch (MeshPool::HelloRelease): never this build's own version.
  std::unique_ptr<MeshSession> Open(LiveResults live, const Digest& fingerprint, u64 now,
                                    u32 frame_us, u8 prediction, u8 delay);

  const std::shared_ptr<const Admission> admission;
  std::array<std::string, OMC_MAX_PEERS> names{};  // Frozen before handoff, indexed by peer.
  // Fixed by the finder before the handoff: a hosted friend room's attempt (its HostedRoom). Its
  // finder settles a void with rooms' lobby (ROOM_SETTLE) and keeps or leaves the room itself.
  // Anywhere else, a hosted queue room's included, the CPU leaves the room after a void.
  const bool room_settles;
  // Only a room roster can identify who left. A peer may just be forwarding a void.
  void NoteDeparture(const picojson::value& players);
  std::string DropMessage() const;
  std::atomic<bool> void_all{false};
  // Set by the finder, before void_all, when rooms itself voided this attempt (its room moved on
  // to a newer revision after the commit) and this seat stays in that room. The CPU still
  // reports the void, but leaves nothing: the finder has already ended the attempt.
  std::atomic<bool> room_stays{false};
  // Set on the finder thread once the CPU's void or receipt for this attempt
  // is queued (Reported). The app sends it on this attempt's room.
  const std::shared_ptr<std::atomic<bool>> reported = std::make_shared<std::atomic<bool>>(false);
  omc_callbacks_v4 callbacks{};

private:
  std::atomic<u8> m_left_port{0};  // One-based for display, zero when unknown.
  bool m_taken = false;
};
}  // namespace Omc::YouGame
