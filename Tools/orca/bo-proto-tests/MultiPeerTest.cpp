// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BrawlOnline/ProtoPads.h"
#include "Core/Orca/BrawlOnline/ProtoResult.h"
#include "Core/Orca/BrawlOnline/ProtoTwos.h"
#include "Core/Orca/BrawlOnline/ProtoTicket.h"
#include "Core/Orca/BoProto/Scheduler.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>

#include <gtest/gtest.h>

#include "BrawlOnline/Online/Timeouts.h"
#include "BrawlOnline/Rollback/GameplaySession.h"

namespace Orca::BoProto
{
namespace
{
using namespace std::chrono_literals;
constexpr int REMOTES[] = {0, 1, 3};

::Online::Match Ticket(int local)
{
  ::Online::Match ticket;
  ticket.mode = 5;
  ticket.local_player_index = local;
  ticket.is_host = local == 0;
  ticket.twos_splits = {{0, 1, 0, 1}, {0, 0, 1, 1}, {0, 1, 1, 0}};
  for (int slot : {3, 2, 0, 1})
  {
    auto& player = ticket.players.emplace_back();
    player.port = slot + 1;
    player.is_local = slot == local;
  }
  return ticket;
}

TEST(BoControl, FourPlayerAdmission)
{
  using Backend::MatchForTicket;
  auto ticket = Ticket(2);
  for (const auto* flag : {"", "1", "yes", "11", "1 "})
    EXPECT_TRUE(MatchForTicket(ticket, flag));
  EXPECT_FALSE(MatchForTicket(ticket, "0"));
  ticket.mode = 0;
  EXPECT_FALSE(MatchForTicket(ticket, ""));
  ticket.mode = 5;
  ticket.twos_splits = {};
  EXPECT_FALSE(MatchForTicket(ticket, ""));
  ticket.twos_splits = {{0, 1, 0, 2}};
  EXPECT_FALSE(MatchForTicket(ticket, ""));
  ticket.twos_splits = {{0, 1, 0, 0}};
  EXPECT_FALSE(MatchForTicket(ticket, ""));
  ticket = Ticket(2);
  ticket.players[0].port = 1;
  EXPECT_FALSE(MatchForTicket(ticket, ""));
  ticket = Ticket(2);
  ticket.players[1].is_local = false;
  EXPECT_FALSE(MatchForTicket(ticket, ""));
  ticket = Ticket(2);
  ticket.players.pop_back();
  EXPECT_FALSE(MatchForTicket(ticket, ""));
  ticket = Ticket(2);
  ticket.mode = 3;
  ticket.room_teams = true;
  ticket.room_host_port = 3;
  EXPECT_FALSE(MatchForTicket(ticket, "0"));
  const auto room = MatchForTicket(ticket, "");
  ASSERT_TRUE(room);
  EXPECT_TRUE(room->is_host);
  EXPECT_EQ(room->local_slot, 2);
  ticket = Ticket(2);
  ticket.mode = 0;
  ticket.players.resize(2);
  EXPECT_TRUE(MatchForTicket(ticket, "0"));
  const auto singles = MatchForTicket(ticket, "");
  ASSERT_TRUE(singles);
  EXPECT_EQ(singles->local_slot, 1);
  EXPECT_EQ(singles->peers[0].slot, 0);
}

TEST(BoControl, RawAndPunchedTicketsKeepServerIdentityAcrossDeciderRemap)
{
  const char* raw = R"({"type":"get-ticket-resp","matchId":"m","isHost":true,"players":[
    {"port":1,"isLocalPlayer":false,"ipAddress":"127.0.0.1:42000"},
    {"port":3,"isLocalPlayer":true,"ipAddress":"127.0.0.1:42001"}]})";
  const auto room = Mm::ParseReply(raw, 3, 42001);
  ASSERT_TRUE(room && room->match);
  for (int mode : {0, 1, 2, 3})
  {
    auto ticket = Ticket(2);
    ticket.mode = mode;
    ticket.is_host = true;
    ticket.players = {ticket.players[2], ticket.players[1]};
    ticket.room_host_port = mode == 3 ? 3 : 0;
    const auto punched = Backend::MatchForTicket(ticket, "");
    const auto reply = Mm::ParseReply(raw, mode, 42001);
    ASSERT_TRUE(punched && reply && reply->match);
    EXPECT_EQ(punched->local_slot, mode == 3 ? 2 : 0);
    EXPECT_EQ(reply->match->local_slot, punched->local_slot);
    for (int i : {0, 1})
    {
      const auto& peer = punched->peers[i];
      EXPECT_EQ(peer.server_slot, ticket.players[i].port - 1);
      EXPECT_EQ(peer.slot, reply->match->peers[i].slot);
      EXPECT_EQ(reply->connect_data[peer.slot], room->connect_data[peer.server_slot]);
    }
  }
}

TEST(BoControl, PairRoomUsesPartyPortsOnlyWithTwosEnabled)
{
  auto ticket = Ticket(2);
  ticket.mode = 3;
  ticket.twos_splits.clear();
  ticket.pair_room = true;
  ticket.players.resize(2);
  ticket.room_host_port = 4;
  EXPECT_FALSE(Backend::MatchForTicket(ticket, "0"));
  const auto pair = Backend::MatchForTicket(ticket, "");
  ASSERT_TRUE(pair);
  EXPECT_TRUE(pair->pair_room);
  EXPECT_FALSE(pair->is_host);
  EXPECT_EQ(pair->local_slot, 2);
  EXPECT_EQ(Control(*pair).Ports(), 12);
  ticket.room_host_port = 1;
  EXPECT_FALSE(Backend::MatchForTicket(ticket, ""));
}

TEST(BoControl, TwosDeadlinesAndOffRace)
{
  using Group = Backend::TwosGroup;
  Group g("first");
  Group::Clock::time_point start{};
  EXPECT_EQ(g.Seconds(start), 0);
  g.ReadyUp(start);
  g.ReadyUp(start + 10s);  // More state messages do not extend the timer.
  EXPECT_EQ(g.Seconds(start + 44s + 999ms), 1);
  EXPECT_FALSE(g.Expired(start + 44s + 999ms, false));
  EXPECT_TRUE(g.Expired(start + 45s, false));
  EXPECT_FALSE(g.Expired(start + 45s, true));
  g.Locked();
  ASSERT_TRUE(g.EnterBarrier());
  EXPECT_FALSE(g.MatchOff("first"));
  g.ReadyUp(start + 100s);
  EXPECT_EQ(g.Seconds(start + 100s), 45);
  EXPECT_FALSE(g.MatchOff("first"));
  Group next("second");
  EXPECT_FALSE(next.MatchOff("first"));
  EXPECT_TRUE(next.MatchOff("second"));
  EXPECT_FALSE(next.EnterBarrier());
  EXPECT_EQ(Group::LostPeer(1, false, "").kind, Group::Kind::Search);
  EXPECT_EQ(Group::LostPeer(2, true, "").kind, Group::Kind::Search);
  EXPECT_EQ(Group::LostPeer(2, false, "").kind, Group::Kind::Idle);
  EXPECT_EQ(Group::Failed(8).avoid_ports, 8);
}

namespace Requeue
{
using Clock = TimeSync::Clock;
constexpr int SESSION_PLAYERS = 4;
#include "QueueSettings.inc"
struct State
{
  const ::Online::Match* match;
};
struct Options
{
  Matchmaking::SearchSettings settings;
};
#include "TwosRequeue.inc"

TEST(BoControl, TwosRequeuesOnceWithFailedRemotePortsWithinThirtySeconds)
{
  auto match = Ticket(2);
  match.match_id = "first";
  for (auto& player : match.players)
    player.uid = std::to_string(player.port);
  Clock::time_point now{};
  for (auto delay : {29999ms, 30000ms})
  {
    Record(Backend::TwosGroup::Failed(0b1110), {&match}, now);
    Options options;
    Apply(5, options, now + delay);
    EXPECT_EQ(options.settings.requeue, delay < 30s);
    if (delay < 30s)
    {
      EXPECT_EQ(options.settings.after, "first");
      EXPECT_EQ(options.settings.avoid, (std::vector<std::string>{"4", "2"}));
    }
    Options again;
    Apply(5, again, now + delay);
    EXPECT_FALSE(again.settings.requeue);
  }
}
}  // namespace Requeue

TEST(BoControl, FourPlayerSelectedRoutes)
{
  const auto match = Backend::MatchForTicket(Ticket(2), "");
  ASSERT_TRUE(match);
  std::array<ENetPeer, 4> peers{};
  for (int i = 0; i < 4; ++i)
  {
    peers[i].address.host = 1;
    peers[i].address.port = 46000 + i;
    peers[i].state = ENET_PEER_STATE_CONNECTED;
  }
  std::array selected{&peers[3], &peers[0], &peers[1]};
  const auto routes = Backend::SelectRoutes(*match, {peers, selected});
  ASSERT_TRUE(routes);
  for (int i : REMOTES)
    EXPECT_EQ(routes->Find(peers[i].address), i);
  EXPECT_EQ(routes->Find(peers[2].address), -1);
  selected[2] = nullptr;
  EXPECT_FALSE(Backend::SelectRoutes(*match, {peers, selected}));
  selected[2] = selected[1];
  EXPECT_FALSE(Backend::SelectRoutes(*match, {peers, selected}));
  selected[2] = &peers[1];
  peers[1].state = ENET_PEER_STATE_DISCONNECTED;
  EXPECT_FALSE(Backend::SelectRoutes(*match, {peers, selected}));
}

TEST(BoControl, PartialHandshakeOrDepartureDoesNotUnpinASharedMagic)
{
  Mm::Rebind routes;
  Wire::Queue queue(42, 17);
  const auto bytes = Wire::Encode(Wire::Gameplay{{{42, Wire::Inputs{0, {Pad{}}}}}});
  ENetAddress source{};
  ASSERT_EQ(enet_address_set_host_ip(&source, "127.0.0.1"), 0);
  for (auto mask : {0b1001, 0b1011})
  {
    routes.Begin(mask);
    routes.Track(3, queue);
    EXPECT_EQ(routes.Accept(source.host, 42003, bytes), -1);
    routes.Track(0, queue);
    EXPECT_EQ(routes.Accept(source.host, 42003, bytes), -1);
  }
  routes.Begin(0b1000);
  EXPECT_EQ(routes.Accept(source.host, 42003, bytes), -1);
  routes.Track(3, queue);
  EXPECT_EQ(routes.Accept(source.host, 42003, bytes), 3);
  EXPECT_EQ(routes.Accept(source.host, 42004, bytes), -1);
}

TEST(BoControl, FourPlayerRoutesFollowEachSelectedAddressFamily)
{
  const auto match = Backend::MatchForTicket(Ticket(2), "");
  ASSERT_TRUE(match);
  std::array<ENetPeer, 3> v4{}, v6{};
  std::array selected4{&v4[0], &v4[1], &v4[2]};
  std::array selected6{&v6[0], &v6[1], &v6[2]};
  std::array<::Online::Endpoint, 3> connected{};
  for (int i = 0; i < 3; ++i)
  {
    ASSERT_EQ(enet_address_set_host_ip(&v4[i].address, "127.0.0.1"), 0);
    ASSERT_EQ(enet_address_set_host_ipv6(&v6[i].address, "fd00::1"), 0);
    v4[i].address.port = v6[i].address.port = 46000 + i;
    v4[i].state = v6[i].state = ENET_PEER_STATE_CONNECTED;
    connected[i] = {i == 1 ? "127.0.0.1" : "fd00::1", v4[i].address.port};
  }
  const auto routes = [&] {
    return Backend::SelectRoutes(*match, {v4, selected4}, {v6, selected6}, connected);
  };
  v4[2].state = ENET_PEER_STATE_CONNECTING;
  auto chosen = routes();
  ASSERT_TRUE(chosen);
  EXPECT_EQ(chosen->Find(v6[0].address), 3);
  EXPECT_EQ(chosen->Find(v4[1].address), 0);
  EXPECT_EQ(chosen->Find(v6[2].address), 1);
  EXPECT_EQ(chosen->Find(v4[0].address), -1);
  EXPECT_EQ(chosen->Find(v6[1].address), -1);
  ++connected[1].port;
  EXPECT_FALSE(routes());
  --connected[1].port;
  selected6[0] = nullptr;
  EXPECT_FALSE(routes());
  EXPECT_TRUE(Backend::LocalPeer(v6[0].address));
  ASSERT_EQ(enet_address_set_host_ipv6(&v6[0].address, "2001:db8::1"), 0);
  EXPECT_FALSE(Backend::LocalPeer(v6[0].address));
}

// 12-21 cross-play: both stock seats connected to Orca at the same instant as Orca to them
// ("Overwriting ENetPeer" twice), and her client releases its ENet host as its session starts, a
// millisecond after matchmaking's settle. Orca then saw the selected ENetPeers not CONNECTED and
// refused the start (1 of 9 FFA starts in xp264, again in xp962 FFA run 2).
TEST(BoControl, SimultaneousConnectStartsOnTheSurvivingDuplicate)
{
  const auto match = Backend::MatchForTicket(Ticket(2), "");
  ASSERT_TRUE(match);
  // Rows in ticket order minus the local seat: P4 (slot 3), P1 (slot 0), P2 (slot 1).
  std::array<ENetPeer, 6> peers{};
  std::array<::Online::Endpoint, 3> connected{};
  for (int i = 0; i < 6; ++i)
  {
    ASSERT_EQ(enet_address_set_host_ip(&peers[i].address, "127.0.0.1"), 0);
    peers[i].address.port = static_cast<u16>(47522 + i % 3);
    peers[i].state = ENET_PEER_STATE_CONNECTED;
  }
  for (int i = 0; i < 3; ++i)
    connected[i] = {"127.0.0.1", static_cast<u16>(47522 + i)};
  std::array selected{&peers[0], &peers[1], &peers[2]};
  peers[0].state = ENET_PEER_STATE_DISCONNECTED;
  peers[2].state = ENET_PEER_STATE_ZOMBIE;
  const auto expect = [](const std::optional<Backend::Routes>& routes) {
    ASSERT_TRUE(routes);
    EXPECT_EQ(routes->endpoints[3]->port, 47522);
    EXPECT_EQ(routes->endpoints[0]->port, 47523);
    EXPECT_EQ(routes->endpoints[1]->port, 47524);
    EXPECT_FALSE(routes->endpoints[2]);
  };
  // The duplicate connection that stayed up serves, with or without matchmaking's list.
  expect(Backend::SelectRoutes(*match, {peers, selected}));
  expect(Backend::SelectRoutes(*match, {peers, selected}, {}, connected));
  // No connected peer at that address (the peer released its ENet host): matchmaking's connected
  // address, as her client routes. Without that list there is no route.
  peers[3].address.port = 47599;
  peers[3].state = ENET_PEER_STATE_DISCONNECTED;
  EXPECT_FALSE(Backend::SelectRoutes(*match, {peers, selected}));
  expect(Backend::SelectRoutes(*match, {peers, selected}, {}, connected));
  // Every peer released, as xp962 FFA run 2's game 2 start saw.
  for (auto& peer : peers)
    peer.state = ENET_PEER_STATE_DISCONNECTED;
  expect(Backend::SelectRoutes(*match, {peers, selected}, {}, connected));
  // A row matchmaking selected no peer for, or a list that disagrees with the selected peer, has none.
  selected[1] = nullptr;
  EXPECT_FALSE(Backend::SelectRoutes(*match, {peers, selected}, {}, connected));
  selected[1] = &peers[1];
  peers[1].state = ENET_PEER_STATE_CONNECTED;
  ++connected[1].port;
  EXPECT_FALSE(Backend::SelectRoutes(*match, {peers, selected}, {}, connected));
  --connected[1].port;
  // A refused start is told on the wire, to every row's last known address.
  peers[1].state = ENET_PEER_STATE_DISCONNECTED;
  for (const std::span<const ::Online::Endpoint> list :
       {std::span<const ::Online::Endpoint>{}, std::span<const ::Online::Endpoint>{connected}})
  {
    const auto refusal = Backend::RefusalRoutes(*match, {peers, selected}, list);
    EXPECT_EQ(refusal.endpoints[3]->port, 47522);
    EXPECT_EQ(refusal.endpoints[0]->port, 47523);
    EXPECT_EQ(refusal.endpoints[1]->port, 47524);
    EXPECT_FALSE(refusal.endpoints[2]);
  }
}

// The race itself on real ENet hosts (12-21, xp962 FFA run 2): Orca and three stock seats connect to
// each other at once, Orca keeps each player's first CONNECT (matchmaking's overwrite), then her
// client starts its session and releases its ENet host a millisecond after the settle. Orca's
// selected ENetPeers are no longer CONNECTED; the start routes on matchmaking's connected addresses.
TEST(BoControl, PeersReleasedAMillisecondAfterTheSettleStillRoute)
{
  ASSERT_EQ(enet_initialize(), 0);
  const auto match = Backend::MatchForTicket(Ticket(2), "");
  ASSERT_TRUE(match);
  ENetAddress any{};
  ASSERT_EQ(enet_address_set_host_ip(&any, "127.0.0.1"), 0);
  ENetHost* orca = enet_host_create(&any, 8, 3, 0, 0);
  ASSERT_NE(orca, nullptr);
  ENetAddress self{};
  enet_socket_get_address(orca->socket, &self);
  std::array<ENetHost*, 3> stock{};
  std::array<ENetAddress, 3> where{};
  for (int i = 0; i < 3; ++i)
  {
    stock[i] = enet_host_create(&any, 4, 3, 0, 0);
    ASSERT_NE(stock[i], nullptr);
    enet_socket_get_address(stock[i]->socket, &where[i]);
  }
  for (int i = 0; i < 3; ++i)
  {
    ASSERT_TRUE(enet_host_connect(orca, &where[i], 3, 0));
    ASSERT_TRUE(enet_host_connect(stock[i], &self, 3, 0));
  }
  const auto service = [](ENetHost* host, const auto& on) {
    ENetEvent event;
    while (enet_host_service(host, &event, 0) > 0)
    {
      if (event.type == ENET_EVENT_TYPE_RECEIVE)
        enet_packet_destroy(event.packet);
      on(event);
    }
  };
  const auto none = [](const ENetEvent&) {};
  std::array<ENetPeer*, 3> selected{};
  for (int round = 0; round < 500 && std::ranges::count(selected, nullptr); ++round)
  {
    service(orca, [&](const ENetEvent& e) {
      for (int i = 0; i < 3; ++i)
        if (e.type == ENET_EVENT_TYPE_CONNECT && !selected[i] && e.peer->address.port == where[i].port)
          selected[i] = e.peer;
    });
    for (auto* host : stock)
      service(host, none);
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_EQ(std::ranges::count(selected, nullptr), 0);
  std::array<::Online::Endpoint, 3> connected{};
  for (int i = 0; i < 3; ++i)
    connected[i] = {"127.0.0.1", where[i].port};
  const Backend::PunchedPeers v4{{orca->peers, orca->peerCount}, selected};
  ASSERT_TRUE(Backend::SelectRoutes(*match, v4, {}, connected));

  // Her session starts: P2PLink's release disconnects every peer of her host (data 0, not LEFT).
  for (auto* host : stock)
    for (size_t i = 0; i < host->peerCount; ++i)
      if (host->peers[i].state != ENET_PEER_STATE_DISCONNECTED)
        enet_peer_disconnect(&host->peers[i], 0);
  const auto up = [&] {
    return std::ranges::any_of(std::span(orca->peers, orca->peerCount), [](const ENetPeer& p) {
      return p.state == ENET_PEER_STATE_CONNECTED;
    });
  };
  for (int round = 0; round < 500 && up(); ++round)
  {
    for (auto* host : stock)
      service(host, none);
    service(orca, none);
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_FALSE(up());
  // The ENet states alone have no route (0.9.962 refused here); matchmaking's list does, as hers.
  EXPECT_FALSE(Backend::SelectRoutes(*match, v4));
  const auto routes = Backend::SelectRoutes(*match, v4, {}, connected);
  ASSERT_TRUE(routes);
  EXPECT_EQ(routes->endpoints[3]->port, where[0].port);
  EXPECT_EQ(routes->endpoints[0]->port, where[1].port);
  EXPECT_EQ(routes->endpoints[1]->port, where[2].port);
  for (auto* host : stock)
    enet_host_destroy(host);
  enet_host_destroy(orca);
}

TEST(BoControl, RefusedStartSendsHerLeaveToEveryRemote)
{
  for (int local : {2, 0})
  {
    const auto match = Backend::MatchForTicket(Ticket(local), "");
    ASSERT_TRUE(match);
    std::map<int, int> leaves;
    for (const auto& packet : Backend::RefusalPackets(*match, "could not start"))
    {
      const auto datagram = Wire::Decode(packet.bytes);
      ASSERT_TRUE(datagram);
      const auto* control = std::get_if<Wire::Control>(&*datagram);
      ASSERT_TRUE(control);
      picojson::value v;
      ASSERT_TRUE(picojson::parse(v, control->json).empty()) << control->json;
      EXPECT_EQ(v.get("t").to_str(), "leave");
      EXPECT_EQ(v.get("slot").get<double>(), local);
      EXPECT_NE(v.get("why").to_str().find("could not start"), std::string::npos);
      ++leaves[packet.slot];
    }
    std::map<int, int> expected;
    for (int slot = 0; slot < 4; ++slot)
      if (slot != local)
        expected[slot] = 3;  // her SendLeave: three copies
    EXPECT_EQ(leaves, expected);
  }
}

Pad Input(int value)
{
  Pad pad{};
  pad[3] = static_cast<u8>(value);
  return pad;
}

TEST(BoScheduler, SparseRoomUsesOriginalPortsOnEveryPass)
{
  MatchFound room{3, false, 0, 0, {{0}, {2}, {3}}};
  room.room_host = 2;
  Control control(room);
  EXPECT_EQ(RulesForGame(control, 7).ports, 0);
  const auto rules = RulesForGame(control, 13);
  ASSERT_EQ(rules.ports, 13);
  Pads raw{};
  raw[0] = Input(3);
  Gprb::PeerData::SetGoneMarker(raw[2].data());
  const auto first = NormalizePads(raw, rules, 32);
  EXPECT_EQ(first.gone, (std::array<u8, 4>{0, 0, 1, 0}));
  EXPECT_TRUE(Net::IsUnplugged(RingPads(first)[1]));
  EXPECT_EQ(RingPads(first)[2], Net::Pad{});
  raw[2] = Input(4);
  const auto replay = NormalizePads(raw, rules, 32);
  EXPECT_EQ(replay.gone, (std::array<u8, 4>{}));
  EXPECT_EQ(Net::DecodePad(RingPads(replay)[2]).button, 4);
  EXPECT_EQ(RingPads(first)[0], RingPads(replay)[0]);
}

TEST(BoScenario, RingPadsFollowReplayedGuestInputs)
{
  Pads raw{};
  for (int i = 0; i < 4; ++i)
  {
    raw[i] = Input(1 << i);
    raw[i][0x30] = 20 + i;
    raw[i][0x35] = 90 + i;
  }
  const auto read = [&] { return RingPads(NormalizePads(raw, PadRules{15}, 32)); };
  const auto pads = read();
  for (int i = 0; i < 4; ++i)
  {
    const auto gc = Net::DecodePad(pads[i]);
    EXPECT_TRUE(gc.isConnected);
    EXPECT_EQ(gc.button, 1 << i);
    EXPECT_EQ(gc.stickX, 148 + i);
    EXPECT_EQ(gc.triggerRight, 90 + i);
  }
  raw[0][0x3f] = 2;
  raw[1][0x38] = 0xff;
  Gprb::PeerData::SetGoneMarker(raw[3].data());
  EXPECT_TRUE(Net::IsUnplugged(read()[0]));
  EXPECT_TRUE(Net::IsUnplugged(read()[1]));
  EXPECT_EQ(read()[3], Net::Pad{});
  raw[3] = Input(4);
  EXPECT_EQ(Net::DecodePad(read()[3]).button, 4);
  EXPECT_EQ(read()[2], pads[2]);
}

// Four real protocol stacks on one virtual clock. Datagrams sent in one
// round become visible to all receivers together at the next round.
using Mail = std::array<std::deque<Mm::Client::Packet>, 4>;

struct Seat final : IMachine
{
  int port;
  MatchFound match;
  Control control;
  std::deque<Mm::Client::Packet> inbox;
  Transport transport;
  std::unique_ptr<Scheduler> scheduler;
  bool initialized = false, sync_ready = false, countdown = false, running = false;
  int frame = -1;
  std::map<int, AppliedPads> history;

  Seat(int slot, Mail& mail) : Seat(Ticket(slot), mail, ControlOptions{42}) {}

  Seat(const ::Online::Match& ticket, Mail& mail, ControlOptions options)
      : port(ticket.local_player_index), match(Backend::MatchForTicket(ticket, "").value()),
        control(match, options),
        transport(control, match,
                  [this, &mail](int dst, const auto& bytes) {
                    mail[dst].push_back({port, bytes});
                    return true;
                  },
                  [this]() -> std::optional<Mm::Client::Packet> {
                    if (inbox.empty())
                      return {};
                    auto packet = std::move(inbox.front());
                    inbox.pop_front();
                    return packet;
                  })
  {
  }

  bool Save(int) override { return true; }
  bool Load(int) override { return true; }
  Pad Sample() override { return Input(0x20 + port); }
  void Resimulate(bool) override {}
  bool Late() override { return false; }
  void Adjust(Pace) override {}
  void Apply(int at, const AppliedPads& pads) override
  {
    frame = at;
    history[at] = pads;
  }

  Observation Observe() override
  {
    Observation obs;
    obs.checksum.game_frame = frame + START_GAME_FRAME;
    const auto& pads = history.at(frame);
    for (int i = 0; i < 4; ++i)
      obs.checksum.crc = (obs.checksum.crc << 8) | (pads.gone[i] ? 255 : pads.slots[i][3]);
    obs.game_set = frame >= 64;
    obs.winner = 0;
    return obs;
  }

  void Pump(TimeSync::Clock::time_point now)
  {
    ASSERT_TRUE(transport.Poll(now)) << transport.EndReason();
    for (const auto& event : transport.TakeEvents())
    {
      using Kind = ControlEvent::Kind;
      if (event.kind == Kind::SetupDecided)
      {
        ASSERT_EQ(control.Setup().teams, match.room_teams || control.TwosTeams());
        for (int i = 0; i < 4; ++i)
        {
          const auto& player = control.Setup().players[i];
          ASSERT_EQ(bool(player), bool(control.Ports() & (1 << i)));
          if (player)
            ASSERT_EQ(player->team, control.TwosTeams() ? (*control.TwosTeams())[i] :
                                    match.room_teams ? i % 2 : Gprb::Session::NO_TEAM);
        }
      }
      if (event.kind == Kind::SyncReady)
        sync_ready = true;
      if (event.kind == Kind::BarrierPassed)
      {
        countdown = true;
        transport.BeginGame(10 + port + 4 * control.CurrentGame().match_index);
      }
      if (event.kind == Kind::GameStart)
        running = true;
    }
    if (initialized || control.Setup().game != control.CurrentGame().match_index + 1 ||
        !control.Init({}))
      return;
    std::array<u8, 52> key{};
    key[11] = control.Setup().teams;
    for (int i = 0; i < 4; ++i)
      if (const auto& player = control.Setup().players[i]; player && key[11])
        key[36 + i * 5] = player->team;
    ASSERT_TRUE(control.SetupReady(key, (port << 12) | (1 << port), control.Ports()));
    initialized = true;
  }
};

void PlayFfaRoom(bool host_leaves)
{
  for (const u8 ports : {0xd, 0xf})
  {
    SCOPED_TRACE(int(ports));
    Mail mail;
    TimeSync::Clock::time_point now{};
    std::vector<std::unique_ptr<Seat>> seats;
    for (int port = 0; port < 4; ++port)
    {
      if (!(ports & (1 << port)))
        continue;
      auto ticket = Ticket(port);
      ticket.mode = 3;
      ticket.room_host_port = 3;
      ticket.room_pickers = 8;
      ticket.twos_splits.clear();
      std::erase_if(ticket.players, [ports](const auto& p) { return !(ports & (1 << (p.port - 1))); });
      auto& seat = seats.emplace_back(std::make_unique<Seat>(ticket, mail, ControlOptions{42}));
      Selection lock{static_cast<u8>(port + 1)};
      lock.stage = port == 3 ? 33 : 4;
      ASSERT_TRUE(seat->control.LockIn(port, lock));
    }
    constexpr auto promoted = R"({"t":"st","slot":0,"host":true,"match":0,"behind":true,"gb":0})";
    // P3 is still the only valid host during setup, even with P1 present.
    EXPECT_FALSE(seats.back()->control.Receive(0, promoted));
    const auto deliver = [&] {
      for (auto& seat : seats)
        seat->inbox.swap(mail[seat->port]);
    };
    const auto pump = [&] {
      now += 5ms;
      deliver();
      for (auto& seat : seats)
      {
        seat->Pump(now);
        if (seat->sync_ready)
          seat->control.SyncApplied();
      }
    };
    for (int i = 0; i < 40; ++i)
      pump();
    for (const auto& seat : seats)
    {
      ASSERT_TRUE(seat->countdown);
      ASSERT_EQ(seat->control.Setup().stage, 33);
    }
    for (unsigned frame = 0; frame < START_GAME_FRAME - 1; ++frame)
    {
      for (auto& seat : seats)
        ASSERT_TRUE(seat->control.Countdown(frame, 0));
      pump();
      pump();
    }
    for (auto& seat : seats)
    {
      ASSERT_TRUE(seat->transport.Synced());
      seat->control.AtStart(true);
    }
    for (int i = 0; i < 20; ++i)
      pump();
    for (auto& seat : seats)
    {
      ASSERT_TRUE(seat->running);
      seat->scheduler = std::make_unique<Scheduler>(*seat, seat->transport,
          seat->control.CurrentGame(), seat->port, RulesForGame(seat->control, ports));
    }
    for (int round = 0; round < 160; ++round)
    {
      if (host_leaves && round == 24)
      {
        // Destroying the host joins its disconnect retries before the next delivery.
        for (auto& seat : seats)
          if (seat->port == 2)
            seat->transport.Leave();
        std::erase_if(seats, [](const auto& seat) { return seat->port == 2; });
      }
      now += 17ms;
      deliver();
      for (auto& seat : seats)
        if (!seat->scheduler->Result())
          ASSERT_NE(seat->scheduler->Update(now), Step::Error);
      if (host_leaves && round == 25)
      {
        auto& p4 = seats.back()->control;
        ASSERT_TRUE(p4.Remote(2).left);
        ASSERT_TRUE(p4.Receive(0, promoted));
        EXPECT_TRUE(p4.Remote(0).behind);
        EXPECT_FALSE(p4.Remote(0).bundles);
        EXPECT_FALSE(p4.Receive(0, R"({"t":"st","slot":0,"host":false,"match":0})"));
      }
    }
    for (auto& seat : seats)
    {
      const auto& outcome = seat->scheduler->Result();
      ASSERT_TRUE(outcome);
      EXPECT_EQ(outcome->end.end_frame, 64 + END_TAIL_FRAMES);
      EXPECT_FALSE(outcome->end.desync);
      EXPECT_FALSE(outcome->end.peer_left);
      const auto stats = seat->scheduler->Stats();
      EXPECT_GT(stats.health_equal, 0);
      EXPECT_EQ(stats.health_compared, stats.health_equal);
      EXPECT_EQ(seat->history.at(64).slots, seats.front()->history.at(64).slots);
      Gprb::Session::Lobby lobby;
      for (const auto& player : seat->match.peers)
        lobby.players[player.slot] = {true, seat->control.Setup().players[player.slot]->kind};
      PortFinish finish;
      const auto& gone = seat->history.at(64).gone;
      EXPECT_EQ(gone, seats.front()->history.at(64).gone);
      for (int port = 0; port < 4; ++port)
        if (gone[port])
          finish.gone |= 1u << port;
      EXPECT_EQ(finish.gone, host_leaves ? 4 : 0);
      finish.out = {2, 3, 1, 0};
      Checksum final = seat->Observe().checksum;
      final.fighters[3][2] = 1;
      const auto result = GameResultFor(lobby, *outcome, final, -1, 0, false,
                                        PropertiesFor(seat->match.mode), false, &finish);
      ASSERT_TRUE(result);
      EXPECT_EQ(result->winner, 3);
      if (host_leaves)
      {
        EXPECT_FALSE(result->present[2]);
        EXPECT_EQ(result->pickers, 1);
        const std::array<u8, 4> sparse{2, 0, 0, 1}, full{3, 2, 0, 1};
        EXPECT_EQ(result->place, ports == 0xd ? sparse : full);
        continue;
      }
      EXPECT_EQ(result->pickers, 4);
      const std::array<u8, 4> sparse{2, 0, 3, 1}, full{3, 2, 4, 1};
      EXPECT_EQ(result->place, ports == 0xd ? sparse : full);
    }
  }
}

TEST(BoScenario, FfaRoomsReachGameSetWithTheSamePlacements)
{
  PlayFfaRoom(false);
}

TEST(BoScenario, FfaHostQuitsAndLowestSurvivorReportsAsHost)
{
  PlayFfaRoom(true);
}

TEST(BoScenario, FourSeatSetupCountdownSilenceAndEnd)
{
  Mail mail;
  std::array<std::unique_ptr<Seat>, 4> seats;
  TimeSync::Clock::time_point now{};
  for (int port = 0; port < 4; ++port)
  {
    seats[port] = std::make_unique<Seat>(port, mail);
    Selection lock{static_cast<u8>(port + 1)};
    lock.team = 2;  // ticket splits override every lock
    ASSERT_TRUE(seats[port]->control.LockIn(port, lock));
  }
  auto deliver = [&] {
    for (int i = 0; i < 4; ++i)
    {
      seats[i]->inbox.swap(mail[i]);
      mail[i].clear();
    }
  };
  auto pump = [&] {
    now += 5ms;
    deliver();
    for (auto& seat : seats)
      seat->Pump(now);
  };
  for (int i = 0; i < 60 && !seats[3]->sync_ready; ++i)
    pump();
  for (int i = 1; i < 4; ++i)
    ASSERT_TRUE(seats[i]->sync_ready);
  seats[1]->control.SyncApplied();
  seats[2]->control.SyncApplied();
  for (int i = 0; i < 15; ++i)
    pump();
  for (auto& seat : seats)
    ASSERT_FALSE(seat->countdown);
  seats[3]->control.SyncApplied();
  for (int i = 0; i < 10; ++i)
    pump();
  for (auto& seat : seats)
    ASSERT_TRUE(seat->countdown);

  for (unsigned fc = 0; fc < START_GAME_FRAME - 1; ++fc)
  {
    for (auto& seat : seats)
    {
      const auto buttons = seat->control.Countdown(fc, 0x100 << seat->port);
      ASSERT_TRUE(buttons) << fc;
      for (int i = 0; i < 4; ++i)
      {
        const int live = fc >= 5 ? 0x100 << i : 0;
        ASSERT_EQ((*buttons)[i], (i << 12) | (1 << i) | live);
      }
    }
    pump();
    pump();
  }
  for (auto& seat : seats)
    ASSERT_TRUE(seat->transport.Synced());
  for (int i = 0; i < 3; ++i)
    seats[i]->control.AtStart(true);
  for (int i = 0; i < 15; ++i)
    pump();
  for (auto& seat : seats)
    ASSERT_FALSE(seat->running);
  seats[3]->control.AtStart(true);
  for (int i = 0; i < 10; ++i)
    pump();
  for (auto& seat : seats)
  {
    ASSERT_TRUE(seat->running);
    const auto rules = RulesForGame(seat->control, 15);
    ASSERT_EQ(rules.holds_until, 140);
    ASSERT_EQ(rules.last_countdown, (Buttons{0x100, 0x200, 0x400, 0x800}));
    seat->scheduler = std::make_unique<Scheduler>(*seat, seat->transport,
                                                 seat->control.CurrentGame(), seat->port, rules);
  }

  // Silence the fourth machine after all players have exchanged real inputs.
  // Continue polling at sub-second intervals through the silence deadline.
  for (int round = 0; round < 180; ++round)
  {
    const bool silent = round >= 30;
    now += silent ? 500ms : 17ms;
    deliver();
    for (int i = 0; i < (silent ? 3 : 4); ++i)
    {
      auto& seat = *seats[i];
      const auto step = seat.scheduler->Update(now);
      ASSERT_NE(step, Step::Error);
      if (step == Step::Ended)
      {
        ASSERT_FALSE(seat.scheduler->Result()->end.desync);
        ASSERT_FALSE(seat.scheduler->Result()->end.peer_left);
      }
    }
    if (seats[0]->scheduler->Result() && seats[1]->scheduler->Result() &&
        seats[2]->scheduler->Result())
      break;
  }
  for (int i = 0; i < 3; ++i)
  {
    auto& seat = *seats[i];
    ASSERT_TRUE(seat.scheduler->Result());
    EXPECT_EQ(seat.scheduler->Result()->set_frame, 64);
    EXPECT_EQ(seat.scheduler->Result()->end.end_frame, 64 + END_TAIL_FRAMES);
    EXPECT_EQ(seat.control.CurrentGame().match_index, 1u);
    ASSERT_TRUE(seat.control.TwosTeams());
    EXPECT_EQ(*seat.control.TwosTeams(), (TeamSplit{0, 0, 1, 1}));
    EXPECT_TRUE(seat.transport.Departed(3));
    EXPECT_TRUE(seat.transport.AnyDeparture());
    EXPECT_TRUE(seat.history.at(64).gone[3]);
    EXPECT_GT(seat.scheduler->Stats().health_equal, 0);
    for (int port = 0; port < 4; ++port)
    {
      EXPECT_EQ(seat.history.at(25).slots[port][3], 0x20 + port);
      EXPECT_EQ(seat.history.at(25).slots[port][0x3f], port);
    }
    for (const auto& [frame, pads] : seat.history)
    {
      EXPECT_EQ(pads.slots, seats[0]->history.at(frame).slots) << frame;
      EXPECT_EQ(pads.gone, seats[0]->history.at(frame).gone) << frame;
    }
  }
}

TEST(BoScenario, TwosRematchKeepsRosterAndRotatesTeams)
{
  Mail mail;
  std::array<std::unique_ptr<Seat>, 4> seats;
  TimeSync::Clock::time_point now{};
  for (int i = 0; i < 4; ++i)
    seats[i] = std::make_unique<Seat>(i, mail);
  auto deliver = [&] {
    for (int i = 0; i < 4; ++i)
    {
      seats[i]->inbox.swap(mail[i]);
      mail[i].clear();
    }
  };
  auto pump = [&] {
    now += 5ms;
    deliver();
    for (auto& seat : seats)
      seat->Pump(now);
  };
  for (unsigned game = 0; game < 2; ++game)
  {
    for (auto& seat : seats)
    {
      ASSERT_EQ(*seat->control.TwosTeams(), seat->match.twos_splits[game]);
      EXPECT_FALSE(seat->control.PlayerLock(seat->port));
      ASSERT_TRUE(seat->control.LockIn(seat->port, Selection{7}));
    }
    for (int i = 0; i < 100; ++i)
    {
      pump();
      for (auto& seat : seats)
        if (std::exchange(seat->sync_ready, false))
          seat->control.SyncApplied();
      if (std::ranges::all_of(seats, [](const auto& s) { return s->countdown; }))
        break;
    }
    for (unsigned fc = 0; fc < START_GAME_FRAME - 1; ++fc)
    {
      for (auto& seat : seats)
        ASSERT_TRUE(seat->control.Countdown(fc, 0)) << game << " " << fc;
      pump();
      pump();
    }
    for (auto& seat : seats)
      seat->control.AtStart(seat->transport.Synced());
    for (int i = 0; i < 20; ++i)
      pump();
    for (auto& seat : seats)
    {
      ASSERT_TRUE(seat->running);
      seat->scheduler = std::make_unique<Scheduler>(*seat, seat->transport,
          seat->control.CurrentGame(), seat->port, RulesForGame(seat->control, 15));
    }
    for (int round = 0; round < 150; ++round)
    {
      now += 17ms;
      deliver();
      for (auto& seat : seats)
        ASSERT_NE(seat->scheduler->Update(now), Step::Error);
      if (std::ranges::all_of(seats, [](const auto& s) { return s->scheduler->Result().has_value(); }))
        break;
    }
    for (auto& seat : seats)
    {
      ASSERT_TRUE(seat->scheduler->Result());
      ASSERT_FALSE(seat->scheduler->Result()->end.desync);
      EXPECT_FALSE(seat->transport.AnyDeparture());
      EXPECT_EQ(seat->scheduler->Result()->set_frame, 64);
      EXPECT_EQ(seat->control.CurrentGame().match_index, game + 1);
      EXPECT_EQ(seat->control.CurrentGame().session_seed, 42u);
      seat->scheduler.reset();
      seat->history.clear();
      seat->initialized = seat->running = seat->countdown = false;
    }
  }
}

void CheckTeamRecovery(bool use_splits)
{
  Mail mail;
  std::array<std::unique_ptr<Seat>, 4> seats;
  int restored = -2;
  ControlOptions options{42};
  options.set_stage = [](unsigned) { return std::pair<u16, u16>{33, 2}; };
  options.restore = [&](int frame, const RecoveryFrame* record) {
    restored = frame;
    EXPECT_NE(record, nullptr);
    return picojson::value(picojson::object{{"frame", picojson::value(double(frame))}});
  };
  for (int i = 0; i < 4; ++i)
  {
    auto ticket = Ticket(i);
    if (use_splits)
      ticket.is_host = i == 2;
    else
    {
      ticket.mode = 3;
      ticket.room_host_port = 3;
      ticket.room_teams = ticket.room_team_colors = true;
    }
    seats[i] = std::make_unique<Seat>(ticket, mail, options);
    ASSERT_TRUE(seats[i]->control.LockIn(i, Selection{7, 0, 7, static_cast<u8>(i % 2)}));
  }
  TimeSync::Clock::time_point now{};
  auto pump = [&] {
    now += 5ms;
    for (int i = 0; i < 4; ++i)
      seats[i]->inbox.swap(mail[i]);
    for (auto& seat : seats)
    {
      seat->Pump(now);
      if (std::exchange(seat->sync_ready, false))
        seat->control.SyncApplied();
    }
  };
  for (int i = 0; i < 50; ++i)
    pump();
  for (unsigned fc = 0; fc < START_GAME_FRAME - 1; ++fc)
  {
    for (auto& seat : seats)
      ASSERT_TRUE(seat->control.Countdown(fc, 0));
    pump();
    pump();
  }
  for (auto& seat : seats)
    seat->control.AtStart(seat->transport.Synced());
  for (int i = 0; i < 20; ++i)
    pump();

  // P2 starts late, P4 differs on frame 102. P1's later reply must
  // not overwrite that disagreement. No setup until all three arrive.
  for (auto& seat : seats)
  {
    ASSERT_TRUE(seat->running);
    seat->control.Desync(102);
    seat->control.TakeMessages();
    ASSERT_EQ(seat->control.CurrentGame().match_index, 1u);
    std::vector<RecoveryFrame> frames(3);
    for (int i = 0; i < 3; ++i)
      frames[i].state.crc = 10 + i;
    if (seat->port == 3)
      frames[2].state.crc = 99;
    if (seat->port == 1)
      frames.erase(frames.begin());
    seat->control.Recover(seat->port == 1 ? 101 : 100, frames);
    if (use_splits)
    {
      ASSERT_NE(seat->control.TwosTeams(), nullptr);
      EXPECT_EQ(*seat->control.TwosTeams(), seat->match.twos_splits.front());
    }
    ASSERT_TRUE(seat->control.LockIn(seat->port, Selection{8}));
  }
  auto& host = seats[2]->control;
  for (int i : {3, 1, 0})
  {
    seats[i]->control.Tick(2s);
    ASSERT_TRUE(host.Receive(i, seats[i]->control.TakeMessages().at(0)));
    host.Tick(2s);
    if (i != 0)
      EXPECT_EQ(restored, -2);
  }
  EXPECT_EQ(restored, 101);
  ASSERT_EQ(host.Setup().game, 2u);
  EXPECT_EQ(host.Setup().stage, 33);
  EXPECT_EQ(host.Setup().players[3]->kind, 7);
  EXPECT_EQ(host.Setup().players[3]->team, 1);
}

TEST(BoScenario, TeamSetDesyncRestartsFromAllFourHistories)
{
  CheckTeamRecovery(false);
}

TEST(BoScenario, InjectedRestoreKeepsTheOriginalSplit)
{
  // No current split queue offers recovery. Supply its callback only in this mesh.
  CheckTeamRecovery(true);
}

// One seat and three scripted GekkoNet endpoints. The local player is in the
// middle of an unordered roster. All four addresses share the same IP.
struct Mesh final : IMachine
{
  explicit Mesh(bool sparse = false) : match(Roster(sparse)) {}

  static MatchFound Roster(bool sparse)
  {
    MatchFound roster{5, false, 2, 46002,
                      {{3, "127.0.0.1", 46003}, {2, "127.0.0.1", 46002, {}, {}, true},
                       {0, "127.0.0.1", 46000}, {1, "127.0.0.1", 46001}}};
    if (sparse)
    {
      roster.mode = 3;
      roster.room_host = 0;
      roster.peers.pop_back();
    }
    else
    {
      roster.twos_splits = {{0, 1, 0, 1}};
    }
    return roster;
  }

  MatchFound match;
  Control control{match, ControlOptions{.links_only = true}};
  TimeSync::Clock::time_point now{};
  std::array<Wire::Sync, 4> peers{Wire::Sync(10), Wire::Sync(11), Wire::Sync(12), Wire::Sync(13)};
  std::deque<Mm::Client::Packet> inbox;
  std::array<std::vector<Wire::Body>, 4> sent;
  std::array<bool, 4> bundled{}, fragmented{};
  Mm::Rebind routes;
  Transport transport{control, match,
                      [this](int slot, const auto& bytes) { return Send(slot, bytes); },
                      [this]() -> std::optional<Mm::Client::Packet> {
                        if (inbox.empty())
                          return {};
                        auto packet = std::move(inbox.front());
                        inbox.pop_front();
                        return packet;
                      },
                      &routes};
  Scheduler scheduler{*this, transport, {}, 2, RulesForGame(control, control.Ports())};
  AppliedPads applied{};
  int loaded = -1;
  bool Save(int) override { return true; }
  bool Load(int frame) override
  {
    loaded = frame;
    return true;
  }
  Observation observation;
  Observation Observe() override { return observation; }
  Pad Sample() override { return Input(42); }
  void Resimulate(bool) override {}
  bool Late() override { return false; }
  void Adjust(Pace) override {}
  void Apply(int, const AppliedPads& pads) override { applied = pads; }

  void Queue(int slot, const Wire::Datagram& datagram)
  {
    const auto packet = Wire::Encode(datagram);
    ASSERT_FALSE(packet.empty());
    inbox.push_back({slot, packet});
  }

  void Game(int slot, Wire::Body body)
  {
    Queue(slot, Wire::Gameplay{{{42, std::move(body)}}});
  }

  void State(int slot, int enabled = 1)
  {
    const auto value = std::to_string(enabled);
    Queue(slot, Wire::Control{R"({"t":"st","v":1,"match":0,"host":false,"slot":)" +
                              std::to_string(slot) + R"(,"sg":)" + value + R"(,"gb":)" + value +
                              R"(,"sp":)" + value + R"(,"behind":false,"lock":{"game":1,"ready":true}})"});
  }

  bool Send(int slot, const Wire::Bytes& bytes)
  {
    const auto packet = Wire::Decode(bytes);
    EXPECT_TRUE(packet);
    if (!packet)
      return false;
    fragmented[slot] |= std::holds_alternative<Wire::Fragment>(*packet);
    if (const auto* game = std::get_if<Wire::Gameplay>(&*packet))
    {
      bundled[slot] |= game->bundled;
      for (const auto& message : game->messages)
      {
        if (auto reply = peers[slot].Receive(message, 0))
          Queue(slot, Wire::Gameplay{{*reply}});
        if (message.magic)
          EXPECT_EQ(message.magic, 10 + slot);
        sent[slot].push_back(message.body);
      }
    }
    return true;
  }

  template <typename T>
  std::vector<T> Messages(int port) const
  {
    std::vector<T> result;
    for (const auto& body : sent[port])
      if (const auto* value = std::get_if<T>(&body))
        result.push_back(*value);
    return result;
  }

  void Start()
  {
    transport.BeginGame(42);
    for (int slot : REMOTES)
      State(slot, slot != 1);
    for (int i = 0; i < 10 && !transport.Synced(); ++i)
      ASSERT_TRUE(transport.Poll(now));
    ASSERT_TRUE(transport.Synced());
    sent = {};
  }

  Step Next(std::chrono::milliseconds elapsed = 16ms)
  {
    now += elapsed;
    return scheduler.Update(now);
  }
};

TEST(BoScenario, LocalQuitLeavesOnlyAfterTailAndCanBeRolledBack)
{
  for (auto [sparse, replay] : {std::pair{false, false}, {false, true}, {true, false}, {true, true}})
  {
    Mesh m(sparse);
    m.Start();
    for (int frame = 0; frame < 28; ++frame)
    {
      for (int slot : REMOTES)
      {
        if (!(m.control.Ports() & (1 << slot)))
          continue;
        if (replay && frame == 4 && slot == 3)
          continue;
        if (replay && frame == 5 && slot == 3)
          m.Game(slot, Wire::Inputs{4, {Input(77)}});
        m.Game(slot, Wire::Inputs{frame, {Input(frame + slot)}});
        if (frame)
          m.Game(slot, Wire::InputAck{frame + 1, 2});
      }
      m.observation.local_quit = frame == 5;
      auto step = m.Next();
      m.observation.local_quit = false;
      while (step == Step::Resimulate)
        step = m.Next();
      if (!replay && frame == 4 + END_TAIL_FRAMES)
      {
        ASSERT_EQ(step, Step::Ended);
        ASSERT_TRUE(m.scheduler.Result()->quit_left);
        EXPECT_LT(m.scheduler.Result()->set_frame, 0);
        break;
      }
      ASSERT_EQ(step, Step::Run);
    }
    EXPECT_EQ(m.scheduler.Result().has_value(), !replay);
    if (replay)
      EXPECT_EQ(m.loaded, 4);
  }
}

// 12-21 cross-play (Twos rerun G2): a stock seat was killed mid-game, both other stock seats reached
// game set and left the group on their end frame, one frame before Orca's. The set was final on
// every survivor; Orca's game must still end with it and know which port was gone by then.
TEST(BoScenario, TwosGroupLeavesAFrameBeforeOurEndAfterAMidGameDrop)
{
  constexpr int DROP = 3, SET = 12;
  // Plays the same inputs each time; returns the frame that ended, or `stop` before running it.
  const auto play = [](Mesh& m, int stop) {
    for (int frame = 0; frame < 120; ++frame)
    {
      if (frame == stop)
        return frame;
      for (int slot : REMOTES)
      {
        if (slot == 3 && frame >= DROP)
          continue;
        m.Game(slot, Wire::Inputs{frame, {Input(frame + slot)}});
        if (frame)
          m.Game(slot, Wire::InputAck{frame + 1, 2});
      }
      if (frame == DROP)
        m.Queue(3, Wire::Control{R"({"t":"leave","slot":3})"});
      m.observation.game_set = frame >= SET;
      auto step = m.Next();
      while (step == Step::Resimulate)
        step = m.Next();
      if (step == Step::Ended)
        return frame;
      EXPECT_EQ(step, Step::Run) << frame;
      if (step != Step::Run)
        return -1;
      if (frame == DROP)
        for (int slot : {0, 1})
          for (const auto& claim : m.Messages<Wire::DisconnectClaim>(slot))
            m.Game(slot, claim);
    }
    return -1;
  };
  Mesh reached;
  reached.Start();
  const int end = play(reached, -1);
  ASSERT_GT(end, SET);
  ASSERT_TRUE(reached.scheduler.Result());
  const auto full = *reached.scheduler.Result();
  ASSERT_FALSE(full.end.peer_left);
  ASSERT_GE(full.set_frame, SET - 1);
  EXPECT_TRUE(reached.applied.gone[3]);

  // `end` ended before running a frame: the last frame run was end - 1. The group runs it and
  // leaves while we are one frame short of it.
  Mesh late;
  late.Start();
  const int last = end - 1;
  ASSERT_EQ(play(late, last), last);
  for (int slot : {0, 1})
  {
    late.Game(slot, Wire::Inputs{last, {Input(last + slot)}});
    late.Game(slot, Wire::InputAck{last + 1, 2});
    late.Queue(slot, Wire::Control{R"({"t":"leave","slot":)" + std::to_string(slot) + "}"});
    late.Game(slot, Wire::Disconnect{});
  }
  ASSERT_EQ(late.Next(), Step::Ended);
  ASSERT_TRUE(late.scheduler.Result());
  const auto& left = *late.scheduler.Result();
  EXPECT_TRUE(left.end.peer_left);
  EXPECT_EQ(left.set_frame, full.set_frame);
  EXPECT_LT(left.end.end_frame, full.end.end_frame);
  EXPECT_TRUE(left.final_before_leave);
  EXPECT_EQ(left.gone_at_set, 1u << 3);
}

TEST(BoScenario, ThreePeersAlive)
{
  Mesh m;
  m.Start();
  ASSERT_TRUE(m.transport.HeardPeer());
  EXPECT_TRUE(m.transport.RemoteReady());
  EXPECT_EQ(m.transport.Timing().behind, false);
  m.control.SetExtra({{"padding", picojson::value(std::string(500, 'x'))}});
  for (int frame = 0; frame < 145; ++frame)
  {
    for (int slot : REMOTES)
    {
      m.Game(slot, Wire::Inputs{frame, {Input(frame + slot)}});
      if (frame)
        m.Game(slot, Wire::InputAck{frame + 1, 2});
    }
    ASSERT_EQ(m.Next(), Step::Run);
    EXPECT_EQ(m.scheduler.Confirmed(), frame);
    for (int slot : REMOTES)
      EXPECT_EQ(m.applied.slots[slot][3], frame + slot);
  }
  EXPECT_EQ(m.scheduler.Stats().peer_acks, 144 * 3);
  EXPECT_EQ(m.bundled, (std::array{true, false, false, true}));
  EXPECT_EQ(m.fragmented, (std::array{true, false, false, true}));

  m.Game(1, Wire::Disconnect{});
  ASSERT_EQ(m.Next(), Step::Run);
  EXPECT_TRUE(m.applied.gone[1]);
  for (int slot : {0, 3})
  {
    const auto claims = m.Messages<Wire::DisconnectClaim>(slot);
    ASSERT_EQ(claims.size(), 1u);
    EXPECT_EQ(claims[0].player, 1);
    EXPECT_EQ(claims[0].start_frame, 17);
    ASSERT_EQ(claims[0].pads.size(), 128u);
    EXPECT_EQ(claims[0].pads.front(), Input(18));
    EXPECT_EQ(claims[0].pads.back(), Input(145));
  }
}

TEST(BoControl, SlowestMedianAndFewestSamplesAreIndependent)
{
  for (bool sparse : {true, false})
  {
    Mesh m(sparse);
    EXPECT_EQ(m.control.FirstPings().median_ms, -1);
    for (int i = 0; i < 8; ++i)
    {
      m.control.SetRtt(0, 40);
      if (!sparse)
        m.control.SetRtt(1, 10);
    }
    EXPECT_EQ(m.control.FirstPings().samples, 0u);
    m.control.SetRtt(3, 120);
    EXPECT_EQ(m.control.FirstPings().samples, 1u);
    EXPECT_EQ(m.control.FirstPings().median_ms, 120);
    m.control.SetRtt(3, 20);
    EXPECT_EQ(m.control.FirstPings().median_ms, 70);
    m.control.SetRtt(3, 30);
    EXPECT_EQ(m.control.FirstPings().median_ms, 40);
    for (int i = 0; i < 5; ++i)
      m.control.SetRtt(3, 90);
    for (int i = 0; i < 12; ++i)
      m.control.SetRtt(3, 1);
    EXPECT_EQ(m.control.FirstPings().samples, 8u);
    EXPECT_EQ(m.control.FirstPings().median_ms, 90);
    m.control.MarkDeparted(3);
    EXPECT_EQ(m.control.FirstPings().median_ms, 40);
  }
}

TEST(BoScenario, ThreePeersHighestPingKeepsItsOwnJitter)
{
  Mesh m;
  m.Start();
  m.now += 200ms;
  // P1 has a lower mean but much more jitter. P4 has the highest mean.
  for (int ms : {10, 90})
    m.Game(0, Wire::NetworkHealth{static_cast<u64>(200 - ms), true});
  m.Game(1, Wire::NetworkHealth{180, true});
  for (int ms : {70, 80})
    m.Game(3, Wire::NetworkHealth{static_cast<u64>(200 - ms), true});
  m.transport.PollInputs(m.now, m.scheduler);
  const auto timing = m.transport.Timing();
  EXPECT_DOUBLE_EQ(timing.ping_ms, 75);
  EXPECT_DOUBLE_EQ(timing.jitter_ms, 10);
  EXPECT_TRUE(timing.sleep_poll);
  m.Game(0, Wire::NetworkHealth{30, true});
  m.transport.PollInputs(m.now, m.scheduler);
  EXPECT_DOUBLE_EQ(m.transport.Timing().ping_ms, 90);
  EXPECT_DOUBLE_EQ(m.transport.Timing().jitter_ms, 80);
  m.Game(0, Wire::Disconnect{});
  m.transport.PollInputs(m.now, m.scheduler);
  EXPECT_DOUBLE_EQ(m.transport.Timing().ping_ms, 75);
  EXPECT_DOUBLE_EQ(m.transport.Timing().jitter_ms, 10);
}

TEST(BoScenario, ThreePeersIndependentAcks)
{
  Mesh m;
  m.Start();
  ASSERT_EQ(m.Next(), Step::Run);
  m.sent = {};
  m.Game(0, Wire::InputAck{2, 2});
  m.Game(1, Wire::InputAck{0, 1});
  m.Game(3, Wire::InputAck{100, 0});  // never sent
  m.Game(0, Wire::Inputs{0, {Pad{}, Pad{}, Pad{}}});
  m.Game(1, Wire::Inputs{0, {Pad{}}});
  m.Game(3, Wire::Inputs{1, {Pad{}}});  // gap
  ASSERT_EQ(m.Next(), Step::Run);
  EXPECT_EQ(m.scheduler.Confirmed(), -1);
  const auto stats = m.scheduler.Stats();
  EXPECT_EQ(stats.min_ack, -1);
  EXPECT_EQ(stats.peer_health[0].ack, 2);
  EXPECT_EQ(stats.peer_health[1].ack, 0);
  EXPECT_EQ(stats.peer_health[3].input, -1);
  EXPECT_EQ(stats.suggestion_ports, 0b1001);
  EXPECT_FALSE(stats.peer_health[1].bundles);
  EXPECT_TRUE(stats.peer_health[3].small_pieces);
  const int starts[] = {3, 1, 0, 0};
  for (int slot : REMOTES)
  {
    const auto inputs = m.Messages<Wire::Inputs>(slot);
    const auto acks = m.Messages<Wire::InputAck>(slot);
    ASSERT_EQ(inputs.size(), 1u);
    ASSERT_EQ(acks.size(), 1u);
    EXPECT_EQ(inputs.front().start_frame, starts[slot]);
    EXPECT_EQ(inputs.front().pads.size(), 4u - starts[slot]);
    EXPECT_EQ(acks.front().ack_frame, starts[slot] - 1);
  }
  m.Game(3, Wire::Inputs{0, {Pad{}}});
  ASSERT_EQ(m.Next(), Step::Run);
  EXPECT_EQ(m.scheduler.Confirmed(), 0);
  m.Game(3, Wire::Disconnect{});
  ASSERT_EQ(m.Next(), Step::Resimulate);
  EXPECT_TRUE(m.scheduler.Stats().peer_health[3].departed);
  EXPECT_EQ(m.scheduler.Stats().min_ack, 0);
  EXPECT_EQ(m.scheduler.Stats().suggestion_ports, 1);
}

TEST(BoScenario, ThreePeersAckLossBeyondHistory)
{
  Mesh m;
  m.Start();
  for (int frame = 0; frame <= 140; ++frame)
  {
    m.sent = {};
    for (int slot : REMOTES)
    {
      m.Game(slot, Wire::Inputs{frame, {Pad{}}});
      if (frame && slot != 1)
        m.Game(slot, Wire::InputAck{frame + 1, 2});
    }
    // Seed the same timing sample on every link before losing the next 137 ACKs.
    if (frame == 1)
      m.Game(1, Wire::InputAck{0, 2});
    // One delayed ACK predates even the retained history. The next one catches up.
    if (frame == 139)
      m.Game(1, Wire::InputAck{2, 2});
    if (frame == 140)
      m.Game(1, Wire::InputAck{141, 2});
    ASSERT_EQ(m.Next(), Step::Run);
    if (frame < 139)
      continue;
    for (int slot : REMOTES)
    {
      const auto inputs = m.Messages<Wire::Inputs>(slot);
      ASSERT_FALSE(inputs.empty());
      const bool lost = frame == 139 && slot == 1;
      EXPECT_EQ(inputs.front().start_frame, frame + 2 - (lost ? 127 : 0));
      EXPECT_EQ(inputs.size(), lost ? 8u : 1u);
    }
  }
  EXPECT_EQ(m.scheduler.Stats().peer_acks, 283);
}

// Drive the real Sender synchronously. One sampled change fans out to every
// negotiated destination with the same sequence number and target frame.
struct Sampler
{
  using Clock = std::function<u64()>;
  struct Options
  {
    Clock clock;
    std::function<bool(std::span<const u8>, std::span<const u8>)> meaningful;
  };
  struct Snapshot
  {
    Pad bytes{};
    u8 size = 0;
    u64 at_us = 0;
  };
  std::function<void(u64)> tick;
  bool Running() const { return !!tick; }
  void Reset() {}
  void Stop() { tick = {}; }
  bool Start(auto read, auto emit, Options)
  {
    tick = [read, emit](u64 at_us) {
      Snapshot sample{{}, 0, at_us};
      ASSERT_TRUE(read(&sample));
      emit(sample);
    };
    return true;
  }
};

TEST(BoScenario, ThreePeersSuggestions)
{
  Mesh m;
  m.Start();
  Sampler sampler;
  Suggest::Sample sample{0, Suggest::Source::Mapped, {}};
  sample.status.button = PAD_BUTTON_A;
  std::vector<int> sent;
  Suggest::Sender sender([&](int slot, const auto&) { sent.push_back(slot); });
  sender.SetContext({0});
  ASSERT_TRUE(sender.Start(sampler, [&] { return sample; }));
  m.transport.ConfigureSender(sender);
  sender.NoteLocalInput(0, 1000, {});
  sampler.tick(1100);
  EXPECT_EQ(sent, (std::vector{0, 3}));

  // sg describes what a peer accepts. Suggestions it sends are predictions
  // only. Identical sequence numbers from three sources must stay separate.
  for (int slot : REMOTES)
  {
    Pad pad{};
    Gprb::PeerData::SetGoneMarker(pad.data());
    pad[3] = static_cast<u8>(slot + 1);
    m.Queue(slot, Wire::Suggestion{0, 7, pad});
  }
  ASSERT_EQ(m.Next(), Step::Run);
  EXPECT_EQ(m.scheduler.Confirmed(), -1);
  for (int slot : REMOTES)
  {
    EXPECT_FALSE(m.applied.gone[slot]);
    EXPECT_EQ(m.applied.slots[slot], Input(slot + 1));
    m.Game(slot, Wire::Inputs{0, {Input(slot + 1)}});
  }
  m.State(0, 0);
  m.State(1, 1);
  m.Game(3, Wire::Disconnect{});
  m.Queue(3, Wire::Suggestion{1, 8, Input(9)});
  m.Queue(0, Wire::Suggestion{1, 8, Input(9)});  // suppressed during claim hold
  ASSERT_EQ(m.Next(), Step::Run);
  EXPECT_EQ(m.scheduler.Stats().received.received, 3u);
  EXPECT_TRUE(m.applied.gone[3]);
  m.transport.ConfigureSender(sender);
  sent.clear();
  sender.NoteLocalInput(1, 2000, {});
  sampler.tick(2100);
  EXPECT_EQ(sent, std::vector{1});
}

TEST(BoScheduler, HostLeavesTwoSurvivorsThenLastRemoteLeaves)
{
  for (bool sparse : {true, false})
  {
    Mesh m(sparse);
    m.Start();
    for (int slot : REMOTES)
      if (m.control.Ports() & (1 << slot))
        m.Game(slot, Wire::Inputs{0, {Input(slot)}});
    ASSERT_EQ(m.Next(), Step::Run);
    m.Queue(0, Wire::Control{R"({"t":"leave","slot":0})"});
    if (!sparse)
      m.Game(1, Wire::Disconnect{});
    m.Game(3, Wire::Inputs{1, {Input(3)}});
    ASSERT_EQ(m.Next(), Step::Run);
    EXPECT_TRUE(m.transport.Departed(0));
    EXPECT_TRUE(m.applied.gone[0]);
    EXPECT_EQ(m.applied.gone[1], !sparse);
    EXPECT_EQ(m.scheduler.Confirmed(), 0);
    const auto claims = m.Messages<Wire::DisconnectClaim>(3);
    ASSERT_EQ(claims.size(), sparse ? 1u : 2u);
    for (const auto& claim : claims)
      m.Game(3, claim);
    for (int frame = 2; frame < 32; ++frame)
    {
      m.Game(3, Wire::Inputs{frame, {Input(3)}});
      m.Game(3, Wire::InputAck{frame + 1, 2});
      ASSERT_EQ(m.Next(), Step::Run);
      EXPECT_EQ(m.scheduler.Confirmed(), frame);
      EXPECT_TRUE(m.applied.gone[0]);
    }
    m.Game(3, Wire::Disconnect{});
    ASSERT_EQ(m.Next(), Step::Ended);
    EXPECT_TRUE(m.scheduler.Result()->end.peer_left);
  }
}

TEST(BoScheduler, StalledHostCannotSurviveOnDuplicateOrWrongMagic)
{
  for (bool sleep : {false, true})
  {
    Mesh m(true);
    m.Start();
    for (int slot : {0, 3})
      m.Game(slot, Wire::Inputs{0, {Pad{}}});
    ASSERT_EQ(m.Next(), Step::Run);
    for (int i = 1; i <= 8; ++i)
    {
      m.Game(0, Wire::Inputs{0, {Pad{}}});
      m.Game(0, Wire::InputAck{i, 0});
      m.Queue(0, Wire::Gameplay{{{41, Wire::Inputs{i, {Input(9)}}}}});
      m.Game(3, Wire::Inputs{i, {Pad{}}});
      m.now += 1s;
      if (sleep)
        m.transport.PollInputs(m.now, m.scheduler);
      if (!sleep || i < 8)
        ASSERT_NE(m.Next(0ms), Step::Ended);
    }
    EXPECT_TRUE(m.transport.Departed(0));
    EXPECT_FALSE(m.transport.Departed(3));
    EXPECT_EQ(m.transport.DisconnectHold(), 0);
  }
}

TEST(BoScheduler, PredictionLimitDoesNotDropTheWaitingSurvivor)
{
  Mesh m(true);
  m.Start();
  m.Game(0, Wire::Inputs{0, {Pad{}}});
  m.Game(3, Wire::Inputs{0, {Pad{}, Pad{}, Pad{}}});
  for (int i = 0; i <= PREDICTION_WINDOW; ++i)
    ASSERT_EQ(m.Next(), Step::Run);
  for (int i = 0; i < 8; ++i)
  {
    m.Game(0, Wire::InputAck{0, 0});
    m.Game(3, Wire::InputAck{2, 0});
    ASSERT_EQ(m.Next(1s), i == 7 ? Step::Resimulate : Step::Wait);
  }
  ASSERT_TRUE(m.transport.Departed(0));
  EXPECT_FALSE(m.transport.Departed(3));
  // The grace ends with the obstruction, even if duplicate ACKs continue.
  for (int i = 0; i < 8; ++i)
  {
    m.Game(3, Wire::InputAck{2, 0});
    m.now += 1s;
    m.transport.PollInputs(m.now, m.scheduler);
  }
  EXPECT_TRUE(m.transport.Departed(3));
}

TEST(BoScenario, ThreePeersOneSilent)
{
  Mesh m;
  m.Start();
  for (int slot : REMOTES)
    m.Game(slot, Wire::Inputs{0, {Pad{}}});
  ASSERT_EQ(m.Next(), Step::Run);
  const auto start = m.now;
  for (int i = 1; i <= 7; ++i)
  {
    for (int slot : {0, 3})
      m.Game(slot, Wire::Inputs{i, {Pad{}}});
    m.now += 1s;
    m.transport.PollInputs(m.now, m.scheduler);
    ASSERT_EQ(m.Next(0ms), Step::Run);
  }
  m.now = start + std::chrono::milliseconds(Online::PeerSilenceTimeoutMs(2));
  m.Queue(1, Wire::Ping{1});
  ASSERT_EQ(m.Next(0ms), Step::Wait);
  EXPECT_FALSE(m.transport.Departed(1));
  m.now += 1ms;
  EXPECT_EQ(m.scheduler.RollbackFramesPending(m.now), 7);
  EXPECT_TRUE(m.transport.Departed(1));
  ASSERT_EQ(m.transport.DisconnectHold(), 0);
  for (int i = 0; i < 7; ++i)
  {
    ASSERT_EQ(m.Next(), Step::Resimulate);
    EXPECT_TRUE(m.applied.gone[1]);
  }
  EXPECT_EQ(m.loaded, 1);
  m.Game(1, Wire::Inputs{1, {Input(9)}});  // the late original cannot resurrect it
  m.Game(0, Wire::DisconnectClaim{1, 0, {Pad{}}});
  ASSERT_EQ(m.Next(), Step::Wait);
  m.Game(3, Wire::DisconnectClaim{1, 0, {Pad{}}});
  for (int i = 8; i < 14; ++i)
  {
    for (int slot : {0, 3})
      m.Game(slot, Wire::Inputs{i, {Input(i)}});
    ASSERT_EQ(m.Next(), Step::Run);
    EXPECT_EQ(m.scheduler.Confirmed(), i);
    EXPECT_TRUE(m.applied.gone[1]);
  }
  EXPECT_FALSE(m.transport.DisconnectHold());
  EXPECT_EQ(m.Messages<Wire::Disconnect>(1).size(), 2u);
}

TEST(BoScenario, ThreePeersClaimRaiseAndRetry)
{
  Mesh m;
  m.Start();
  for (int slot : REMOTES)
    m.Game(slot, Wire::Inputs{0, {Pad{}}});
  m.Game(0, Wire::DisconnectClaim{2, 0, {Pad{}}});  // self
  ASSERT_EQ(m.Next(), Step::Run);
  m.Queue(1, Wire::Control{R"({"t":"leave","v":1,"slot":1})"});
  ASSERT_EQ(m.Next(), Step::Run);
  EXPECT_TRUE(m.applied.gone[1]);
  ASSERT_EQ(m.Next(199ms), Step::Run);
  EXPECT_EQ(m.Messages<Wire::DisconnectClaim>(3).size(), 1u);
  ASSERT_EQ(m.Next(1ms), Step::Run);
  EXPECT_EQ(m.Messages<Wire::DisconnectClaim>(3).size(), 2u);
  m.Game(0, Wire::DisconnectClaim{1, 0, {Pad{}, Input(8)}});
  ASSERT_EQ(m.Next(), Step::Resimulate);
  EXPECT_EQ(m.loaded, 1);
  EXPECT_EQ(m.applied.slots[1], Input(8));
  EXPECT_FALSE(m.applied.gone[1]);
  ASSERT_EQ(m.Next(), Step::Resimulate);
  EXPECT_TRUE(m.applied.gone[1]);
  const auto claims = m.Messages<Wire::DisconnectClaim>(3);
  ASSERT_EQ(claims.size(), 3u);
  EXPECT_EQ(claims.back().pads, (std::vector{Pad{}, Input(8)}));
  EXPECT_EQ(m.transport.DisconnectHold(), 1);
}

TEST(BoScenario, ThreePeersClaimExpiry)
{
  Mesh m;
  m.Start();
  for (int slot : REMOTES)
    m.Game(slot, Wire::Inputs{0, {Pad{}}});
  m.Game(1, Wire::Disconnect{});
  ASSERT_EQ(m.Next(), Step::Run);
  for (int i = 1; i <= 26; ++i)
  {
    for (int slot : {0, 3})
      m.Game(slot, Wire::Inputs{i, {Pad{}}});
    const auto step = m.Next(200ms);
    EXPECT_EQ(m.transport.DisconnectHold().has_value(), i < 10);
    EXPECT_EQ(step, i == 8 || i == 9 ? Step::Wait : Step::Run);
  }
  EXPECT_EQ(m.Messages<Wire::DisconnectClaim>(3).size(), 26u);  // 0..5000 ms inclusive
  m.Game(0, Wire::Disconnect{});
  ASSERT_EQ(m.Next(), Step::Run);
  m.Game(3, Wire::Disconnect{});
  ASSERT_EQ(m.Next(), Step::Ended);
  EXPECT_TRUE(m.scheduler.Result()->end.peer_left);
}

TEST(BoScenario, ThreePeersRejectLateOrGappedClaim)
{
  for (bool gap : {false, true})
  {
    Mesh m;
    m.Start();
    m.Game(1, Wire::Inputs{0, {Pad{}}});
    m.Game(1, Wire::Disconnect{});
    ASSERT_EQ(m.Next(), Step::Run);
    ASSERT_EQ(m.transport.DisconnectHold(), 0);
    if (!gap)
    {
      ASSERT_EQ(m.Next(1999ms), Step::Run);
      EXPECT_EQ(m.transport.DisconnectHold(), 0);
      m.now += 1ms;
    }
    m.Game(3, Wire::DisconnectClaim{1, gap ? 2 : 1, {Input(3)}});
    ASSERT_EQ(m.Next(0ms), Step::Ended);
    EXPECT_NE(m.transport.EndReason().find("disconnect claim"), std::string::npos);
  }
}

TEST(BoScheduler, CorrectedHealthIsComparedOnlyForItsSourceAndFrame)
{
  for (bool sparse : {true, false})
  {
    Mesh m(sparse);
    m.Start();
    for (int frame = 0; frame < 10; ++frame)
    {
      for (int port : REMOTES)
        if (m.control.Ports() & (1 << port))
          m.Game(port, Wire::Inputs{frame, {Pad{}}});
      ASSERT_EQ(m.Next(), Step::Run);
    }
    // A correction in the same poll replaces the pending value. A correction
    // in a later poll is compared again against the retained local checksum.
    m.Game(3, Health{0, 99});
    for (int port : {0, 3, 0, 3})
      m.Game(port, Health{0, 0});
    ASSERT_EQ(m.Next(), Step::Run);
    EXPECT_EQ(m.scheduler.Stats().health_compared, 2);
    m.Game(3, Health{0, 99});
    ASSERT_EQ(m.Next(), Step::Ended);
    EXPECT_TRUE(m.scheduler.Result()->end.desync);
    const auto stats = m.scheduler.Stats();
    EXPECT_EQ(stats.peer_health[0].compared, 1);
    EXPECT_EQ(stats.peer_health[3].compared, 2);
    EXPECT_EQ(stats.peer_health[3].equal, 1);
    EXPECT_EQ(stats.health_compared, 3);
  }
}

TEST(BoScenario, ThreePeersLocalStallAndHealth)
{
  Mesh m;
  m.Start();
  ASSERT_EQ(m.Next(), Step::Run);
  ASSERT_EQ(m.Next(10s), Step::Run);
  for (int slot : REMOTES)
    EXPECT_FALSE(m.transport.Departed(slot));
  for (int i = 0; i < 9; ++i)
  {
    for (int slot : REMOTES)
      m.Game(slot, Wire::Inputs{i, {Pad{}, Pad{}, Pad{}, Pad{}}});
    ASSERT_EQ(m.Next(1s), Step::Run);
  }
  for (int slot : {0, 1, 0, 1})
    m.Game(slot, Health{0, 0});
  m.Game(3, Health{0, 42});
  ASSERT_EQ(m.Next(), Step::Ended);
  EXPECT_TRUE(m.scheduler.Result()->end.desync);
  EXPECT_EQ(m.scheduler.Stats().health_compared, 3);
  EXPECT_EQ(m.scheduler.Stats().health_equal, 2);
}

TEST(BoSchedulerGolden, TwosSessionHealth)
{
  const auto* dir = std::getenv("BO_GOLDEN_DIR");
  if (!dir)
    GTEST_SKIP() << "Set BO_GOLDEN_DIR to the decoded fixtures";
  std::ifstream stream(std::filesystem::path(dir) / "2v2/packets.jsonl");
  ASSERT_TRUE(stream);
  using Samples = std::map<int, u32>;
  std::array<std::array<Samples, 4>, 4> links;
  constexpr std::string_view seats = "ABDC";  // port order in this ticket
  int samples = 0;
  for (std::string line; std::getline(stream, line);)
  {
    if (line.find("\"SessionHealth\"") == line.npos)
      continue;
    picojson::value row;
    ASSERT_TRUE(picojson::parse(row, line).empty());
    const auto& dir = row.get("direction").get<std::string>();
    auto& link = links.at(seats.find(dir.front())).at(seats.find(dir.back()));
    for (const auto& msg : row.get("messages").get<picojson::array>())
    {
      if (msg.get("name") != picojson::value("SessionHealth"))
        continue;
      const int frame = static_cast<int>(msg.get("frame").get<double>());
      const auto crc = static_cast<u32>(msg.get("checksum").get<double>());
      ASSERT_TRUE(link.emplace(frame, crc).second);
      ++samples;
    }
  }
  ASSERT_EQ(samples, 11286);
  // A fifth pass corrupts only the last late sample after the gap.
  for (int pass = 0; pass <= 4; ++pass)
  {
    const bool corrupt = pass == 4;
    const int source = corrupt ? 3 : pass;
    const auto& local = links[source][(source + 1) % 4];
    ASSERT_EQ(local.size(), source < 2 ? 941u : 940u);
    EXPECT_EQ(local.contains(264), source < 2);
    for (int dst = 0; dst < 4; ++dst)
      if (dst != source)
        ASSERT_EQ(links[source][dst], local);

    // Rotate the capture around the scripted machine's local port 2. Deliver
    // one link after our send, the others before it, with duplicate reports.
    Mesh m;
    m.Start();
    int common = 0;
    for (int frame = 0; frame <= 950; ++frame)
    {
      if (frame)
      {
        const auto it = local.find(frame - 1);
        m.observation.sampled = it != local.end();
        if (m.observation.sampled)
          m.observation.checksum.crc = it->second;
      }
      bool shared = local.contains(frame);
      for (int port : REMOTES)
      {
        const int peer = (port + source + 2) % 4;
        const auto& incoming = links[peer][source];
        shared &= incoming.contains(frame);
        m.Game(port, Wire::Inputs{frame, {Input(frame)}});
        if (frame)
          m.Game(port, Wire::InputAck{frame + 1, 2});
        const int sample = frame - (port == 3 ? 10 : 6);
        if (auto it = incoming.find(sample); it != incoming.end())
        {
          const u32 crc = it->second ^ (corrupt && port == 3 && sample == 940 ? 1u : 0u);
          m.Game(port, Health{sample, crc});
          m.Game(port, Health{sample, crc});
        }
      }
      common += shared;
      ASSERT_EQ(m.Next(), corrupt && frame == 950 ? Step::Ended : Step::Run)
          << source << " at " << frame;
    }
    EXPECT_EQ(common, 940);
    const int comparisons = 940 * 3 + (source < 2 ? 1 : 0);  // A and B also share 264
    for (int port : REMOTES)
    {
      const auto stats = m.scheduler.Stats().peer_health[port];
      const int peer = (port + source + 2) % 4;
      EXPECT_EQ(stats.compared, 940 + int(source < 2 && peer < 2));
      EXPECT_EQ(stats.equal, stats.compared - int(corrupt && port == 3));
    }
    EXPECT_EQ(m.scheduler.Stats().health_compared, comparisons);
    EXPECT_EQ(m.scheduler.Stats().health_equal, comparisons - int(corrupt));
    if (corrupt)
    {
      ASSERT_TRUE(m.scheduler.Result());
      EXPECT_TRUE(m.scheduler.Result()->end.desync);
      EXPECT_EQ(m.scheduler.Result()->mismatch, 940);
    }
    EXPECT_EQ(m.scheduler.Stats().last_health_frame, corrupt ? 939 : 940);
    for (int port : REMOTES)
      EXPECT_EQ(m.Messages<Health>(port).size(), local.size());
  }
}

TEST(BoScenario, TwosHostStaysReachableDuringFragmentLoss)
{
  Mail mail;
  std::array<std::unique_ptr<Seat>, 4> seats;
  for (int port = 0; port < 4; ++port)
  {
    seats[port] = std::make_unique<Seat>(port, mail);
    ASSERT_TRUE(seats[port]->control.LockIn(port, Selection{static_cast<u8>(port + 1)}));
  }
  TimeSync::Clock::time_point now{};
  auto pump = [&] {
    for (auto& seat : seats)
      seat->inbox.swap(mail[seat->port]);
    for (auto& seat : seats)
      seat->Pump(now);
  };
  auto& joiner = *seats[3];
  for (int i = 0; i < 40 && !joiner.initialized; ++i)
  {
    now += 5ms;
    pump();
  }
  ASSERT_TRUE(joiner.initialized);
  ASSERT_TRUE(joiner.transport.HeardPeer());
  // Lose the host's barrier state until only one fragment per burst gets through.
  // Either the ping or the fragment alone would leave a 12-second gap.
  for (int burst = 0; burst < 4; ++burst)
  {
    now += 6s;
    bool kept = false;
    std::erase_if(mail[3], [&](const auto& packet) {
      if (packet.slot != 0)
        return false;
      const auto decoded = Wire::Decode(packet.bytes);
      if (burst == 2 && !kept && decoded && std::holds_alternative<Wire::Fragment>(*decoded))
      {
        kept = true;
        return false;
      }
      return true;
    });
    if (burst == 1)
      mail[3].push_back({0, Wire::Encode(Wire::Ping{1})});
    if (burst == 2)
      ASSERT_TRUE(kept);
    pump();
    ASSERT_FALSE(joiner.sync_ready);
    ASSERT_FALSE(joiner.transport.SilentPeer());
  }
  now += 6s;
  pump();
  EXPECT_TRUE(joiner.sync_ready);
}

TEST(BoScenario, KnownSeatFallsSilentBetweenGames)
{
  Mesh m;
  for (int slot : REMOTES)
    m.State(slot);
  ASSERT_TRUE(m.transport.Poll(m.now));
  ASSERT_TRUE(m.transport.HeardPeer());
  m.now += 10s;
  m.State(0);
  m.State(3);
  EXPECT_FALSE(m.transport.Poll(m.now));
  EXPECT_EQ(m.transport.SilentPeer(), 1);
  EXPECT_EQ(m.transport.Unheard(), 0);
}

TEST(BoScenario, ThreePeersNeverHeard)
{
  Mesh m;
  m.State(0);
  m.State(1);
  ASSERT_TRUE(m.transport.Poll(m.now));
  EXPECT_FALSE(m.transport.HeardPeer());
  EXPECT_FALSE(m.transport.RemoteReady());
  m.now += 20s;
  m.State(0);
  m.State(1);
  for (int slot : REMOTES)
    m.Queue(slot, Wire::Ping{1});
  ASSERT_TRUE(m.transport.Poll(m.now));
  EXPECT_FALSE(m.transport.Poll(m.now + 1ms));
  EXPECT_EQ(m.transport.Unheard(), 8);
  EXPECT_FALSE(m.transport.SilentPeer());
  EXPECT_NE(m.transport.EndReason().find("P4"), std::string::npos);
}
}  // namespace
}  // namespace Orca::BoProto
