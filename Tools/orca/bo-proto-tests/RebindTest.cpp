// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// An isolated build of the client. Only the socket boundary, ENet events and time are scripted.
// In particular, do not emulate the client's choice of endpoint in the test.
#include <cstring>

#include <enet/enet.h>
#include <gtest/gtest.h>

#include "Common/Thread.h"
#include "Core/Orca/BoProto/Scheduler.h"

void Common::SetCurrentThreadName(const char*)
{
}

namespace
{
using namespace Orca::BoProto;
using namespace std::chrono_literals;
struct ReplayClock : TimeSync::Clock
{
  static inline time_point at{};
  static time_point now() { return at; }
};

ENetHost host{};
ENetPeer outgoing{}, incoming{};
ENetAddress source{};
std::deque<ENetPeer*> connects;
Wire::Bytes next;
Wire::Sync peer(11);
std::vector<ENetAddress> destinations;
Wire::Bytes last_sent;

int Service(ENetHost*, ENetEvent* event, unsigned)
{
  ReplayClock::at += 10ms;
  if (!connects.empty())
  {
    event->type = ENET_EVENT_TYPE_CONNECT;
    event->peer = connects.front();
    connects.pop_front();
    event->data = event->peer->address.port == 45009 ? 42 : 0;
    return 1;
  }
  if (ReplayClock::at != ReplayClock::time_point{} + 110ms)
    return 0;
  event->type = ENET_EVENT_TYPE_CONNECT;
  event->data = 42;
  event->peer = &incoming;
  return 1;
}

int ReceivePacket(ENetSocket, ENetAddress* from, ENetBuffer* buf, size_t)
{
  if (next.empty() || next.size() > buf->dataLength)
    return 0;
  *from = source;
  std::memcpy(buf->data, next.data(), next.size());
  const int n = static_cast<int>(next.size());
  next.clear();
  return n;
}

int SendPacket(ENetSocket, const ENetAddress* to, const ENetBuffer* buf, size_t)
{
  destinations.push_back(*to);
  const auto* bytes = static_cast<const std::uint8_t*>(buf->data);
  last_sent.assign(bytes, bytes + buf->dataLength);
  if (auto packet = Wire::Decode(last_sent))
    if (auto* game = std::get_if<Wire::Gameplay>(&*packet))
      for (const auto& msg : game->messages)
        if (auto reply = peer.Receive(msg, 0))
          next = Wire::Encode(Wire::Gameplay{{*reply}});
  return static_cast<int>(buf->dataLength);
}

void DestroyHost(ENetHost*) {}
}  // namespace

#define enet_host_create(...) (&host_for_test)
#define enet_host_destroy DestroyHost
#define enet_peer_reset(...) ((void)0)
#define enet_host_connect(...) (&outgoing_for_test)
#define enet_host_service Service
#define enet_socket_receive ReceivePacket
#define enet_socket_send SendPacket
static auto& host_for_test = host;
static auto& outgoing_for_test = outgoing;
#include "ReplayMm.inc"

namespace
{
void WithSyncedPeer(auto run)
{
  ReplayClock::at = {};
  destinations.clear();
  next.clear();
  peer = Wire::Sync(11);
  Mm::Client client;
  MatchFound match;
  match.local_slot = 0;
  match.local_udp_port = 45000;
  match.mode = 1;
  match.is_host = true;
  match.peers = {{1, "127.0.0.1", 45001}, {0}};
  match.peers.back().local = true;
  const_cast<Mm::Reply&>(client.Assignment()).connect_data[1] = 42;
  ASSERT_EQ(enet_address_set_host_ip(&incoming.address, "127.0.0.2"), 0);
  incoming.address.port = 45002;
  ASSERT_TRUE(client.ConnectPeers(match));
  ASSERT_EQ(destinations.size(), 1u);
  EXPECT_EQ(destinations.front().port, 45001);
  EXPECT_EQ(match.peers.front().ip, "127.0.0.2");
  EXPECT_EQ(match.peers.front().port, 45002);
  source = incoming.address;
  Control control(match);
  Transport transport(control, match, client);
  transport.BeginGame();
  for (int tick = 0; tick < 10 && !transport.Synced(); ++tick)
    ASSERT_TRUE(transport.Poll(ReplayClock::now()));
  ASSERT_TRUE(transport.Synced());
  run(client, transport);
}

void CheckEndpointChange(Mm::Client& client, Transport& transport, bool during_game)
{
  // A valid peer packet must reach the transport and its response must use that same endpoint.
  for (int phase = 0; phase <= int(during_game); ++phase)
  {
    if (phase)
    {
      ASSERT_EQ(enet_address_set_host_ip(&source, "127.0.0.3"), 0);
      source.port = 45003;
    }
    destinations.clear();
    next = Wire::Encode(Wire::Gameplay{{{peer.RemoteMagic(), Wire::Inputs{phase, {Pad{}}}}}});
    const auto received = client.Receive();
    EXPECT_TRUE(received && received->slot == 1) << "input from the new source was discarded";
    next = Wire::Encode(Wire::Ping{1234});
    ASSERT_TRUE(transport.Poll(ReplayClock::now()));
    EXPECT_EQ(last_sent, Wire::Encode(Wire::Ping{1234, true}));
    ASSERT_TRUE(client.Send(1, Wire::Encode(Wire::Probe{})));
    EXPECT_GE(destinations.size(), 2u) << "no pong after source change";
    for (const auto& dest : destinations)
    {
      EXPECT_EQ(dest.host, source.host);
      EXPECT_EQ(dest.port, source.port);
    }
  }
}

TEST(BoRoute, ThreePeersOneRebindAtConnect)
{
  ReplayClock::at = {};
  destinations.clear();
  next.clear();
  Mm::Client client;
  MatchFound match{5, true, 0, 45000,
                   {{0, {}, 0, {}, {}, true}, {1, "127.0.0.1", 45001},
                    {2, "127.0.0.1", 45002}, {3, "127.0.0.1", 45003}}, {}, {{0, 1, 0, 1}}};
  const_cast<Mm::Reply&>(client.Assignment()).connect_data[2] = 42;
  std::array<ENetPeer, 3> arrivals{};
  const u16 ports[] = {45001, 45009, 45003};
  for (int i = 0; i < 3; ++i)
  {
    ASSERT_EQ(enet_address_set_host_ip(&arrivals[i].address, "127.0.0.1"), 0);
    arrivals[i].address.port = ports[i];
  }
  connects = {&arrivals[2], &arrivals[1], &arrivals[0]};
  ASSERT_TRUE(client.ConnectPeers(match));
  Control control(match, ControlOptions{.links_only = true});
  Transport transport(control, match, client);
  transport.BeginGame(42);
  for (int i = 0; i < 3; ++i)
  {
    source = arrivals[i].address;
    next = Wire::Encode(Wire::Ping{1});
    const auto packet = client.Receive();
    ASSERT_TRUE(packet);
    EXPECT_EQ(packet->slot, i + 1);
    ASSERT_TRUE(client.Send(packet->slot, packet->bytes));
    EXPECT_EQ(destinations.back().port, ports[i]);
  }
  // An unknown gameplay source cannot identify a slot by shared magic.
  // Finish all three handshakes so a mistaken singles Track would be armed.
  for (int i = 0; i < 3; ++i)
  {
    source = arrivals[i].address;
    for (int n = 0; n < 5; ++n)
    {
      next = Wire::Encode(Wire::Gameplay{{{42, Wire::SyncResponse{u16(10 + i)}}}});
      ASSERT_TRUE(transport.Poll(ReplayClock::now()));
    }
  }
  ASSERT_TRUE(transport.Synced());
  source.port = 45002;
  next = Wire::Encode(Wire::Gameplay{{{42, Wire::Inputs{0, {Pad{}}}}}});
  EXPECT_FALSE(client.Receive());
  for (int slot = 1; slot <= 3; ++slot)
  {
    ASSERT_TRUE(client.Send(slot, Wire::Encode(Wire::Probe{})));
    EXPECT_EQ(destinations.back().port, ports[slot - 1]);
  }
}

TEST(BoRoute, DuplicateConnectDataCannotSelectFirstRoomPeer)
{
  ReplayClock::at = {};
  destinations.clear();
  next.clear();
  Mm::Client client;
  MatchFound match{3, true, 0, 45000,
                   {{0, {}, 0, {}, {}, true}, {2, "127.0.0.1", 45002},
                    {3, "127.0.0.1", 45003}}, {}, {}, 0};
  auto& data = const_cast<Mm::Reply&>(client.Assignment()).connect_data;
  data[2] = data[3] = 42;
  std::array<ENetPeer, 3> arrivals{};
  const u16 ports[] = {45009, 45003, 45002};
  for (int i = 0; i < 3; ++i)
  {
    ASSERT_EQ(enet_address_set_host_ip(&arrivals[i].address, "127.0.0.1"), 0);
    arrivals[i].address.port = ports[i];
  }
  connects = {&arrivals[0], &arrivals[1], &arrivals[2]};
  ASSERT_TRUE(client.ConnectPeers(match));
  EXPECT_EQ(match.peers[1].port, 45002);
  EXPECT_EQ(match.peers[2].port, 45003);
}

TEST(BoRoute, F3ChangedAtConnect)
{
  WithSyncedPeer([](auto& client, auto& transport) { CheckEndpointChange(client, transport, false); });
}

TEST(BoRoute, F3ChangedDuringGameplay)
{
  WithSyncedPeer([](auto& client, auto& transport) { CheckEndpointChange(client, transport, true); });
}

TEST(BoRoute, SpoofCannotMovePeer)
{
  WithSyncedPeer([](Mm::Client& client, Transport& transport) {
    const auto magic = peer.RemoteMagic();
    ASSERT_NE(magic, 0);
    ASSERT_EQ(enet_address_set_host_ip(&source, "127.0.0.3"), 0);
    source.port = 45003;
    const Wire::Inputs input{0, {Pad{}}};
    const auto wrong = static_cast<std::uint16_t>(magic ^ 1);
    auto reject = [&](const Wire::Datagram& packet) {
      next = Wire::Encode(packet);
      ASSERT_FALSE(next.empty());
      EXPECT_FALSE(client.Receive());
      ASSERT_TRUE(client.Send(1, Wire::Encode(Wire::Probe{})));
      EXPECT_EQ(destinations.back().host, incoming.address.host);
      EXPECT_EQ(destinations.back().port, incoming.address.port);
    };
    reject(Wire::Ping{1234});
    reject(Wire::Gameplay{{{wrong, input}}});
    reject(Wire::Gameplay{{{magic, Wire::Disconnect{}}}});
    reject(Wire::Gameplay{{{magic, input}, {wrong, Wire::InputAck{0, 0}}}, true});
    reject(Wire::Gameplay{{{magic, Wire::Inputs{9999, {Pad{}}}}}});
    ASSERT_EQ(enet_address_set_host_ip(&source, "192.0.2.1"), 0);
    reject(Wire::Gameplay{{{magic, input}}});
    transport.EndGame();
    ASSERT_EQ(enet_address_set_host_ip(&source, "127.0.0.3"), 0);
    reject(Wire::Gameplay{{{magic, input}}});
  });
}

TEST(BoRoute, RepeatedRebindAndDelayedInput)
{
  WithSyncedPeer([](Mm::Client& client, Transport& transport) {
    const auto magic = peer.RemoteMagic();
    for (int frame = 0; frame < 12; ++frame)
    {
      const auto old = source;
      ++source.port;
      next = Wire::Encode(Wire::Gameplay{{{magic, Wire::Inputs{frame, {Pad{}}}},
                                         {magic, Wire::InputAck{frame, 0}}}, true});
      const auto copy = next;
      ASSERT_TRUE(transport.Poll(ReplayClock::now()));
      destinations.clear();
      ASSERT_TRUE(transport.Flush(1, 0, {}));
      ASSERT_FALSE(destinations.empty());  // the new input made it through to the ack queue
      EXPECT_EQ(destinations.back().port, source.port);
      const auto current = source;
      source = old;
      next = copy;
      EXPECT_FALSE(client.Receive());
      ASSERT_TRUE(client.Send(1, Wire::Encode(Wire::Probe{})));
      EXPECT_EQ(destinations.back().port, current.port);
      source = current;
    }
  });
}

TEST(BoRoute, LimitWrongMagicGuessesAndRecover)
{
  WithSyncedPeer([](Mm::Client& client, Transport&) {
    ++source.port;
    const auto magic = peer.RemoteMagic();
    const Wire::Inputs input{0, {Pad{}}};
    for (int i = 0; i < 8; ++i)
    {
      const auto wrong = static_cast<std::uint16_t>(magic ^ (i + 1));
      next = Wire::Encode(Wire::Gameplay{{{wrong, input}}});
      EXPECT_FALSE(client.Receive());
    }
    next = Wire::Encode(Wire::Gameplay{{{magic, input}}});
    EXPECT_FALSE(client.Receive());
    ReplayClock::at += 1s;
    next = Wire::Encode(Wire::Gameplay{{{magic, input}}});
    ASSERT_TRUE(client.Receive());
    ASSERT_TRUE(client.Send(1, Wire::Encode(Wire::Probe{})));
    EXPECT_EQ(destinations.back().port, source.port);
  });
}
}  // namespace
