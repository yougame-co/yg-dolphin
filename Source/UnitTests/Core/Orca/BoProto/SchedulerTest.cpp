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
MatchFound MatchForTest(bool host, bool three = false)
{
  MatchFound match;
  match.mode = 1;
  match.is_host = host;
  match.local_slot = host ? 0 : 1;
  match.peers = {{0}, {1}};
  if (three)
  {
    match.mode = 3;
    match.room_host = 0;
    match.peers.push_back({2});
  }
  return match;
}

struct Rig final : IMachine
{
  Control control;
  TimeSync::Clock::time_point now{};
  using Time = TimeSync::Clock::time_point;
  Time due{}, sampled{}, sent_at{};
  std::chrono::milliseconds load_time{};
  int arms = 0, waits = 0, clock_reads = 0;
  std::optional<Time> DeferSample() override
  {
    ++arms;
    return now < due ? std::optional{due} : std::nullopt;
  }
  Time SampleTime(Time earliest) override
  {
    ++clock_reads;
    if (now < earliest)
    {
      ++waits;
      now = earliest;
    }
    return now;
  }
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
    now += load_time;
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
    sampled = now;
    Pad pad{};
    pad[3] = static_cast<std::uint8_t>(++samples);
    return pad;
  }
  bool Late() override { return false; }
  void Adjust(Pace) override {}
  std::deque<Mm::Client::Packet> pending;
  // Release recorded or scripted datagrams only when a real transport poll reaches their time.
  std::multimap<TimeSync::Clock::time_point, Wire::Bytes> trace;
  void At(TimeSync::Clock::time_point at, Wire::Body body)
  {
    trace.emplace(at, Wire::Encode(Wire::Gameplay{{{peers[1].RemoteMagic(), std::move(body)}}}));
  }
  std::array<Wire::Sync, 4> peers{{Wire::Sync(10), Wire::Sync(11), Wire::Sync(12), Wire::Sync(13)}};
  int desyncs = 0;
  std::int8_t peer_advantage = 0;
  Transport::SendPacket on_close;
  Transport transport;
  explicit Rig(bool three = false, bool suggestions = true)
      : control(MatchForTest(true, three), ControlOptions{.host_seed = 42, .suggestions = suggestions}),
        transport(control, MatchForTest(true, three),
                  [this](int slot, const Wire::Bytes& packet) { return SendPacket(slot, packet); },
        [this]() -> std::optional<Mm::Client::Packet> {
          if (!trace.empty() && trace.begin()->first <= now)
            return Mm::Client::Packet{1, std::move(trace.extract(trace.begin()).mapped())};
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
            {
              sent_at = now;
              sent.push_back(pad);
            }
            ++frame;
          }
          Enqueue(slot, Wire::InputAck{frame - 1, peer_advantage});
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
  // The rig's peer acks with advantage 0, so at frames 30-120 the start hard sync can see this side
  // a frame or more ahead and hold (HardTimeSync); tests about something else step through it.
  Step NextPastHardSync(Scheduler& scheduler)
  {
    Step step = Next(scheduler);
    for (int i = 0; step == Step::Wait && i < 6; ++i)  // her HARD_SYNC_MAX_FRAMES (5), plus one
      step = Next(scheduler);
    return step;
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
  // GekkoNet's (game_session.cpp): (i8)(current_frame - acked + local_delay), the advantage that
  // includes this player's own delay, with no early-input bias for a GameCube controller.
  for (int current : {0, 5, 120, 4000})
    for (int acked : {-1, 0, 3, 118, 3999})
      for (int delay : {0, 2, 9})
        if (const int her = current - acked + delay; her >= -128 && her <= 127)
          EXPECT_EQ(Scheduler::Advantage(current, acked, delay), static_cast<std::int8_t>(her));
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

// 0.9.943's first live match: the peer's inputs always arrived before the loop top, so the
// throttle sleep's poll (RollbackFramesPending) took every one. The loop top's poll then saw none
// and, 7.19 s in, called the peer silent. Inputs taken in the sleep keep the deadline off too.
TEST(BoScheduler, InputsTakenInTheSleepKeepThePeerAlive)
{
  Rig rig;
  Scheduler scheduler(rig, rig.transport, {}, 0, PadRules{3});
  constexpr int FRAMES = 600;  // 10 s, past the 7.19 s silence deadline at delay 2
  for (int frame = 0; frame < FRAMES; ++frame)
  {
    rig.Enqueue(1, Wire::Inputs{frame, {Pad{}}});
    EXPECT_EQ(scheduler.RollbackFramesPending(rig.now), 0);
    ASSERT_EQ(scheduler.Stats().peer_inputs, frame + 1) << "the sleep took frame " << frame;
    ASSERT_EQ(rig.NextPastHardSync(scheduler), Step::Run) << "frame " << frame << ": "
                                                         << scheduler.EndReason();
  }
  EXPECT_FALSE(scheduler.Result());
  // NextPastHardSync steps through startup holds. No frame should wait for missing inputs.
  EXPECT_EQ(scheduler.Stats().waited_frames, scheduler.Stats().hard_syncs);
  EXPECT_GE(scheduler.Confirmed(), FRAMES - 1);
}

TEST(BoScheduler, SinglesSleepPollPreservesFollowThreshold)
{
  Rig rig;
  Scheduler scheduler(rig, rig.transport, {}, 0, PadRules{3});
  rig.Enqueue(1, Wire::Inputs{0, {Pad{}}});
  rig.transport.PollInputs(rig.now, scheduler);
  ASSERT_EQ(scheduler.Stats().peer_inputs, 1);
  auto timing = rig.transport.Timing();
  timing.ping_ms = 96;
  TimeSync sync;
  for (int frame = 0; frame <= 150; ++frame)
  {
    sync.Sample(1, frame, 4, 0);
    sync.Update(frame, rig.now + std::chrono::milliseconds(20 * frame), 2, timing, false);
  }
  EXPECT_DOUBLE_EQ(sync.FramesAhead(), 2);
  EXPECT_TRUE(sync.Following());

  // A packet arriving between the last sleep poll and the loop top still counts.
  rig.now += std::chrono::seconds(8);
  rig.transport.PollInputs(rig.now, scheduler);
  rig.Enqueue(1, Wire::Inputs{1, {Pad{}}});
  EXPECT_EQ(rig.Next(scheduler), Step::Run);
  EXPECT_EQ(scheduler.Stats().peer_inputs, 2);
}

TEST(BoScheduler, EarlyWakeSamplesOnceAtDeadlineOutsideBurst)
{
  using namespace std::chrono_literals;
  Rig rig;
  Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
  ASSERT_EQ(rig.Next(s), Step::Run);
  Pad changed{};
  changed[3] = 1;
  rig.Enqueue(1, Wire::Inputs{0, {changed}});
  rig.now += 9ms;
  rig.due = rig.now + 7ms;
  ASSERT_EQ(s.RollbackFramesPending(rig.now), 1);
  ASSERT_EQ(s.Update(rig.now), Step::Resimulate);
  EXPECT_EQ(rig.acked, 0);  // Only the fresh pad waits.
  EXPECT_EQ(rig.samples, 1);
  EXPECT_EQ(rig.sent.size(), 3u);
  rig.now += 2ms;
  ASSERT_EQ(s.Update(rig.now), Step::Run);
  EXPECT_EQ(rig.sampled, rig.due);
  EXPECT_EQ(rig.sent_at, rig.due);
  EXPECT_EQ(rig.samples, 2);
  ASSERT_EQ(rig.sent.size(), 4u);
  EXPECT_EQ(rig.sent[3][3], 2);
  EXPECT_EQ(rig.waits, 1);
  EXPECT_DOUBLE_EQ(s.Stats().rollback_ms, 2.0);
}

TEST(BoScheduler, ForwardSampleAndSendStayAtLoopTop)
{
  using namespace std::chrono_literals;
  Rig rig;
  Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
  for (int frame = 0; frame < 10; ++frame)
  {
    rig.now += 16683us;
    const auto loop_top = rig.now;
    rig.due = loop_top + 7ms;  // Even a future deadline cannot delay an ordinary update.
    rig.Enqueue(1, Wire::Inputs{frame, {Pad{}}});
    ASSERT_EQ(s.Update(loop_top), Step::Run);
    EXPECT_EQ(rig.sampled, loop_top);
    EXPECT_EQ(rig.sent_at, loop_top);
    EXPECT_EQ(rig.samples, frame + 1);
  }
  EXPECT_EQ(rig.arms, 0);
  EXPECT_EQ(rig.clock_reads, 0);
  EXPECT_EQ(rig.waits, 0);
}

TEST(BoScheduler, DeadlineDuringLoadSendsBeforeFirstReplayPass)
{
  using namespace std::chrono_literals;
  Rig rig;
  Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
  ASSERT_EQ(rig.Next(s), Step::Run);
  Pad changed{};
  changed[3] = 1;
  rig.Enqueue(1, Wire::Inputs{0, {changed}});
  rig.due = rig.now + 2ms;
  rig.load_time = 2ms;
  ASSERT_EQ(s.RollbackFramesPending(rig.now), 1);
  ASSERT_EQ(s.Update(rig.now), Step::Resimulate);
  EXPECT_EQ(rig.sampled, rig.due);
  EXPECT_EQ(rig.sent_at, rig.due);
  EXPECT_EQ(rig.samples, 2);
  EXPECT_EQ(rig.waits, 0);
}

TEST(BoScheduler, DueDuringReplaySendsBeforeNextPassAndOnlyOnce)
{
  using namespace std::chrono_literals;
  Rig rig;
  Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
  for (int i = 0; i < 3; ++i)
    ASSERT_EQ(rig.Next(s), Step::Run);
  Pad changed{};
  changed[3] = 1;
  rig.Enqueue(1, Wire::Inputs{0, {changed}});
  rig.due = rig.now + 4ms;
  ASSERT_EQ(s.RollbackFramesPending(rig.now), 3);
  ASSERT_EQ(s.Update(rig.now), Step::Resimulate);
  rig.now += 3ms;
  ASSERT_EQ(s.Update(rig.now), Step::Resimulate);
  EXPECT_EQ(rig.samples, 3);
  rig.now += 2ms;
  ASSERT_EQ(s.Update(rig.now), Step::Resimulate);
  EXPECT_EQ(rig.sampled, rig.due + 1ms);
  EXPECT_EQ(rig.sent_at, rig.sampled);
  ASSERT_EQ(rig.sent.size(), 6u);
  EXPECT_EQ(rig.sent[5][3], 4);
  rig.Enqueue(1, Wire::Inputs{1, {Pad{}}});  // Correct the same forward frame again.
  ASSERT_EQ(rig.Next(s), Step::Resimulate);
  ASSERT_EQ(rig.Next(s), Step::Resimulate);
  ASSERT_EQ(rig.Next(s), Step::Run);
  EXPECT_EQ(rig.samples, 4);
  EXPECT_EQ(rig.sent.size(), 6u);
  EXPECT_EQ(rig.waits, 0);
}

TEST(BoScheduler, ZeroDelayStillSamplesBeforeEarlyRollback)
{
  using namespace std::chrono_literals;
  Rig rig;
  GameStart game;
  game.input_delay = 0;
  Scheduler s(rig, rig.transport, game, 0, PadRules{3});
  ASSERT_EQ(rig.Next(s), Step::Run);
  Pad changed{};
  changed[3] = 1;
  rig.Enqueue(1, Wire::Inputs{0, {changed}});
  rig.now += 10ms;
  rig.due = rig.now + 6ms;
  ASSERT_EQ(s.RollbackFramesPending(rig.now), 1);
  ASSERT_EQ(s.Update(rig.now), Step::Resimulate);
  EXPECT_EQ(rig.arms, 0);
  EXPECT_EQ(rig.samples, 2);
  EXPECT_EQ(rig.sent_at, rig.now);
}

// Her ResimHide's rule: of a rollback's re-run passes, all but the last are followed by another
// re-run, so only the last one's picture can be shown (RerunHide hides the others' drawing).
TEST(BoScheduler, RerunFollowsMarksAllButTheLastRerun)
{
  Rig rig;
  Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
  rig.Enqueue(1, Wire::Inputs{0, {Pad{}}});
  for (int f = 0; f < 4; ++f)
  {
    ASSERT_EQ(rig.Next(s), Step::Run);  // frames 1-3 predicted
    EXPECT_FALSE(s.RerunFollows());
  }
  Pad changed{};
  changed[3] = 1;
  rig.Enqueue(1, Wire::Inputs{1, {changed}});
  ASSERT_EQ(rig.Next(s), Step::Resimulate);  // frame 1 again: 2 and 3 follow
  EXPECT_TRUE(s.RerunFollows());
  ASSERT_EQ(rig.Next(s), Step::Resimulate);  // frame 2: 3 follows
  EXPECT_TRUE(s.RerunFollows());
  ASSERT_EQ(rig.Next(s), Step::Resimulate);  // frame 3: the last re-run, shown
  EXPECT_FALSE(s.RerunFollows());
  ASSERT_EQ(rig.Next(s), Step::Run);
  EXPECT_FALSE(s.RerunFollows());
}

// Her HardTimeSync: at frame 30 a side ~2.5 frames ahead (the peer's inputs 3 frames late, delay
// 2: local advantage 5, hers 0) holds (41.7 - 10) / 16.68 + 1 = 2 frames, polling; nothing before.
TEST(BoScheduler, StartHardSyncHoldsTheSideAhead)
{
  Rig rig;
  Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
  int waits = 0;
  for (int f = 0; f < 40 && !s.Result(); ++f)
  {
    if (f >= 3)
      rig.Enqueue(1, Wire::Inputs{f - 3, {Pad{}}});
    Step step = rig.Next(s);
    while (step == Step::Wait)
    {
      ++waits;
      ASSERT_LT(waits, 10);
      step = rig.Next(s);
    }
    ASSERT_EQ(step, Step::Run) << "frame " << f;
    if (f < 29)
      EXPECT_EQ(s.Stats().hard_syncs, 0) << "frame " << f;
  }
  EXPECT_EQ(s.Stats().hard_syncs, 1);
  EXPECT_EQ(waits, 2);
  EXPECT_NEAR(s.Stats().hard_sync_ms, 2 * 16.683, 0.01);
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
  // The match-end log's numbers: one rollback 7 deep, its re-runs, and the frame that waited.
  const auto stats = s.Stats();
  EXPECT_EQ(stats.frames, 8);
  EXPECT_EQ(stats.rollbacks, 1);
  EXPECT_EQ(stats.max_depth, 7);
  EXPECT_EQ(stats.resimulated, 7);
  EXPECT_EQ(stats.waited_frames, 1);
  EXPECT_EQ(stats.delay, s.Delay());  // GameStart{} carries its default delay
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

TEST(BoScheduler, SinglesRejectsSendHistoryOverflow)
{
  Rig rig;
  for (int frame = 0; frame < 128; ++frame)
    ASSERT_TRUE(rig.transport.Push(frame, {}));
  EXPECT_FALSE(rig.transport.Push(128, {}));
  ASSERT_TRUE(rig.transport.Flush(1, 0, {}));
  ASSERT_TRUE(rig.transport.Poll(rig.now));
  EXPECT_TRUE(rig.transport.Push(128, {}));
}

TEST(BoScheduler, LostAcksTrimOnlyTheResendWindow)
{
  Wire::Queue q(42, 17);
  for (int i = 0; i < 140; ++i)
    ASSERT_TRUE(q.Push(i, {}, true));
  EXPECT_EQ(q.Acked(), -1);
  EXPECT_FALSE(q.Push(141, {}, true));
  const auto packets = q.Flush(0, 0, false);
  ASSERT_EQ(packets.size(), 8u);
  const auto decoded = Wire::Decode(packets.front());
  ASSERT_TRUE(decoded);
  const auto& game = std::get<Wire::Gameplay>(*decoded);
  EXPECT_EQ(std::get<Wire::Inputs>(game.messages.front().body).start_frame, 12);
  q.Receive({{{42, Wire::InputAck{3, 0}}}});
  EXPECT_EQ(q.Acked(), 3);
  EXPECT_TRUE(q.Push(140, {}, true));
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
      ASSERT_EQ(rig.NextPastHardSync(s), Step::Run);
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
  EXPECT_EQ(rig.transport.Timing().behind, true);
  state(R"("lock":{"ready":true,"game":2},"behind":false)");
  EXPECT_FALSE(rig.transport.RemoteReady());
  EXPECT_EQ(rig.transport.Timing().behind, false);
  state(R"("gb":1,"sp":1,"sg":1)");
  state(R"("slow":45)");
  EXPECT_EQ(rig.transport.Timing().behind, false);
  EXPECT_TRUE(rig.control.Remote(1).bundles);
  EXPECT_TRUE(rig.control.Remote(1).small_pieces);
  EXPECT_TRUE(rig.control.Remote(1).suggestions);
  state(R"("behind":true)");
  EXPECT_EQ(rig.transport.Timing().behind, true);
  rig.transport.Cancel();
  EXPECT_FALSE(rig.transport.Poll(rig.now));
}

TEST(BoScheduler, SinglesLobbyTimeoutSendsThreeLeaves)
{
  using namespace std::chrono_literals;
  for (bool heard : {false, true})
  {
    Rig rig;
    if (heard)
      rig.pending.push_back({1, Wire::Encode(Wire::Control{
          R"({"t":"st","match":0,"slot":1,"host":false})"})});
    ASSERT_TRUE(rig.transport.Poll(rig.now));
    ASSERT_EQ(rig.transport.HeardPeer(), heard);
    int leaves = 0;
    rig.on_close = [&](int port, const Wire::Bytes& bytes) {
      EXPECT_EQ(port, 1);
      const auto packet = Wire::Decode(bytes);
      if (packet && std::holds_alternative<Wire::Control>(*packet))
      {
        picojson::value msg;
        EXPECT_TRUE(picojson::parse(msg, std::get<Wire::Control>(*packet).json).empty());
        if (msg.get("t") == picojson::value("leave"))
        {
          ++leaves;
          EXPECT_EQ(msg.get("why"), picojson::value("session timed out"));
        }
      }
      return true;
    };
    rig.now += heard ? 7191ms : 20s;
    ASSERT_TRUE(rig.transport.Poll(rig.now));
    EXPECT_EQ(leaves, 0);
    EXPECT_FALSE(rig.transport.Poll(rig.now + 1ms));
    EXPECT_EQ(leaves, 3);
    const auto events = rig.transport.TakeEvents();
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events.front().kind, ControlEvent::Kind::Timeout);
  }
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

void StartMatch(Rig& rig)
{
  using Kind = ControlEvent::Kind;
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
  host.SetRtt(1, 5);
  peer.SetRtt(0, 5);
  ASSERT_TRUE(host.LockIn(0, Selection{7}));
  ASSERT_TRUE(peer.LockIn(1, Selection{7, 1}));
  pump();
  pump();
  ASSERT_TRUE(host.Init({}));
  pump();
  ASSERT_TRUE(peer.Init({}));
  const std::array<std::uint8_t, 48> key{7, 8};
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
  rig.now = TimeSync::Clock::time_point(now);
}

TEST(BoScheduler, ControlBarrierToEndOrDesync)
{
  using Kind = ControlEvent::Kind;
  for (bool mismatch : {false, true})
  {
    Rig rig;
    ASSERT_NO_FATAL_FAILURE(StartMatch(rig));
    auto& host = rig.control;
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


using namespace std::chrono_literals;

TEST(BoScenario, RecordedRoomOpening)
{
  // First 20 stock 0.2.49 room B>A Inputs datagrams, relative to the first arrival.
  // Two zero delay pads followed by the same neutral pad, including redundant sends.
  constexpr int arrivals_us[] = {0,      16838,  34489,  50136,  66914,  83436,  100258,
                                 116869, 133655, 150322, 167042, 183689, 200395, 217064,
                                 233739, 250524, 267078, 283920, 300552, 317268};
  Rig rig;
  Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
  Pad neutral{};
  neutral[0x30] = 0x7f;
  for (int i = 0; i < 20; ++i)
  {
    const int first = i < 2 ? 0 : i + 1;
    std::vector<Pad> pads(i + 3 - first, neutral);
    if (!first)
      pads[0] = pads[1] = {};
    rig.At(rig.now + std::chrono::microseconds(arrivals_us[i]), Wire::Inputs{first, pads});
  }
  for (int f = 0; f < 22; ++f)
  {
    ASSERT_EQ(rig.Next(s), Step::Run);
    EXPECT_EQ(rig.applied.slots[1], f < 2 ? Pad{} : neutral);
  }
  EXPECT_EQ(s.Stats().peer_inputs, 22);
  EXPECT_EQ(rig.acked, 21);
  EXPECT_EQ(s.Stats().rollbacks, 0);
}

TEST(BoScenario, F1SleepOnlyUntilGameSet)
{
  Rig rig;
  ASSERT_NO_FATAL_FAILURE(StartMatch(rig));
  Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
  rig.set = 10800;
  for (int f = 0; f < rig.set + END_TAIL_FRAMES; ++f)
  {
    const auto arrival = rig.now + std::chrono::microseconds(1000 + f * 7919 % 14000);
    rig.At(arrival, Wire::Inputs{f, {Pad{}}});
    rig.now = arrival - 1us;
    s.RollbackFramesPending(rig.now);
    ASSERT_EQ(s.Stats().peer_inputs, f);
    rig.now = arrival;
    ASSERT_EQ(s.RollbackFramesPending(rig.now), 0);
    ASSERT_EQ(s.Stats().peer_inputs, f + 1);
    ASSERT_EQ(rig.NextPastHardSync(s), Step::Run) << f << " " << s.EndReason();
  }
  ASSERT_EQ(rig.Next(s), Step::Ended);
  EXPECT_FALSE(rig.end.peer_left);
  EXPECT_EQ(rig.end.winner_slot, 1);
  EXPECT_EQ(rig.acked, rig.set + END_TAIL_FRAMES - 1);
  EXPECT_EQ(rig.sent.size(), rig.end.end_frame + s.Delay());
}

TEST(BoScenario, F2SkewAndHardSync)
{
  for (int seconds = 0; seconds <= 6; ++seconds)
  {
    SCOPED_TRACE(seconds);
    Rig rig;
    Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
    const auto start = rig.now + std::chrono::seconds(seconds);
    // A peer beginning at frame zero. After waiting out the prediction window the leading
    // side must resume, hold only at 30/60/90/120, and let the peer catch up.
    for (int f = 0; f < 195; ++f)
      rig.At(start + f * 16684us, Wire::Inputs{f, {Pad{}}});
    rig.set = 155;
    rig.peer_advantage = seconds ? -4 : 2;
    int holds = 0;
    for (int tick = 0; tick < 600 && !s.Result(); ++tick)
    {
      const int frame = s.Current();
      const Step step = rig.Next(s);
      ASSERT_NE(step, Step::Error);
      if (rig.now < start)
        ASSERT_LE(s.Current(), PREDICTION_WINDOW);
      if (s.Stats().hard_syncs != holds)
      {
        ++holds;
        EXPECT_EQ(step, Step::Wait);
        EXPECT_EQ(frame % 30, 0);
        EXPECT_GE(frame, 30);
        EXPECT_LE(frame, 120);
      }
    }
    ASSERT_TRUE(s.Result());
    EXPECT_EQ(rig.end.winner_slot, 1);
    EXPECT_GE(s.Confirmed(), rig.set);
    EXPECT_EQ(rig.sent.front(), Pad{});
    EXPECT_EQ(rig.health.front().frame, 0);
    EXPECT_EQ(rig.health.front().checksum, 0u);
    if (seconds)
    {
      EXPECT_GT(holds, 0);
      EXPECT_GE(s.Stats().first_input_ms, 1000 * seconds - 17);
    }
    EXPECT_LE(s.Stats().hard_sync_ms, holds * 5 * 16.684);
  }
}

TEST(BoScenario, F6PeerHealthAndDesyncReport)
{
  for (const bool corrupt : {false, true})
  {
    Rig rig;
    ASSERT_NO_FATAL_FAILURE(StartMatch(rig));
    Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
    rig.set = 300;
    // Zero pads leave this machine's state at zero. Send an independent CRC for each frame.
    for (int f = 0; f < 340 && !s.Result(); ++f)
    {
      rig.At(rig.now + 1ms, Wire::Inputs{f, {Pad{}}});
      if (f > 0)
        rig.At(rig.now + 2ms, Health{f - 1, corrupt && f == 201 ? 1u : 0u});
      ASSERT_NE(rig.NextPastHardSync(s), Step::Error);
    }
    ASSERT_TRUE(s.Result());
    EXPECT_FALSE(rig.end.peer_left);
    EXPECT_EQ(rig.end.desync, corrupt);
    EXPECT_EQ(rig.mismatch, corrupt ? 200 : -1);
    EXPECT_EQ(rig.desyncs, corrupt ? 5 : 0);
    const auto stats = s.Stats();
    EXPECT_EQ(stats.health_compared, corrupt ? 201 : 311);
    EXPECT_EQ(stats.peer_health[1].compared, stats.health_compared);
    EXPECT_EQ(stats.peer_health[1].equal, stats.health_equal);
    EXPECT_EQ(stats.health_equal, stats.health_compared - int(corrupt));
    EXPECT_EQ(rig.health.size(), stats.health_compared);
    EXPECT_EQ(rig.health.back().frame, stats.health_compared - 1);
  }
}

TEST(BoScenario, PredictionHelpedHurtWrong)
{
  Rig rig;
  Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
  Pad changed{};
  changed[3] = changed[7] = 8;
  rig.Enqueue(1, Wire::Inputs{0, {Pad{}, Pad{}}});
  ASSERT_EQ(rig.Next(s), Step::Run);
  ASSERT_EQ(rig.Next(s), Step::Run);
  for (int f : {2, 3})
  {
    const Pad prediction = f == 2 ? changed : Pad{};
    rig.trace.emplace(rig.now + 1ms, Wire::Encode(Wire::Suggestion{f, unsigned(f), prediction}));
    ASSERT_EQ(rig.Next(s), Step::Run);
    EXPECT_EQ(rig.applied.slots[1], prediction);
    rig.At(rig.now + 1ms, Wire::Inputs{f, {changed}});
    rig.now += 2ms;
    EXPECT_EQ(s.RollbackFramesPending(rig.now), f == 3 ? 1 : 0);
  }
  ASSERT_EQ(rig.Next(s), Step::Resimulate);
  EXPECT_EQ(rig.loads, std::vector<int>{3});
  EXPECT_EQ(rig.applied.slots[1], changed);
  const auto stats = s.Stats().received;
  EXPECT_EQ(stats.checked, 2u);
  EXPECT_EQ(stats.helped, 1u);
  EXPECT_EQ(stats.hurt, 1u);
  EXPECT_EQ(stats.wrong, 1u);
}

TEST(BoScenario, SilenceDespiteDuplicateAndAck)
{
  Rig rig;
  Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
  rig.Enqueue(1, Wire::Inputs{0, {Pad{}}});
  ASSERT_EQ(rig.Next(s), Step::Run);
  rig.At(rig.now + 7s, Wire::Inputs{0, {Pad{}}});
  rig.At(rig.now + 7s, Wire::InputAck{2, 2});
  rig.now += 7190ms;
  ASSERT_EQ(s.Update(rig.now), Step::Run);
  rig.now += 1ms;
  ASSERT_EQ(s.Update(rig.now), Step::Ended);
  EXPECT_TRUE(s.Result()->end.peer_left);
  EXPECT_NE(s.EndReason().find("silence timeout"), std::string::npos);
}

TEST(BoScenario, LossBurstsOneToTenPercent)
{
  for (int percent = 1; percent <= 10; ++percent)
  {
    SCOPED_TRACE(percent);
    Rig rig;
    Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
    rig.set = 975;
    // Drop consecutive datagrams in each 100. The peer resends everything after our last ack.
    int lost = 0;
    for (int f = 0; f < 1000; ++f)
    {
      if (f % 100 < percent)
        ++lost;
      else
        rig.At(rig.now + 1ms, Wire::Inputs{rig.acked + 1, std::vector<Pad>(f - rig.acked)});
      ASSERT_NE(rig.Next(s), Step::Error);
      if (s.Result())
        break;
    }
    EXPECT_EQ(lost, 10 * percent);
    ASSERT_TRUE(s.Result());
    EXPECT_EQ(rig.end.winner_slot, 1);
    EXPECT_GE(rig.acked, rig.set);
    EXPECT_GE(rig.sent.size(), rig.set);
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

namespace Orca::BoProto
{
namespace
{
// Late, as her own_late: only a first run that starts over 2 ms after its slot. A steady 60 fps
// is never late (m2c full2 read 5,497 of 5,579 frames late and told stock it was behind).
TEST(BoScheduler, LateCountsOnlyMissedSlots)
{
  Rig rig;
  Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
  for (int f = 0; f < 6; ++f)
  {
    rig.Enqueue(1, Wire::Inputs{f, {Pad{}}});
    ASSERT_EQ(rig.Next(s), Step::Run);
  }
  EXPECT_EQ(s.Stats().late_frames, 0);
  rig.now += std::chrono::milliseconds(5);  // this frame starts 5 ms after its slot
  rig.Enqueue(1, Wire::Inputs{6, {Pad{}}});
  ASSERT_EQ(rig.Next(s), Step::Run);
  EXPECT_EQ(s.Stats().late_frames, 1);
  rig.now += std::chrono::milliseconds(1);  // within 2 ms: on time
  rig.Enqueue(1, Wire::Inputs{7, {Pad{}}});
  ASSERT_EQ(rig.Next(s), Step::Run);
  EXPECT_EQ(s.Stats().late_frames, 1);
}
}  // namespace
}  // namespace Orca::BoProto

namespace Orca::BoProto
{
namespace
{
// Her PacedSleepLead: a peer input that came in during the throttle's sleep and contradicts a
// prediction is seen there, before the frame's deadline, so the re-run uses the frame's spare
// time; the measured cost per frame back (load + re-runs) then sizes the next early wake.
TEST(BoScheduler, RollbackSeenInTheSleepAndItsCostMeasured)
{
  Rig rig;
  Scheduler s(rig, rig.transport, {}, 0, PadRules{3});
  rig.Enqueue(1, Wire::Inputs{0, {Pad{}}});
  for (int f = 0; f < 4; ++f)
    ASSERT_EQ(rig.Next(s), Step::Run);  // frames 1-3 predicted
  EXPECT_EQ(s.RollbackFramesPending(rig.now), 0);
  Pad changed{};
  changed[3] = 1;
  rig.Enqueue(1, Wire::Inputs{1, {changed}});  // arrives during the sleep
  EXPECT_EQ(s.RollbackFramesPending(rig.now), 3);  // frames 1..3 re-run
  EXPECT_TRUE(rig.loads.empty());  // nothing loaded yet: only seen
  EXPECT_DOUBLE_EQ(s.BurstMsPerFrame(), 5.0);  // her starting estimate
  ASSERT_EQ(rig.Next(s), Step::Resimulate);
  EXPECT_EQ(rig.loads, std::vector<int>{1});
  ASSERT_EQ(rig.Next(s), Step::Resimulate);
  ASSERT_EQ(rig.Next(s), Step::Resimulate);
  ASSERT_EQ(rig.Next(s), Step::Run);  // the re-run took 3 rig frames of 16.683 ms
  EXPECT_NEAR(s.BurstMsPerFrame(), 5.0 + (16.683 - 5.0) * 0.25, 0.01);
  EXPECT_EQ(s.Stats().rollbacks, 1);
  EXPECT_NEAR(s.Stats().rollback_ms, 3 * 16.683, 0.01);
}
}  // namespace
}  // namespace Orca::BoProto

#ifdef BO_CHECKSUM_ORACLE
// Exercise the pinned reporter with independent mode, roster and set fixtures.
#include "RankedReports.inc"
#endif
