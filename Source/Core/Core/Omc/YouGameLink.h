// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <vector>

// Carries a match's packets to the one other player: straight to their computer where possible,
// through YouGame's relay where not. The YouGame app owns the connection, so no address or port
// is known here. The same first four members as libomc's omc_link, so one can be filled from the other.
struct YouGameLinkCalls
{
  void* ctx = nullptr;  // null: no link, the match connects by its join code
  // One thread at a time; may overlap read. Never blocks: a packet that doesn't fit is lost.
  void (*send)(void* ctx, const void* packet, size_t len) = nullptr;
  // One thread. The next packet's length, or 0 after waiting up to wait_us for one.
  size_t (*read)(void* ctx, uint8_t packet[1200], uint32_t wait_us) = nullptr;
  // Once, after the last send and read, from any thread.
  void (*done)(void* ctx) = nullptr;
  bool room_relay = false;  // For diagnostics. Direct links publish straight to a shared ring.
};

// The memory the YouGame app shares with this copy: one ring of packets each way.
class YouGameChannel
{
public:
  // The handles the app's answer to directAttach names; null when they are not what they should be.
  static std::shared_ptr<YouGameChannel> Open(uint64_t section, uint64_t to_app, uint64_t to_game);
  ~YouGameChannel();
  YouGameChannel(const YouGameChannel&) = delete;
  YouGameChannel& operator=(const YouGameChannel&) = delete;

  enum class State
  {
    Connecting,
    Up,
    Closed,
  };
  State LinkState(uint16_t link) const;
  uint64_t Section() const { return m_section; }

  // Once between sessions while the finder owns the channel exclusively.
  void BeginMesh() { m_pending.clear(); }
  void Send(uint16_t link, const void* packet, size_t len);
  bool SendsDrained() const;
  size_t Read(uint16_t link, uint8_t* packet, uint32_t wait_us, bool mesh = false);

private:
  YouGameChannel() = default;

  uint64_t m_section = 0;
  uint64_t m_to_app = 0;
  uint64_t m_to_game = 0;
  uint8_t* m_memory = nullptr;
  // This side's own counters. The shared copies are only ever written.
  uint32_t m_sent = 0;
  uint32_t m_read = 0;
  // Single session reader. A poll for link A can drain B and C from the shared ring.
  std::map<uint16_t, std::deque<std::vector<uint8_t>>> m_pending;
};

// One match's link. The match holds it until done; the plugin sees Finished() and closes it.
class YouGameLink
{
public:
  YouGameLink(std::shared_ptr<YouGameChannel> channel, uint16_t id, bool mesh = false);

  // Hands the link to a match. Call once.
  static YouGameLinkCalls Give(const std::shared_ptr<YouGameLink>& link);
  YouGameChannel::State State() const { return m_channel->LinkState(m_id); }
  bool Finished() const { return m_finished; }
  uint16_t Id() const { return m_id; }

private:
  const std::shared_ptr<YouGameChannel> m_channel;
  const uint16_t m_id;
  const bool m_mesh;
  std::atomic<bool> m_finished = false;
  std::shared_ptr<YouGameLink> m_held;
};
