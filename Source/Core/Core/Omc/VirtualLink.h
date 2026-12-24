// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "Core/Rollback/SessionClock.h"
#include "Core/Omc/OMC0/udp.h"

namespace Omc
{
// Test-only loopback transport. The relay commits a tick only after receiving all batches,
// including empty ones. Packets emitted during an update leave at that update's timestamp.
class VirtualLink
{
public:
  static constexpr unsigned MAX_PACKETS = 4096;
  static bool Enabled();
  static std::unique_ptr<VirtualLink> Open(unsigned port, unsigned seat, std::uint32_t rate,
                                           std::uint32_t seconds, unsigned mesh = 0);
  ~VirtualLink();
  VirtualLink(const VirtualLink&) = delete;
  VirtualLink& operator=(const VirtualLink&) = delete;

  const Rollback::TickClock& Clock() const { return m_clock; }
  omc0_clock Source() const;
  // Configure a local, unsigned test session before omc0_session_new.
  void Configure(omc0_config* config);
  // Flush the previous update, advance one tick and stamp all deliveries before the session update.
  // Keep pumping after the local result until all seats have finished their linger.
  bool Step(omc0_session* session, bool done);
  // In addressed mode the first byte routes the datagram. The relay replaces it
  // with the submitting socket's seat. Partition only the game link, not the clock.
  void SendTo(std::uint8_t peer, const void* data, std::size_t size);
  std::size_t ReadFrom(std::uint8_t* peer, void* data, std::size_t capacity);
  void Partition() { m_partitioned = true; }
  // GO can arrive later on the guest. Keep exchanging packets until all countdowns end.
  void Ready() { m_ready = true; }
  bool BothReady() const { return m_both_ready; }
  bool Finished() const { return m_finished; }

private:
  VirtualLink(std::uint32_t rate, std::uint32_t seconds) : m_clock(rate, seconds) {}
  using Packet = std::vector<std::uint8_t>;
  static void Send(void* ctx, const void* data, std::size_t size);
  static std::size_t Read(void* ctx, std::uint8_t* data, std::uint32_t wait_us);
  Rollback::TickClock m_clock;
#ifdef _WIN32
  std::uintptr_t m_fd = ~std::uintptr_t{0};
#else
  int m_fd = -1;
#endif
  std::vector<Packet> m_outbound, m_inbound;
  std::size_t m_next = 0;
  unsigned m_mesh = 0;
  bool m_partitioned = false;
  bool m_ready = false, m_both_ready = false, m_finished = false;
};
}  // namespace Omc
