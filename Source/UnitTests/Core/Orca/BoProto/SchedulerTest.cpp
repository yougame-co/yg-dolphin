// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Scheduler.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>

#include <gtest/gtest.h>
#include <picojson.h>

namespace Orca::BoProto
{
namespace
{
MatchFound MatchForTest(bool host)
{
  MatchFound match;
  match.mode = 1;
  match.is_host = host;
  match.local_slot = host ? 0 : 1;
  match.peers = {{0}, {1}};
  return match;
}

struct Rig final : IMachine
{
  Control control;
  TimeSync::Clock::time_point now{};
  std::map<int, unsigned> saves;
  std::vector<int> loads;
  std::vector<Pad> sent;
  std::vector<Health> health;
  AppliedPads applied;
  std::array<int, 4> advantages{};
  int acked = -1;
  bool replay = false;
  int samples = 0, last = -1, mismatch = -1;
  int set = -1, quit = -1, stopped = -1;
  bool predicted_set = false, disconnected = false;
  unsigned state = 0, duration = 0;
  GameEnd end;
  bool Save(int frame) override
  {
    saves[frame] = state;
    return true;
  }
  bool Load(int frame) override
  {
    loads.push_back(frame);
    state = saves.at(frame);
    return true;
  }
  void Apply(int frame, const AppliedPads& pads) override
  {
    last = frame;
    applied = pads;
    state = state * 17 + pads.slots[1][3];
  }
  void Resimulate(bool on) override { replay = on; }
  Observation Observe() override
  {
    Observation obs;
    obs.checksum.game_frame = 120 + std::min(925, last);
    obs.checksum.crc = state;
    obs.quit = last == quit;
    obs.game_set = last == set || (predicted_set && !state);
    obs.winner = obs.game_set ? 1 : -1;
    return obs;
  }
  Pad Sample() override
  {
    Pad pad{};
    pad[3] = static_cast<std::uint8_t>(++samples);
    return pad;
  }
  bool Late() override { return false; }
  void Adjust(Pace) override {}
  std::deque<Mm::Client::Packet> pending;
  std::array<Wire::Sync, 4> peers{{Wire::Sync(10), Wire::Sync(11), Wire::Sync(12), Wire::Sync(13)}};
  int desyncs = 0;
  Transport::SendPacket on_close;
  Transport transport;
  explicit Rig(bool three = false, bool suggestions = true)
      : control(MatchForTest(true), ControlOptions{.host_seed = 42, .suggestions = suggestions}),
        transport(control, [three] {
          auto match = MatchForTest(true);
          if (three)
            match.peers.push_back({2});
          return match;
        }(), [this](int slot, const Wire::Bytes& packet) { return SendPacket(slot, packet); },
        [this]() -> std::optional<Mm::Client::Packet> {
          if (pending.empty())
            return {};
          auto next = std::move(pending.front());
          pending.pop_front();
          return next;
        })
  {
    transport.BeginGame();
    for (int i = 0; i < 8 && !transport.Synced(); ++i)
      EXPECT_TRUE(transport.Poll(now));
    EXPECT_TRUE(transport.Synced());
  }
  void Enqueue(int port, Wire::Body body)
  {
    pending.push_back({port, Wire::Encode(Wire::Gameplay{{{peers[port].RemoteMagic(), body}}})});
  }
  bool SendPacket(int slot, const Wire::Bytes& packet)
  {
    if (on_close)
      return on_close(slot, packet);
    const auto datagram = Wire::Decode(packet);
    if (!datagram)
      return false;
    if (const auto* msg = std::get_if<Wire::Control>(&*datagram))
      desyncs += msg->json.find(R"("desync")") != std::string::npos;
    if (const auto* game = std::get_if<Wire::Gameplay>(&*datagram))
    {
      for (const auto& msg : game->messages)
      {
        if (const auto echo = peers[slot].Receive(msg, 0))
          pending.push_back({slot, Wire::Encode(Wire::Gameplay{{*echo}})});
        if (const auto* input = std::get_if<Wire::Inputs>(&msg.body))
        {
          int frame = input->start_frame;
          for (const auto& pad : input->pads)
          {
            if (frame == static_cast<int>(sent.size()))
              sent.push_back(pad);
            ++frame;
          }
          Enqueue(slot, Wire::InputAck{frame - 1, 0});
        }
        if (const auto* ack = std::get_if<Wire::InputAck>(&msg.body))
        {
          advantages[slot] = ack->frame_advantage;
          acked = ack->ack_frame;
        }
        if (const auto* h = std::get_if<Health>(&msg.body))
          health.push_back(*h);
      }
    }
    return !disconnected;
  }
  Step Next(Scheduler& scheduler)
  {
    now += std::chrono::microseconds(16683);
    const Step step = scheduler.Update(now);
    if (const auto& outcome = scheduler.Result())
    {
      end = outcome->end;
      duration = outcome->guest_frame;
      stopped = outcome->set_frame;
      mismatch = outcome->mismatch;
      if (outcome->quit)
        EXPECT_EQ(quit, stopped);
    }
    return step;
  }
};

TEST(BoProtoGolden, ShutdownMatchesLeaveCapture)
{
  const auto* root = std::getenv("BO_GOLDEN_DIR");
  if (!root || !*root)
    GTEST_SKIP() << "Set BO_GOLDEN_DIR to the sanitized JSONL root";
  std::ifstream file(std::filesystem::path(root) / "leave" / "packets.jsonl");
  ASSERT_TRUE(file.good());
  std::vector<Wire::Bytes> expected;
  for (std::string line; std::getline(file, line);)
  {
    using Json = picojson::value;
    Json row;
    ASSERT_TRUE(picojson::parse(row, line).empty());
    if (row.get("direction") != Json("B>A") || row.get("type") != Json("C") ||
        row.get("control").get("t") != Json("leave"))
      continue;
    const std::string bytes = "C" + row.get("control").serialize();
    ASSERT_EQ(bytes.size(), row.get("bytes").get<double>());
    expected.emplace_back(bytes.begin(), bytes.end());
  }
  ASSERT_EQ(expected.size(), 3u);
  std::vector<Wire::Bytes> sent;
  const auto match = MatchForTest(false);
  Control control(match);
  Transport transport(control, match, [&](int, const Wire::Bytes& packet) {
    sent.push_back(packet);
    return true;
  }, [] { return std::optional<Mm::Client::Packet>{}; });
  transport.Cancel();  // The matchmaking thread can detach before shutdown.
  transport.Leave();
  transport.Leave();
  EXPECT_EQ(sent, expected);
  EXPECT_FALSE(transport.Poll({}));
  std::cout << "leave control packets=" << sent.size() << " bytes=" << expected.front().size()
            << " each\n";
}

TEST(BoScheduler, RollbackFailureDisconnectsWithThePeerMagic)
{
  using namespace std::chrono_literals;
  std::vector<Wire::Bytes> sent;
  std::vector<TimeSync::Clock::time_point> times;
  {
    Rig rig;
    rig.on_close = [&](int, const Wire::Bytes& packet) {
      sent.push_back(packet);
      if (packet.front() == 'G')
        times.push_back(TimeSync::Clock::now());
      return true;
    };
    rig.transport.Leave("rollback failed");
    EXPECT_FALSE(rig.transport.Synced());
    EXPECT_FALSE(rig.transport.Poll(rig.now));
  }
  ASSERT_EQ(sent.size(), 8u);
  ASSERT_EQ(times.size(), 5u);
  for (int i = 0; i < 3; ++i)
  {
    const auto decoded = Wire::Decode(sent[i]);
    ASSERT_TRUE(decoded && std::holds_alternative<Wire::Control>(*decoded));
    EXPECT_NE(std::get<Wire::Control>(*decoded).json.find("rollback failed"), std::string::npos);
  }
  for (size_t i = 0; i < times.size(); ++i)
  {
    EXPECT_EQ(sent[i + 3], (Wire::Bytes{'G', 8, 11, 0, 5}));
    if (i)
      EXPECT_GE(times[i] - times[i - 1], 190ms);
  }
}

TEST(BoProtoGolden, RoomPingsAndPreSyncHealth)
{
  const auto* root = std::getenv("BO_GOLDEN_DIR");
  if (!root || !*root)
    GTEST_SKIP() << "Set BO_GOLDEN_DIR to the sanitized JSONL root";
  std::ifstream file(std::filesystem::path(root) / "room" / "packets.jsonl");
  ASSERT_TRUE(file.good());
  using namespace std::chrono;
  using Json = picojson::value;
  std::vector<microseconds> pings;
  std::vector<Json> opening;
  for (std::string line; std::getline(file, line);)
  {
    Json row;
    ASSERT_TRUE(picojson::parse(row, line).empty());
    if (row.get("direction") != Json("A>B"))
      continue;
    if (row.get("type") == Json("P"))
      pings.emplace_back(static_cast<std::int64_t>(row.get("stamp_us").get<double>()));
    if (row.get("type") == Json("G") && opening.size() < 2)
      opening.push_back(row.get("messages").get(size_t{0}));
  }

  const auto match = MatchForTest(true);
  Control control(match);
  std::vector<Wire::Bytes> sent;
  Transport transport(control, match, [&](int, const Wire::Bytes& packet) {
    if (packet.front() == 'P' || packet.front() == 'G')
      sent.push_back(packet);
    return true;
  }, [] { return std::optional<Mm::Client::Packet>{}; });
  Rig machine;
  Scheduler scheduler(machine, transport, {}, 0, PadRules{3});
  // Exercise both sides of the menu -> gameplay rate change without any
  // incoming pings. An early send or a pong in place of a ping must fail.
  const auto start = std::adjacent_find(pings.begin(), pings.end(),
                                        [](auto a, auto b) { return b - a >= 1s; });
  ASSERT_NE(start, pings.end());
  ASSERT_GE(start - pings.begin(), 1);
  ASSERT_GE(pings.end() - start, 3);
  for (int i = -1; i <= 2; ++i)
  {
    auto* active = i < 0 ? nullptr : &scheduler;
    if (i >= 0)
    {
      const auto early = start[i - 1] + (i == 0 ? 198ms : 998ms);
      ASSERT_TRUE(transport.Poll(TimeSync::Clock::time_point(early), active));
      EXPECT_TRUE(sent.empty());
    }
    ASSERT_TRUE(transport.Poll(TimeSync::Clock::time_point(start[i]), active));
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent.front(), Wire::Encode(Wire::Ping{static_cast<std::uint64_t>(start[i].count())}));
    sent.clear();
  }

  ASSERT_EQ(opening.size(), 2u);
  ASSERT_EQ(opening[0].get("type"), Json(7.0));
  ASSERT_EQ(opening[1].get("type"), Json(4.0));
  const auto ms = static_cast<std::uint64_t>(opening[0].get("send_time").get<double>());
  Control barrier(match);
  Transport sync(barrier, match, [&](int, const Wire::Bytes& packet) {
    if (packet.front() == 'G')
      sent.push_back(packet);
    return true;
  }, [] { return std::optional<Mm::Client::Packet>{}; });
  sync.BeginGame();
  ASSERT_TRUE(sync.Poll(TimeSync::Clock::time_point(milliseconds(ms))));
  ASSERT_EQ(sent.size(), 2u);
  for (size_t i = 0; i < sent.size(); ++i)
  {
    const auto decoded = Wire::Decode(sent[i]);
    ASSERT_TRUE(decoded);
    const auto& messages = std::get<Wire::Gameplay>(*decoded).messages;
    ASSERT_EQ(messages.size(), 1u);
    EXPECT_EQ(messages[0].magic, opening[i].get("magic").get<double>());
    if (i == 0)
    {
      const auto& probe = std::get<Wire::NetworkHealth>(messages[0].body);
      EXPECT_EQ(probe.send_time, ms);
      EXPECT_EQ(probe.received, opening[i].get("received").get<double>() != 0);
    }
    else
    {
      EXPECT_TRUE(std::holds_alternative<Wire::SyncRequest>(messages[0].body));
    }
  }
}

TEST(BoProtoScheduler, OneHealthProbeBeforeSyncPerGame)
{
  const auto match = MatchForTest(true);
  Control control(match, {});
  std::vector<Wire::Message> messages;
  Transport transport(control, match, [&](int, const Wire::Bytes& bytes) {
    const auto packet = Wire::Decode(bytes);
    if (!packet)
      return false;
    if (const auto* game = std::get_if<Wire::Gameplay>(&*packet))
      messages.insert(messages.end(), game->messages.begin(), game->messages.end());
    return true;
  }, [] { return std::optional<Mm::Client::Packet>{}; });

  auto now = TimeSync::Clock::time_point{};
  for (int game = 0; game < 2; ++game)
  {
    messages.clear();
    transport.BeginGame();
    ASSERT_TRUE(transport.Poll(now));
    now += std::chrono::milliseconds(201);
    ASSERT_TRUE(transport.Poll(now));
    ASSERT_EQ(messages.size(), 3u);
    EXPECT_EQ(messages[0].magic, 0);
    const auto* probe = std::get_if<Wire::NetworkHealth>(&messages[0].body);
    ASSERT_NE(probe, nullptr);
    EXPECT_FALSE(probe->received);
    EXPECT_EQ(probe->send_time, game * 201u);
    EXPECT_TRUE(std::holds_alternative<Wire::SyncRequest>(messages[1].body));
    EXPECT_TRUE(std::holds_alternative<Wire::SyncRequest>(messages[2].body));
    transport.EndGame();
  }
}

TEST(BoSchedulerPads, NormalizeAtReceiver)
{
  Pads raw{};
  raw[0].fill(0xff);
  raw[0][0x38] = 0x80;
  raw[1][0x18] = 0xc9;
  raw[1][0x19] = 0x74;
  raw[1][0x1a] = 0x24;  // -1e6
  raw[1][0x1c] = 0x49;
  raw[1][0x1d] = 0x74;
  raw[1][0x1e] = 0x24;
  raw[1][0x1f] = 1;
  raw[1][0x38] = 0xfd;
  raw[1][0x3f] = 1;
  raw[2].fill(255);
  const PadRules rules{3, {0x2121, 0x3004}, {0, 0x88}};
  auto applied = NormalizePads(raw, rules, 19);
  EXPECT_EQ(applied.slots[0][0x38], 0);
  EXPECT_EQ(applied.slots[0][0x3c], 0);
  EXPECT_EQ(applied.slots[0][0x3f], 2);
  for (int i = 0x18; i < 0x30; ++i)
    EXPECT_EQ(applied.slots[0][i], 0);
  EXPECT_EQ(applied.slots[1][0x18], 0xc9);
  EXPECT_EQ(applied.slots[1][0x1c], 0);
  EXPECT_EQ(applied.slots[1][0x38], 0xfd);
  EXPECT_EQ(applied.slots[1][0x3f], 1);
  EXPECT_EQ(applied.slots[1][3], 0x0c);
  EXPECT_EQ(applied.slots[1][7], 0x0c);
  EXPECT_EQ(applied.slots[2][0x38], 255);
  EXPECT_EQ(applied.slots[2][0x30], 0);
  EXPECT_EQ(NormalizePads(raw, rules, 20).slots[1][3], 0);
  EXPECT_EQ(NormalizePads({}, rules, 0).slots[0][2], 1);
  EXPECT_EQ(NormalizePads({}, rules, 20).slots[0][0x3f], 2);
  auto capped = rules;
  capped.holds_until = 999;
  EXPECT_EQ(NormalizePads({}, capped, 59).slots[0][7], 0x21);
  EXPECT_EQ(NormalizePads({}, capped, 60).slots[0][7], 0);
  capped.holds_until = 0;
  EXPECT_EQ(NormalizePads({}, capped, 0).slots[0][7], 0);
}

TEST(BoSchedulerPads, GoneIsMultiplayerOnly)
{
  Pads raw{};
  auto& pad = raw[3];
  pad[0x39] = 'G';
  pad[0x3a] = 'O';
  pad[0x3b] = 'N';
  EXPECT_EQ(LocalInput(pad), Pad{});
  EXPECT_EQ(NormalizePads(raw, PadRules{9}, 0).slots[3], pad);
  const auto result = NormalizePads(raw, PadRules{11, {0, 0, 0, 0x3020}}, 0);
  EXPECT_EQ(result.slots[3], Pad{});
  EXPECT_EQ(result.gone[3], 1);
}

TEST(BoScheduler, OriginDelayAndAdvantage)
{
  EXPECT_TRUE(Scheduler::AtStart(119));
  EXPECT_FALSE(Scheduler::AtStart(120));
  EXPECT_EQ(Scheduler::Advantage(1, 2, 2), 1);
  EXPECT_EQ(Scheduler::Advantage(2, 11, 0), -9);
  EXPECT_EQ(Scheduler::Advantage(1000, 0, 9), 127);
  for (int delay : {-1, 0, 2, 9, 10})
  {
    Rig rig;
    GameStart game;
    game.input_delay = delay;
    Scheduler s(rig, rig.transport, game, 0, PadRules{3});
    const int d = std::clamp(delay, 0, 9);
    EXPECT_EQ(s.Delay(), d);
    for (int f = 0; f <= d; ++f)
    {
      rig.Enqueue(1, Wire::Inputs{f, {Pad{}}});
      ASSERT_EQ(rig.Next(s), Step::Run);
      EXPECT_EQ(rig.applied.slots[0][3], f == d ? 1 : 0);
      EXPECT_EQ(rig.advantages[1], d);
    }
    for (int f = 0; f < d; ++f)
      EXPECT_EQ(rig.sent[f], Pad{});
    EXPECT_EQ(rig.sent[d][3], 1);
  }
}

TEST(BoProtoScheduler, EarlySuggestionAvoidsOneRollback)
{
  for (bool enabled : {false, true})
  {
    SCOPED_TRACE(enabled);
    Rig rig(false, enabled);
    Scheduler scheduler(rig, rig.transport, {}, 0, PadRules{3});
    rig.Enqueue(1, Wire::Inputs{0, {Pad{}, Pad{}}});
    ASSERT_EQ(rig.Next(scheduler), Step::Run);
    Pad changed{};
    changed[3] = changed[7] = 8;
    rig.pending.push_back({1, Wire::Encode(Wire::Suggestion{2, 0, changed})});
    ASSERT_EQ(rig.Next(scheduler), Step::Run);
    EXPECT_EQ(rig.applied.slots[1], Pad{});
    ASSERT_EQ(rig.Next(scheduler), Step::Run);
    EXPECT_EQ(rig.applied.slots[1], enabled ? changed : Pad{});
    EXPECT_EQ(scheduler.Confirmed(), 1);
    rig.Enqueue(1, Wire::Inputs{2, {changed}});
    ASSERT_EQ(rig.Next(scheduler), enabled ? Step::Run : Step::Resimulate);
    EXPECT_EQ(rig.applied.slots[1], changed);
    EXPECT_EQ(rig.loads, enabled ? std::vector<int>{} : std::vector<int>{2});
    EXPECT_EQ(scheduler.Confirmed(), 2);
  }
}

TEST(BoScheduler, BurstBeyondHorizonStaysQueuedUntilConsumed)
{
  Rig rig;
  Scheduler scheduler(rig, rig.transport, {}, 0, PadRules{3});
  for (int first = 0; first < 96; first += 16)
  {
    std::vector<Pad> pads(16);
    for (int i = 0; i < 16; ++i)
      pads[i][3] = static_cast<std::uint8_t>(first + i);
    rig.Enqueue(1, Wire::Inputs{first, pads});
  }
  for (int frame = 0; frame < 96; ++frame)
  {
    const int through = std::min(95, scheduler.InputHorizon());
    ASSERT_EQ(rig.Next(scheduler), Step::Run);
    EXPECT_EQ(rig.acked, through);
    EXPECT_EQ(rig.applied.slots[1][3], frame);
  }
  EXPECT_EQ(scheduler.Confirmed(), 95);
}

TEST(BoScheduler, OnlyInputProgressExtendsSilenceDeadline)
{
  using namespace std::chrono_literals;
  Rig rig;
  Scheduler scheduler(rig, rig.transport, {}, 0, PadRules{3});
  for (int i = 0; i < PREDICTION_WINDOW; ++i)
    ASSERT_EQ(rig.Next(scheduler), Step::Run);
  ASSERT_EQ(rig.Next(scheduler), Step::Wait);
  rig.now += 6s;
  rig.Enqueue(1, Wire::Inputs{0, {Pad{}}});
  ASSERT_EQ(scheduler.Update(rig.now), Step::Run);
  rig.now += 7190ms;
  rig.Enqueue(1, Wire::Inputs{0, {Pad{}}});
  rig.Enqueue(1, Wire::Inputs{2, {Pad{}}});  // missing frame 1
  rig.Enqueue(1, Wire::NetworkHealth{1, false});
  ASSERT_EQ(scheduler.Update(rig.now), Step::Wait);
  rig.Enqueue(1, Wire::NetworkHealth{2, false});
  ASSERT_EQ(scheduler.Update(rig.now + 1ms), Step::Ended);
  ASSERT_TRUE(scheduler.Result());
  EXPECT_TRUE(scheduler.Result()->end.peer_left);
}

TEST(BoScheduler, SevenPredictionsThenWaitAndRerun)
{
  Rig rig;
  Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
  rig.predicted_set = true;
  for (int i = 0; i < 7; ++i)
    ASSERT_EQ(rig.Next(s), Step::Run);
  ASSERT_EQ(rig.Next(s), Step::Wait);
  ASSERT_EQ(rig.Next(s), Step::Wait);
  EXPECT_EQ(rig.samples, 8);
  EXPECT_EQ(rig.sent.size(), 10u);
  EXPECT_EQ(s.Current(), 7);
  EXPECT_EQ(s.Confirmed(), -1);
  Pad correction{};
  correction[3] = 1;
  s.ReceiveInputs(1, 2, std::array<Pad, 1>{correction});  // gap
  EXPECT_EQ(s.Confirmed(), -1);
  s.ReceiveInputs(1, 0, std::array<Pad, 1>{correction});
  for (int i = 0; i < 7; ++i)
  {
    ASSERT_EQ(rig.Next(s), Step::Resimulate);
    EXPECT_TRUE(rig.replay);
    EXPECT_EQ(rig.last, i);
    EXPECT_EQ(rig.applied.slots[1], correction);
    EXPECT_EQ(s.Current(), 7);
  }
  EXPECT_EQ(rig.loads, std::vector<int>{0});
  EXPECT_EQ(rig.samples, 8);
  ASSERT_EQ(rig.Next(s), Step::Run);
  EXPECT_FALSE(rig.replay);
  ASSERT_EQ(rig.Next(s), Step::Wait);
  ASSERT_EQ(rig.health.size(), 1u);
  EXPECT_EQ(rig.health[0].frame, 0);
  EXPECT_EQ(rig.health[0].checksum, 1u);
  for (int f = 1; f <= 22; ++f)
  {
    s.ReceiveInputs(1, f, std::array<Pad, 1>{correction});
    ASSERT_EQ(rig.Next(s), Step::Run);  // the wrong prediction's game set was undone
  }
  EXPECT_EQ(rig.end.end_frame, -1);
}

TEST(BoScheduler, CorrectionWhileAnotherPeerStalls)
{
  Rig rig(true);
  Scheduler s(rig, rig.transport, {}, 0, PadRules{7});
  for (int f = 0; f < 7; ++f)
    ASSERT_EQ(rig.Next(s), Step::Run);
  Pad pad{};
  pad[3] = 8;
  s.ReceiveInputs(1, 0, std::array{Pad{}, Pad{}, pad});
  for (int i = 2; i < 7; ++i)
    ASSERT_EQ(rig.Next(s), Step::Resimulate);
  ASSERT_EQ(rig.Next(s), Step::Wait);
  EXPECT_EQ(rig.loads, std::vector<int>{2});
  EXPECT_FALSE(rig.replay);
}

TEST(BoScheduler, CompareHealthOnlyOnceFinal)
{
  for (bool early : {false, true})
  {
    Rig rig;
    Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
    if (early)
      s.ReceiveHealth(1, {0, 123});
    for (int i = 0; i < 8; ++i)
    {
      s.ReceiveInputs(1, i, std::array<Pad, 1>{Pad{}});
      ASSERT_EQ(rig.Next(s), Step::Run);
    }
    EXPECT_TRUE(rig.health.empty());
    if (!early)
    {
      ASSERT_EQ(rig.Next(s), Step::Run);
      s.ReceiveHealth(1, {0, 123});
    }
    EXPECT_EQ(rig.Next(s), Step::Ended);
    EXPECT_TRUE(rig.end.desync);
    EXPECT_EQ(rig.mismatch, 0);
  }
}

TEST(BoScheduler, Room05EndAndQuit)
{
  for (bool quit : {false, true})
  {
    Rig rig;
    Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
    (quit ? rig.quit : rig.set) = 919;
    for (int frame = 0; frame < 938; ++frame)
    {
      rig.Enqueue(1, Wire::Inputs{frame, {Pad{}}});
      ASSERT_EQ(rig.Next(s), Step::Run);
    }
    EXPECT_EQ(rig.Next(s), Step::Ended);
    EXPECT_EQ(rig.end.end_frame, 938);
    EXPECT_EQ(rig.stopped, 919);
    EXPECT_EQ(rig.duration, 1045u);
    EXPECT_EQ(rig.health.size(), 930u);
    EXPECT_EQ(rig.health.back().frame, 929);
    EXPECT_EQ(rig.end.winner_slot, quit ? -1 : 1);
  }
}

TEST(BoScheduler, WireTracksLobbyAndLegacyTiming)
{
  Rig rig;
  EXPECT_FALSE(rig.transport.HeardPeer());
  EXPECT_FALSE(rig.transport.RemoteReady());
  const auto state = [&](std::string fields) {
    std::string text = R"({"t":"st","v":1,"match":0,"slot":1,"host":false,)" + fields + "}";
    rig.pending.push_back({1, Wire::Encode(Wire::Control{text})});
    EXPECT_TRUE(rig.transport.Poll(rig.now));
  };
  state(R"("lock":{"ready":true,"game":1})");
  EXPECT_TRUE(rig.transport.HeardPeer());
  EXPECT_TRUE(rig.transport.RemoteReady());
  EXPECT_FALSE(rig.transport.Timing().behind.has_value());
  state(R"("lock":{"ready":true,"game":2},"behind":false)");
  EXPECT_FALSE(rig.transport.RemoteReady());
  EXPECT_EQ(rig.transport.Timing().behind, false);
  state(R"("behind":true)");
  EXPECT_EQ(rig.transport.Timing().behind, true);
  rig.transport.Cancel();
  EXPECT_FALSE(rig.transport.Poll(rig.now));
}

TEST(BoScheduler, FailedLobbyAndPingSendsDoNotCloseTheConnection)
{
  Rig rig;
  rig.transport.EndGame();
  rig.disconnected = true;
  rig.pending.push_back({1, Wire::Encode(Wire::Ping{10})});
  EXPECT_TRUE(rig.transport.Poll(rig.now + std::chrono::milliseconds(250)));
  rig.disconnected = false;
  EXPECT_TRUE(rig.transport.Poll(rig.now + std::chrono::milliseconds(500)));
}

TEST(BoScheduler, TwoPeersRecoverLostWirePackets)
{
  struct Pipe
  {
    std::deque<Mm::Client::Packet> inbox;
    int lost = 0;
    unsigned sequence = 0;
    bool drop = false;
    bool Send(int source, const Wire::Bytes& bytes)
    {
      const auto packet = Wire::Decode(bytes);
      if (!packet)
        return false;
      if (drop && std::holds_alternative<Wire::Gameplay>(*packet) && (++sequence % 5) < 2)
      {
        ++lost;
        return false;  // would-block still relies on the usual input retransmission
      }
      inbox.push_back({source, bytes});
      return true;
    }
    std::optional<Mm::Client::Packet> Receive()
    {
      if (inbox.empty())
        return {};
      auto packet = std::move(inbox.front());
      inbox.pop_front();
      return packet;
    }
  } a, b;
  Rig left, right;
  Control first(MatchForTest(true), ControlOptions{42}), second(MatchForTest(false));
  Transport host(first, MatchForTest(true), [&](int, const auto& bytes) { return b.Send(0, bytes); },
                 [&] { return a.Receive(); });
  Transport peer(second, MatchForTest(false), [&](int, const auto& bytes) { return a.Send(1, bytes); },
                 [&] { return b.Receive(); });
  host.BeginGame();
  peer.BeginGame();
  for (int tick = 1; tick <= 30 && !(host.Synced() && peer.Synced()); ++tick)
  {
    left.now = right.now = TimeSync::Clock::time_point{} + std::chrono::milliseconds(17 * tick);
    ASSERT_TRUE(host.Poll(left.now));
    ASSERT_TRUE(peer.Poll(right.now));
  }
  ASSERT_TRUE(host.Synced());
  ASSERT_TRUE(peer.Synced());
  GameStart game;
  game.input_delay = 0;
  Scheduler one(left, host, game, 0, PadRules{3});
  game.input_delay = 2;
  Scheduler two(right, peer, game, 1, PadRules{3});
  left.set = right.set = 80;
  for (int tick = 0; tick < 500 && !(one.Result() && two.Result()); ++tick)
  {
    a.drop = b.drop = tick < 55;
    ASSERT_NE(left.Next(one), Step::Error);
    ASSERT_NE(right.Next(two), Step::Error);
  }
  EXPECT_GT(a.lost, 0);
  EXPECT_GT(b.lost, 0);
  EXPECT_FALSE(left.loads.empty());
  ASSERT_TRUE(one.Result());
  ASSERT_TRUE(two.Result());
  EXPECT_FALSE(left.end.desync);
  EXPECT_FALSE(right.end.desync);
  EXPECT_EQ(left.end.end_frame, 99);
  EXPECT_EQ(right.end.end_frame, 99);
  EXPECT_EQ(left.state, right.state);
}

TEST(BoScheduler, ControlBarrierToEndOrDesync)
{
  using Kind = ControlEvent::Kind;
  for (bool mismatch : {false, true})
  {
    Rig rig;
    auto& host = rig.control;
    Control peer{MatchForTest(false)};
    std::chrono::microseconds now{};
    const auto pump = [&] {
      now += std::chrono::milliseconds(20);
      host.Tick(now);
      for (const auto& message : host.TakeMessages())
        ASSERT_TRUE(peer.Receive(0, message));
      peer.Tick(now);
      for (const auto& message : peer.TakeMessages())
        ASSERT_TRUE(host.Receive(1, message));
    };
    host.SetRtt(5);
    peer.SetRtt(5);
    ASSERT_TRUE(host.LockIn(0, Selection{7}));
    ASSERT_TRUE(peer.LockIn(1, Selection{7, 1}));
    pump();
    pump();
    ASSERT_TRUE(host.Init({}));
    pump();
    ASSERT_TRUE(peer.Init({}));
    const std::array<std::uint8_t, 2> key{7, 8};
    ASSERT_TRUE(host.SetupReady(key, 0x100, 3));
    ASSERT_TRUE(peer.SetupReady(key, 0x2000, 3));
    pump();
    pump();
    peer.SyncApplied();
    pump();
    pump();
    for (unsigned fc = 2; fc < 119; ++fc)
    {
      ASSERT_TRUE(host.Countdown(fc, 0));
      ASSERT_TRUE(peer.Countdown(fc, 4));
      pump();
    }
    host.AtStart(true);
    peer.AtStart(true);
    pump();
    pump();
    pump();
    const auto start = host.TakeEvents();
    ASSERT_TRUE(std::any_of(start.begin(), start.end(),
                            [](const auto& e) { return e.kind == Kind::GameStart; }));
    const auto rules = RulesForGame(host, 3);
    EXPECT_EQ(rules.holds[0], 0x100);
    EXPECT_EQ(rules.holds_until, 140);
    EXPECT_EQ(rules.last_countdown[1], 4);
    Scheduler s(rig, rig.transport, host.CurrentGame(), 0, rules);
    rig.set = 1;
    if (mismatch)
      s.ReceiveHealth(1, {0, 0xffffffff});
    for (int frame = 0; frame < 21; ++frame)
    {
      s.ReceiveInputs(1, frame, std::array<Pad, 1>{});
      if (rig.Next(s) == Step::Ended)
        break;
      if (frame == 0)
      {
        EXPECT_EQ(rig.applied.slots[1][3], 4);
        EXPECT_EQ(rig.applied.slots[1][0x3f], 2);
      }
    }
    const auto events = host.TakeEvents();
    const auto event = std::find_if(events.begin(), events.end(), [&](const auto& e) {
      return e.kind == (mismatch ? Kind::Desync : Kind::GameEnd);
    });
    ASSERT_NE(event, events.end());
    EXPECT_EQ(event->end.end_frame, mismatch ? 0 : 20);
    EXPECT_EQ(event->end.desync, mismatch);
    if (mismatch)
      EXPECT_EQ(rig.desyncs, 5);
    else
      EXPECT_EQ(event->end.winner_slot, 1);
  }
}

TEST(BoSchedulerTiming, GapSelectionAndTrim)
{
  TimeSync sync;
  sync.Sample(1, 0, 10, -3);
  EXPECT_DOUBLE_EQ(sync.FramesAhead(), 0.25);
  for (int f = 0; f < 26; ++f)
  {
    sync.Sample(1, f, 0, 6);
    sync.Sample(2, f, 1, 0);
  }
  EXPECT_DOUBLE_EQ(sync.FramesAhead(), -3);
  sync.Sample(2, 26, 2, 0);
  EXPECT_GT(sync.FramesAhead(), 0.5);
  EXPECT_DOUBLE_EQ(TimeSync::Speed(-0.01), 1);
  EXPECT_DOUBLE_EQ(TimeSync::Speed(0.47), 1);
  EXPECT_LT(TimeSync::Speed(0.5), 1);
  EXPECT_GT(TimeSync::Speed(-0.02), 1);
  EXPECT_DOUBLE_EQ(TimeSync::Speed(-3), 1.01);
  EXPECT_DOUBLE_EQ(TimeSync::Speed(4), 0.995);
}

TEST(BoSchedulerTiming, CatchUpAndPeerFollow)
{
  TimeSync sync;
  auto now = TimeSync::Clock::time_point{};
  for (int f = 0; f <= 161; ++f)
  {
    sync.Sample(1, f, 0, 6);
    now += std::chrono::milliseconds(17);
    const auto pace = sync.Update(f, now, 2, {}, false);
    EXPECT_EQ(pace.advance, f == 150 || f == 155 || f == 160);
    EXPECT_FALSE(sync.Update(f, now, 2, {}, false).advance);
  }
  TimeSync ahead;
  LinkTiming link{80, 5, true};
  for (int f = 0; f <= 270; ++f)
  {
    ahead.Sample(1, f, 6, 0);
    now += std::chrono::milliseconds(20);
    if (f > 150)
      link.behind = false;
    const auto pace = ahead.Update(f, now, 2, link, f > 240);
    if (f == 150)
      EXPECT_DOUBLE_EQ(pace.speed, 0.95);
    if (f == 270)
    {
      EXPECT_DOUBLE_EQ(pace.speed, 0.995);
      EXPECT_TRUE(pace.behind);
    }
  }
}
}  // namespace
}  // namespace Orca::BoProto
