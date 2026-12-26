// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Mm.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <enet/enet.h>
#include <gtest/gtest.h>

namespace Orca::BoProto
{
namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// Every datagram the peer's host gets, with its size, before ENet reads it.
std::vector<std::pair<Clock::time_point, std::size_t>> s_arrivals;
int ENET_CALLBACK Record(ENetHost* host, ENetEvent*)
{
  s_arrivals.emplace_back(Clock::now(), host->receivedDataLength);
  return 0;
}

std::uint16_t FreeLoopbackPort()
{
  ENetAddress address{};
  enet_address_set_host_ip(&address, "127.0.0.1");
  ENetHost* host = enet_host_create(&address, 1, 1, 0, 0);
  if (!host)
    return 0;
  enet_socket_get_address(host->socket, &address);
  enet_host_destroy(host);
  return address.port;
}

// Her 0.2.53 (bug #739): the opener and the connect back to back lost some NATs' mapping. The
// connect's first packet now leaves OPEN_LEAD after the opener, and the peers still connect.
TEST(BoProtoMm, TheConnectLeavesOpenLeadAfterTheOpener)
{
  ASSERT_EQ(enet_initialize(), 0);
  ENetAddress address{};
  enet_address_set_host_ip(&address, "127.0.0.1");
  ENetHost* peer = enet_host_create(&address, 4, 3, 0, 0);
  ASSERT_NE(peer, nullptr);
  enet_socket_get_address(peer->socket, &address);
  s_arrivals.clear();
  peer->intercept = Record;

  MatchFound match;
  match.local_slot = 0;
  match.local_udp_port = FreeLoopbackPort();
  ASSERT_NE(match.local_udp_port, 0);
  Peer local;
  local.slot = 0;
  local.ip = "127.0.0.1";
  local.port = match.local_udp_port;
  local.local = true;
  Peer remote;
  remote.slot = 1;
  remote.ip = "127.0.0.1";
  remote.port = address.port;
  match.peers = {local, remote};

  Mm::Client client;
  std::atomic<bool> done = false;
  bool connected = false;
  std::thread connect([&] {
    connected = client.ConnectPeers(match);
    done = true;
  });
  const auto until = Clock::now() + 5s;
  while (!done && Clock::now() < until)
  {
    ENetEvent event{};
    if (enet_host_service(peer, &event, 5) > 0 && event.type == ENET_EVENT_TYPE_RECEIVE)
      enet_packet_destroy(event.packet);
  }
  connect.join();
  enet_host_destroy(peer);

  EXPECT_TRUE(connected) << client.Error();
  EXPECT_TRUE(client.Connected(match));
  ++match.peers[1].port;
  EXPECT_FALSE(client.Connected(match));
  std::optional<Clock::time_point> opener, first_connect;
  for (const auto& [when, size] : s_arrivals)
  {
    if (size == 1 && !opener)
      opener = when;
    else if (size > 1 && !first_connect)
      first_connect = when;
  }
  ASSERT_TRUE(opener);
  ASSERT_TRUE(first_connect);
  const auto gap = *first_connect - *opener;
  EXPECT_GE(gap, Mm::OPEN_LEAD - 5ms);  // loopback: arrival order and spacing as sent
  EXPECT_LT(gap, Mm::OPEN_LEAD + 900ms);
}

// Her 0.2.59 (bug report #831): a player whose search ended during the P2P connect disconnects
// with LEFT_DISCONNECT_DATA. The connect gives the match up at once, not after its timeout and
// not by going on to a session with a player who is gone. A plain disconnect is not one.
struct GiveUpRun
{
  bool connected = false;
  std::string error;
  Clock::duration took{};
};

GiveUpRun ConnectToPeerThatDisconnects(std::uint32_t data)
{
  GiveUpRun run;
  EXPECT_EQ(enet_initialize(), 0);
  ENetAddress address{};
  enet_address_set_host_ip(&address, "127.0.0.1");
  ENetHost* peer = enet_host_create(&address, 4, 3, 0, 0);
  EXPECT_NE(peer, nullptr);
  if (!peer)
    return run;
  enet_socket_get_address(peer->socket, &address);

  MatchFound match;
  match.local_slot = 0;
  match.local_udp_port = FreeLoopbackPort();
  Peer local;
  local.slot = 0;
  local.ip = "127.0.0.1";
  local.port = match.local_udp_port;
  local.local = true;
  Peer remote;
  remote.slot = 1;
  remote.ip = "127.0.0.1";
  remote.port = address.port;
  match.peers = {local, remote};

  Mm::Client client;
  std::atomic<bool> done = false;
  const auto start = Clock::now();
  std::thread connect([&] {
    run.connected = client.ConnectPeers(match);
    run.took = Clock::now() - start;
    done = true;
  });
  const auto until = Clock::now() + 10s;
  while (!done && Clock::now() < until)
  {
    ENetEvent event{};
    if (enet_host_service(peer, &event, 5) <= 0)
      continue;
    if (event.type == ENET_EVENT_TYPE_RECEIVE)
      enet_packet_destroy(event.packet);
    else if (event.type == ENET_EVENT_TYPE_CONNECT)
      enet_peer_disconnect(event.peer, data);
  }
  connect.join();
  enet_host_destroy(peer);
  run.error = client.Error();
  return run;
}

TEST(BoProtoMm, LeftDisconnectDataSpellsLeftAsHers)
{
  EXPECT_EQ(Mm::LEFT_DISCONNECT_DATA, 0x4C454654u);  // her OnlineSession.h: "LEFT"
}

TEST(BoProtoMm, APeerThatGaveTheMatchUpEndsTheConnectAtOnce)
{
  const auto run = ConnectToPeerThatDisconnects(Mm::LEFT_DISCONNECT_DATA);
  EXPECT_FALSE(run.connected);
  EXPECT_EQ(run.error, "peer gave the match up");
  EXPECT_LT(run.took, 3s);  // the connect's own timeout is 8 s
}

TEST(BoProtoMm, APlainDisconnectAfterTheConnectIsNoGiveUp)
{
  const auto run = ConnectToPeerThatDisconnects(0);
  EXPECT_TRUE(run.connected) << run.error;
}
}  // namespace
}  // namespace Orca::BoProto
