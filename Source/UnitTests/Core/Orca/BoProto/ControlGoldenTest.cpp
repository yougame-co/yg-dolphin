// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Control.h"
#include "Core/Orca/BoProto/SetupHash.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <picojson.h>

namespace Orca::BoProto
{
namespace
{
using namespace std::chrono_literals;
using Json = picojson::value;
using Array = picojson::array;
using Kind = ControlEvent::Kind;
using u32 = std::uint32_t;
using Bytes = std::vector<std::uint8_t>;

struct Packet
{
  int number;
  char seat;
  Json body;
};

u32 Num(const Json& v)
{
  return static_cast<u32>(v.get<double>());
}

Bytes Unhex(const Json& v)
{
  const auto& s = v.get<std::string>();
  Bytes bytes(s.size() / 2);
  for (size_t i = 0; i < bytes.size(); ++i)
  {
    const auto* begin = s.data() + 2 * i;
    EXPECT_EQ(std::from_chars(begin, begin + 2, bytes[i], 16).ptr, begin + 2);
  }
  return bytes;
}

std::uint64_t Hash(const Json& v)
{
  std::uint64_t hash = 0;
  for (auto b : Unhex(v.get("setup")))
    hash = (hash << 8) | b;
  return hash;
}

SyncBlock LoadSync(const Json& v)
{
  SyncBlock result;
  auto frame = Unhex(v.get("game_frame"));
  std::copy_n(frame.begin(), result.game_frame.size(), result.game_frame.begin());
  result.app = Num(v.get("app"));
  result.serial = Num(v.get("serial"));
  result.start_pos.emplace();
  for (size_t i = 0; i < 3; ++i)
    result.rng[i] = Num(v.get("rng").get(i));
  for (size_t i = 0; i < 4; ++i)
    (*result.start_pos)[i] = Num(v.get("start_pos").get(i));
  return result;
}

TaskOrder LoadTasks(const Json& v)
{
  TaskOrder tasks;
  for (const auto& list : v.get<Array>())
  {
    auto& row = tasks.emplace_back();
    for (const auto& task : list.get<Array>())
      row.push_back(task.get<std::string>());
  }
  return tasks;
}

unsigned Length(const Json& v)
{
  unsigned count = 0;
  for (size_t i = 1; i < v.get<Array>().size(); i += 2)
    count += Num(v.get(i));
  return count;
}

struct Game
{
  InitBlock init{};
  SyncBlock sync;
  TaskOrder tasks;
  std::uint64_t hash;
  u32 stage;
};

struct Trace
{
  MatchFound match;
  std::vector<Packet> packets;
  std::vector<Game> games;
  bool interrupted = false;
  char host = 0;
  u32 seed = 0;
};

void Load(const std::string& folder, Trace& trace, int& keys)
{
  const auto path = std::filesystem::path(std::getenv("BO_GOLDEN_DIR")) / folder / "packets.jsonl";
  std::ifstream stream(path);
  ASSERT_TRUE(stream) << path;
  trace.interrupted = folder == "leave";
  trace.match.mode = folder == "unranked" ? 1 : folder == "room" || folder == "leave" ? 3 : 2;
  trace.match.peers.resize(2);
  for (std::string line; std::getline(stream, line);)
  {
    if (line.find("\"control\":") == std::string::npos)
      continue;
    Json row;
    ASSERT_TRUE(picojson::parse(row, line).empty());
    const auto& v = row.get("control");
    // The decoded fixture retains order and compact spelling. Guard against a parser
    // canonicalizing an out-of-order or otherwise different control into a false pass.
    ASSERT_NE(line.find("\"control\":" + v.serialize()), std::string::npos);
    const char seat = row.get("direction").get<std::string>()[0];
    trace.packets.push_back({static_cast<int>(Num(row.get("n"))), seat, v});
    if (v.get("t").get<std::string>() != "st")
      continue;
    const auto slot = Num(v.get("slot"));
    ASSERT_LT(slot, 2u);
    trace.match.peers[slot].slot = static_cast<int>(slot);
    trace.match.peers[slot].display_name = v.get("name").get<std::string>();
    ASSERT_EQ(Num(v.get("sg")), 1u);
    if (v.get("host").get<bool>())
    {
      trace.host = seat;
      trace.seed = Num(v.get("seed"));
      ASSERT_EQ(slot, 0u);
    }
    if (v.get("at_s").get<bool>())
      ASSERT_EQ(Num(v.get("cdl")), 1u);
    if (v.contains("setup_key"))
    {
      ASSERT_TRUE(v.get("at_s").get<bool>());
      auto key = Unhex(v.get("setup_key"));
      ASSERT_EQ(key.size(), 457u);
      ASSERT_EQ(Num(v.get("setup_start")), START_GAME_FRAME);
      ASSERT_EQ(Num(v.get("setup_cv")), COUNTDOWN_INPUT_VERSION);
      ASSERT_EQ(SetupHash(key), Hash(v));
      ++keys;
    }
    if (v.contains("sync") && trace.games.size() == Num(v.get("match")))
    {
      auto& game = trace.games.emplace_back();
      auto init = Unhex(v.get("init"));
      ASSERT_EQ(init.size(), game.init.size());
      std::copy(init.begin(), init.end(), game.init.begin());
      game.sync = LoadSync(v.get("sync"));
      game.tasks = LoadTasks(v.get("tasks"));
      game.hash = Hash(v);
      game.stage = Num(v.get("match_setup").get("stage"));
    }
  }
  ASSERT_EQ(trace.host, trace.match.mode == 3 ? 'A' : 'B');
  ASSERT_EQ(trace.games.size(), folder == "rematch" ? 2u : 1u);
}

// Recreate local actions from the local seat's menu, barrier and pad samples. Only the other
// seat's JSON goes to Receive. Tick spacing is synthetic: the capture sees the forwarding socket,
// not application receipt, so retransmission timing is exercised separately in ControlTest.
void Replay(const Trace& trace, char seat)
{
  auto match = trace.match;
  match.is_host = seat == trace.host;
  match.local_slot = match.is_host ? 0 : 1;
  const int peer = 1 - match.local_slot;
  ControlOptions options;
  options.stages = {1, 2, 4, 5, 6, 9, 12, 13, 28, 31, 33, 35, 45, 46};
  if (match.is_host)
    options.host_seed = trace.seed;
  if (match.mode != 3)
    options.selections = R"({"character":7,"costume":0,"team":0})";
  Control control(match, options);
  control.SetRtt(1);
  std::chrono::microseconds now{};
  std::map<std::string, int> sent;
  std::string last_state, last_cd;
  std::map<std::string, int> expected_counts;
  std::deque<const Json*> pending;
  std::vector<ControlEvent> starts, barriers;
  int left = 0, ends = 0, next_games = 0;
  bool initialized = false, ready = false, applied = false, running = false;
  auto pump = [&](auto dt) {
    now += dt;
    control.Tick(now);
    for (const auto& text : control.TakeMessages())
    {
      if (text.find(R"("t":"st")") != std::string::npos)
        last_state = text;
      if (text.find(R"("t":"cd")") != std::string::npos)
        last_cd = text;
      ++sent[text];
    }
    for (const auto& event : control.TakeEvents())
    {
      if (event.kind == Kind::SyncReady)
      {
        EXPECT_FALSE(match.is_host);
        EXPECT_EQ(control.Sync().Bytes(), trace.games.at(event.game.match_index).sync.Bytes());
        EXPECT_EQ(control.Tasks(), trace.games.at(event.game.match_index).tasks);
        control.SyncApplied();
      }
      if (event.kind == Kind::BarrierPassed)
        barriers.push_back(event);
      if (event.kind == Kind::GameStart)
      {
        starts.push_back(event);
        running = true;
      }
      left += event.kind == Kind::PeerLeft;
      ends += event.kind == Kind::GameEnd;
      next_games += event.kind == Kind::NextGame;
      EXPECT_NE(event.kind, Kind::Timeout);
      EXPECT_NE(event.kind, Kind::SetupMismatch);
    }
  };

  unsigned sampled = 0;
  bool first = true;
  std::string last_lock;
  for (const auto& packet : trace.packets)
  {
    SCOPED_TRACE(packet.number);
    const auto& v = packet.body;
    const auto& type = v.get("t").get<std::string>();
    if (packet.seat != seat)
    {
      if (first || (type == "cd" && match.is_host && !applied))
        pending.push_back(&v);
      else
        control.Receive(peer, v.serialize());
      if (type == "leave" || (type == "st" && v.get("go").get<bool>() && !running))
        pump(1ms);
      continue;
    }
    if (type == "st")
    {
      if (Num(v.get("match")) > control.CurrentGame().match_index)
      {
        ASSERT_TRUE(running);
        control.GameSet(100, static_cast<int>(Num(v.get("winner"))));
        control.Advance(119);
        initialized = ready = applied = running = false;
        sampled = 0;
      }
      const auto& lock = v.get("lock");
      if (lock.serialize() != last_lock)
      {
        Selection s;
        s.kind = static_cast<std::uint8_t>(Num(lock.get("kind")));
        s.costume = static_cast<std::uint8_t>(Num(lock.get("costume")));
        s.team = static_cast<std::uint8_t>(Num(lock.get("team")));
        s.stage = static_cast<std::uint16_t>(Num(lock.get("stage")));
        ASSERT_TRUE(control.LockIn(match.local_slot, s));
        last_lock = lock.serialize();
      }
      std::optional<std::array<int, 4>> cursor;
      if (v.contains("sc"))
      {
        cursor.emplace();
        for (size_t i = 0; i < 4; ++i)
          (*cursor)[i] = static_cast<int>(v.get("sc").get(i).get<double>());
      }
      control.SetCursor(cursor);
      control.SetPerformance(v.get("behind").get<bool>(), 0);
      const auto index = control.CurrentGame().match_index;
      if (!initialized &&
          ((v.contains("init") && Num(v.get("init_match")) == index) || v.contains("setup_key")))
      {
        ASSERT_LT(index, trace.games.size());
        const auto& game = trace.games[index];
        ASSERT_EQ(control.Setup().stage, game.stage);
        auto init = game.init;
        if (!match.is_host)
          init[0x14] = 0;
        ASSERT_EQ(control.Init(init), game.init);
        initialized = true;
      }
      if (!ready && v.contains("setup_key"))
      {
        const auto& game = trace.games.at(index);
        ASSERT_TRUE(control.SetupReady(Unhex(v.get("setup_key")), 0, 3,
                                       match.is_host ? game.sync : SyncBlock{},
                                       match.is_host ? game.tasks : TaskOrder{}));
        ready = true;
      }
      if (v.get("at_start").get<bool>() && !applied)
      {
        while (!pending.empty())
        {
          control.Receive(peer, pending.front()->serialize());
          pending.pop_front();
        }
        control.Countdown(118, 0);
        control.AtStart(true);
        applied = true;
      }
      pump(running ? 500ms : 50ms);
      if (first)
      {
        first = false;
        while (!pending.empty())
        {
          control.Receive(peer, pending.front()->serialize());
          pending.pop_front();
        }
      }
    }
    else if (type == "cd")
    {
      if (match.is_host)
      {
        // A forwarded sample may still be in flight when the host sends its next packet.
        // Replay the observed delivery boundary, never the host's agreed button values.
        const unsigned delivered = Length(v.get("a").get(size_t{0}));
        while (!pending.empty() && Length(pending.front()->get("o")) <= delivered)
        {
          ASSERT_TRUE(control.Receive(peer, pending.front()->serialize()));
          pending.pop_front();
        }
      }
      // The first sample can precede the first periodic state after the barrier.
      if (barriers.size() <= control.CurrentGame().match_index)
        pump(1ms);
      ASSERT_GT(barriers.size(), control.CurrentGame().match_index);
      const auto& own = v.get("o");
      unsigned count = 0;
      for (size_t i = 0; i < own.get<Array>().size(); i += 2)
      {
        count += Num(own.get(i + 1));
        while (sampled < count)
        {
          control.Countdown(sampled + 2, static_cast<std::uint16_t>(Num(own.get(i))));
          ++sampled;
        }
      }
      pump(16ms);
    }
    else
    {
      ASSERT_EQ(type, "leave");
      control.Leave();
      pump(1ms);
    }
    const auto& expected = v;
    const auto bytes = expected.serialize();
    ++expected_counts[bytes];
    if (!sent[bytes])
      pump(running ? 500ms : 50ms);
    if (!sent[bytes])
    {
      Json actual;
      const auto& last = type == "st" ? last_state : last_cd;
      if (picojson::parse(actual, last).empty() && actual.is<picojson::object>())
      {
        for (const auto& [key, value] : expected.get<picojson::object>())
          if (actual.get(key) != value)
            std::cout << key << " expected " << value.serialize().substr(0, 72) << " got "
                      << actual.get(key).serialize().substr(0, 72) << '\n';
        for (const auto& [key, value] : actual.get<picojson::object>())
          if (!expected.contains(key))
            std::cout << "unexpected " << key << '\n';
      }
    }
    ASSERT_GT(sent[bytes], 0) << "missing " << type << " from seat " << seat << " at game "
                              << control.CurrentGame().match_index << ", starts " << starts.size()
                              << ", barriers " << barriers.size();
    --sent[bytes];
  }
  // Ticks can produce additional retransmissions, but no extra state or input variant.
  for (const auto& [body, extra] : sent)
    EXPECT_TRUE(expected_counts.contains(body)) << body.substr(0, 170) << " copies " << extra;
  ASSERT_EQ(barriers.size(), trace.games.size());
  ASSERT_EQ(starts.size(), trace.games.size());
  EXPECT_EQ(left, seat == 'A' ? 1 : 0);
  EXPECT_EQ(ends, trace.games.size());
  EXPECT_EQ(next_games, trace.games.size() - (trace.interrupted ? 1 : 0));
  for (u32 i = 0; i < starts.size(); ++i)
  {
    std::array<u32, 3> words{};
    std::seed_seq seq{trace.seed, i, 0x50502b31u};
    seq.generate(words.begin(), words.end());
    words[0] &= 0x7fffffff;
    words[1] &= 0x7fffffff;
    for (const auto& event : {barriers[i], starts[i]})
    {
      EXPECT_EQ(event.game.match_index, i);
      EXPECT_EQ(event.game.session_seed, trace.seed);
      EXPECT_EQ(event.game.rng_words, words);
      EXPECT_EQ(event.game.setup_hash, trace.games[i].hash);
      EXPECT_EQ(event.game.sync_block, trace.games[i].sync.Bytes());
    }
  }
}

TEST(BoControlGolden, BothSeats)
{
  if (!std::getenv("BO_GOLDEN_DIR"))
    GTEST_SKIP() << "Set BO_GOLDEN_DIR to the decoded 0.2.49 fixtures";
  int keys = 0;
  size_t total = 0;
  for (const std::string name : {"room", "direct", "unranked", "rematch", "leave"})
  {
    SCOPED_TRACE(name);
    Trace trace;
    const int before = keys;
    Load(name, trace, keys);
    ASSERT_FALSE(HasFatalFailure());
    // In the room the two barrier states from A and three from B include the
    // full setup key. Replay below requires exact emitted JSON for all five.
    if (name == "room")
      ASSERT_EQ(keys - before, 5);
    for (char seat : {'A', 'B'})
    {
      SCOPED_TRACE(seat);
      Replay(trace, seat);
    }
    total += trace.packets.size();
    std::cout << name << " controls " << trace.packets.size() << '\n';
  }
  EXPECT_EQ(keys, 95);
  EXPECT_EQ(total, 4034u);
}
}  // namespace
}  // namespace Orca::BoProto
