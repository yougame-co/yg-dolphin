// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <enet_inprocess.h>

#include "Common/Logging/Log.h"
#include "Core/Orca/Netplay.h"

namespace Orca::Netplay
{
// One in-process port per remote seat lets ENet tell players apart. A joiner learns its
// client's address from the first datagram and forwards the host's replies back to it.
template <typename Room>
class Tunnel
{
  using Clock = std::chrono::steady_clock;
  static constexpr int MAX_DATAGRAM = 4096;
  // Datagrams a new seat sends while the host's game is still stopping.
  static constexpr size_t MAX_HELD = 512;

public:
  // Host: `server_port` is the local NetPlayServer. Joiner: `host_seat` is the host's room seat.
  Tunnel(std::shared_ptr<Room> room, bool host, u16 server_port, int host_seat)
      : m_room(std::move(room)), m_host(host), m_host_seat(host_seat)
  {
    m_server = ENetInProcess::Address(server_port);
    if (!m_host)
    {
      m_standin = ENetInProcess::CreateSocket(&m_standin_address);
      if (m_standin == ENET_SOCKET_NULL)
        return;
    }
    m_ok = true;
    m_thread = std::thread([this] { Run(); });
  }
  ~Tunnel()
  {
    m_stop = true;
    if (m_thread.joinable())
      m_thread.join();
    for (auto& [seat, socket] : m_proxies)
      enet_socket_destroy(socket);
    if (m_standin != ENET_SOCKET_NULL)
      enet_socket_destroy(m_standin);
  }
  bool Ok() const { return m_ok; }
  // Joiner: where its NetPlayClient connects.
  u16 StandInPort() const { return m_standin_address.port; }
  // Hold new connections (including returning players) until the host stops for the join.
  void HoldNewSeats(bool hold) { m_hold_new = hold; }
  // Host: the seats NetPlay sees, each with its virtual port and when a datagram last came from it.
  std::vector<std::tuple<int, u16, Clock::time_point>> Seats() const
  {
    std::lock_guard lock(m_seats_lock);
    std::vector<std::tuple<int, u16, Clock::time_point>> seats;
    for (const auto& [seat, port] : m_ports)
    {
      const auto last = m_last_from.find(seat);
      seats.emplace_back(seat, port, last == m_last_from.end() ? Clock::time_point{} : last->second);
    }
    return seats;
  }

private:
  void Run()
  {
    std::vector<u8> buffer(MAX_DATAGRAM);
    while (!m_stop)
    {
      bool busy = false;
      const auto taken_at = Clock::now();
      for (auto& [from, datagram] : m_room->TakeNetplay())
      {
        busy = true;
        if (m_host)
        {
          std::lock_guard lock(m_seats_lock);
          m_last_from[from] = taken_at;
        }
        ENetBuffer out{};
        out.data = datagram.data();
        out.dataLength = datagram.size();
        if (m_host)
        {
          if (m_hold_new && Orca::Netplay::HoldForRejoin(m_proxies.contains(from), datagram))
          {
            if (m_held.size() < MAX_HELD)
              m_held.emplace_back(from, std::move(datagram));
            continue;
          }
          const ENetSocket socket = ProxyFor(from);
          if (socket != ENET_SOCKET_NULL)
            enet_socket_send(socket, &m_server, &out, 1);
        }
        else if (from == m_host_seat && m_client_known)
        {
          enet_socket_send(m_standin, &m_client, &out, 1);
        }
      }
      if (m_host && !m_hold_new && !m_held.empty())
      {
        busy = true;
        for (auto& [from, datagram] : m_held)
        {
          ENetBuffer out{};
          out.data = datagram.data();
          out.dataLength = datagram.size();
          const ENetSocket socket = ProxyFor(from);
          if (socket != ENET_SOCKET_NULL)
            enet_socket_send(socket, &m_server, &out, 1);
        }
        m_held.clear();
      }
      const auto drain = [&](ENetSocket socket, int to_seat, bool learn_client) {
        for (int i = 0; i < 256; ++i)
        {
          ENetAddress from{};
          ENetBuffer in{};
          in.data = buffer.data();
          in.dataLength = buffer.size();
          const int got = enet_socket_receive(socket, &from, &in, 1);
          if (got <= 0)
            return;
          busy = true;
          if (learn_client)
          {
            m_client = from;
            m_client_known = true;
          }
          m_room->SendNetplay(
              to_seat, std::string_view(reinterpret_cast<const char*>(buffer.data()), got));
        }
      };
      if (m_host)
      {
        bool relay = false;
        for (auto& [seat, socket] : m_proxies)
        {
          drain(socket, seat, false);
          relay = relay || !m_room->NetplayDirect(seat);
        }
        Orca::Netplay::SetRelayInUse(relay);
      }
      else
      {
        drain(m_standin, m_host_seat, true);
      }
      if (!busy)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  ENetSocket ProxyFor(int seat)
  {
    if (const auto it = m_proxies.find(seat); it != m_proxies.end())
      return it->second;
    if (m_proxies.size() >= 16)
      return ENET_SOCKET_NULL;
    ENetAddress bound{};
    const ENetSocket socket = ENetInProcess::CreateSocket(&bound);
    if (socket == ENET_SOCKET_NULL)
    {
      ERROR_LOG_FMT(NETPLAY, "Orca netplay: no local endpoint for seat {}", seat);
      return socket;
    }
    NOTICE_LOG_FMT(NETPLAY, "Orca netplay: seat {} reaches NetPlay on virtual port {}", seat,
                   bound.port);
    m_proxies.emplace(seat, socket);
    {
      std::lock_guard lock(m_seats_lock);
      m_ports[seat] = bound.port;
    }
    return socket;
  }

  std::shared_ptr<Room> m_room;
  const bool m_host;
  const int m_host_seat;
  ENetAddress m_server{};
  std::map<int, ENetSocket> m_proxies;
  ENetSocket m_standin = ENET_SOCKET_NULL;
  ENetAddress m_standin_address{};
  ENetAddress m_client{};
  bool m_client_known = false;
  bool m_ok = false;
  std::atomic<bool> m_stop{false};
  std::atomic<bool> m_hold_new{false};
  std::deque<std::pair<int, std::string>> m_held;
  mutable std::mutex m_seats_lock;
  std::map<int, u16> m_ports;
  std::map<int, Clock::time_point> m_last_from;
  std::thread m_thread;
};

}  // namespace Orca::Netplay
