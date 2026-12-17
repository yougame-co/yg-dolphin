// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca netplay: an ENet peer's send state in one log line, at most every few seconds per caller. Used to find why a
// GC/Wii game can stop on both sides right after a mid-game join over a slow link (reliable window, throttle, queued
// and in-flight commands, per-channel reliable windows).

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <string>

#include <enet/enet.h>
#include <fmt/format.h>

#include "Common/Logging/Log.h"

namespace Orca::Netplay
{
// ORCA_NETPLAY_STATS=1 turns the lines on (diagnostic runs only).
inline bool PeerStatsOn()
{
  static const bool on = [] {
    const char* v = std::getenv("ORCA_NETPLAY_STATS");
    return v != nullptr && v[0] == '1';
  }();
  return on;
}

inline std::size_t PeerListSize(ENetList* list)
{
  return enet_list_size(list);
}

// Logs `peer` as "<side> peer N: ..." when `last` is older than `every`, then moves `last` on.
inline void LogPeerStats(const char* side, ENetPeer* peer, std::chrono::steady_clock::time_point& last,
                         std::chrono::seconds every = std::chrono::seconds(2))
{
  if (peer == nullptr || peer->state != ENET_PEER_STATE_CONNECTED)
    return;
  const auto now = std::chrono::steady_clock::now();
  if (now - last < every)
    return;
  last = now;
  std::string channels;
  for (std::size_t c = 0; c < peer->channelCount; ++c)
  {
    ENetChannel& ch = peer->channels[c];
    channels += fmt::format(" ch{}:out={} used={:04x} in={} inq={}", c, ch.outgoingReliableSequenceNumber,
                            ch.usedReliableWindows, ch.incomingReliableSequenceNumber,
                            PeerListSize(&ch.incomingReliableCommands));
  }
  NOTICE_LOG_FMT(NETPLAY,
                 "Orca netplay: {} peer {}: window {} throttle {} in-transit {} rtt {} var {} loss {} sent-rel {} "
                 "queued-rel {} queued {} waiting {} last-recv {} ms ago{}",
                 side, peer->incomingPeerID, peer->windowSize, peer->packetThrottle,
                 peer->reliableDataInTransit, peer->roundTripTime, peer->roundTripTimeVariance,
                 peer->packetLoss, PeerListSize(&peer->sentReliableCommands),
                 PeerListSize(&peer->outgoingSendReliableCommands), PeerListSize(&peer->outgoingCommands),
                 peer->totalWaitingData, enet_time_get() - peer->lastReceiveTime, channels);
}
}  // namespace Orca::Netplay
