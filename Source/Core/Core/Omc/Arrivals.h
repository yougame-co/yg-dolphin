// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Packets stamped when they arrive (gap analysis E1, 12-16). Live reads its socket only at frame boundaries,
// during the sleep before a frame and while it waits, so a packet that came in while the game was
// emulating sat a few milliseconds before omc0_receive saw it, and the round trip, the time sync's lead and
// the arrival slack all counted that wait. ArrivalReader receives on its own thread (omc0_udp_recv touches
// only the socket) and stamps each datagram with omc0_now_us() as it comes off; Live takes them in the same
// order at the same places as before (omc0_udp_take, omc0_receive with the stamp). Timing metadata only:
// nothing on the wire changes and every packet is handled on the same thread, in the same order.

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>

#include "Core/Omc/OMC0/udp.h"

#include "Common/CommonTypes.h"

namespace Omc
{
struct Arrival
{
  std::array<u8, OMC_PACKET> bytes{};
  std::size_t size = 0;
  omc0_udp_from from{};
  u64 at_us = 0;
};

// A bounded first-in-first-out queue between the reader and the game's thread. Full, it drops the
// oldest packet, as a socket's buffer would (a late input packet is worth nothing).
class ArrivalQueue
{
public:
  static constexpr std::size_t MOST = 512;

  void Push(Arrival a)
  {
    {
      std::lock_guard lock(m_mutex);
      if (m_q.size() >= MOST)
      {
        m_q.pop_front();
        ++m_dropped;
      }
      m_q.push_back(std::move(a));
    }
    m_cv.notify_one();
  }

  // The oldest packet, waiting up to wait_us for one.
  std::optional<Arrival> Pop(u32 wait_us)
  {
    std::unique_lock lock(m_mutex);
    if (m_q.empty() && wait_us)
      m_cv.wait_for(lock, std::chrono::microseconds(wait_us), [&] { return !m_q.empty(); });
    if (m_q.empty())
      return std::nullopt;
    Arrival a = std::move(m_q.front());
    m_q.pop_front();
    return a;
  }

  std::size_t Dropped() const
  {
    std::lock_guard lock(m_mutex);
    return m_dropped;
  }

  void Clear()
  {
    std::lock_guard lock(m_mutex);
    m_q.clear();
  }

private:
  mutable std::mutex m_mutex;
  std::condition_variable m_cv;
  std::deque<Arrival> m_q;
  std::size_t m_dropped = 0;
};

// Receives on one thread from Start to Stop. The socket must outlive Stop.
class ArrivalReader
{
public:
  ArrivalReader() = default;
  ArrivalReader(const ArrivalReader&) = delete;
  ArrivalReader& operator=(const ArrivalReader&) = delete;
  ~ArrivalReader() { Stop(); }

  void Start(omc0_udp* udp)
  {
    Stop();
    if (!udp)
      return;
    m_stop = false;
    m_queue.Clear();
    m_thread = std::thread([this, udp] {
      Arrival a;
      while (!m_stop.load(std::memory_order_relaxed))
      {
        // A short wait, so Stop is quick.
        a.size = omc0_udp_recv(udp, a.bytes.data(), &a.from, 5000);
        if (a.size == 0)
          continue;
        a.at_us = omc0_now_us();
        m_queue.Push(a);
      }
    });
  }

  void Stop()
  {
    m_stop = true;
    if (m_thread.joinable())
      m_thread.join();
  }

  bool Running() const { return m_thread.joinable(); }
  ArrivalQueue& Queue() { return m_queue; }

private:
  ArrivalQueue m_queue;
  std::atomic<bool> m_stop{true};
  std::thread m_thread;
};
}  // namespace Omc
