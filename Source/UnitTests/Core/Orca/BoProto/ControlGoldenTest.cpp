// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Control.h"
#include "Core/Orca/BoProto/Mm.h"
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

#include "SetupMemory.h"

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
  if (match.mode == 3)
    match.room_host = 0;
  const int peer = 1 - match.local_slot;
  ControlOptions options;
  options.stages = {1, 2, 4, 5, 6, 9, 12, 13, 28, 31, 33, 35, 45, 46};
  if (match.is_host)
    options.host_seed = trace.seed;
  if (match.mode != 3)
    options.selections = R"({"character":7,"costume":0,"team":0})";
  Control control(match, options);
  control.SetRtt(peer, 1);
  std::chrono::microseconds now{};
  std::map<std::string, int> sent, ever;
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
      ++ever[text];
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
    // Her 0.2.59 cadence (#817, mirrored in Control): an unchanged state or "cd" is repeated less
    // often than the 0.2.49 capture did. A captured repeat of a message this seat already sent is
    // that cadence, not a missing message.
    if (!sent[bytes] && ever[bytes] > 0)
      continue;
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

// Reconstruct guest memory independently of the Twos key. The unranked fixture
// has the same controller layouts, rules, item switches and code menu values.
Bytes TeamKey(const Bytes& defaults, const MatchSetup& setup, const InitBlock& init)
{
  SetupMemory ram;
  std::copy(init.begin(), init.end(), ram.melee.begin() + 8);
  ram.melee[0x0d] |= 0x20;
  ram.melee[0x13] = setup.teams;
  SetupMemory::Put(ram.melee, 0x1a, setup.stage, 2);
  // Four identical locks. The guest resolves the costume conflicts at load.
  constexpr std::array costumes{0, 4, 1, 2};
  for (int i = 0; i < 4; ++i)
  {
    const auto& player = *setup.players[i];
    const size_t base = 0x98 + i * 0x5c;
    ram.melee[base] = player.kind;
    ram.melee[base + 4] = 4;
    ram.melee[base + 5] = costumes[i];
    ram.melee[base + 11] = player.team;
    ram.pads[0xb5 + i] = i;
  }
  std::copy_n(defaults.begin() + 48, 48, ram.pads.begin());
  std::copy_n(defaults.begin() + 100, 16, ram.rule.begin());
  ram.melee[0x29] = defaults[116];
  std::copy_n(defaults.begin() + 117, 16, ram.melee.begin() + 0x30);
  auto& menu = ram.Add(SetupRanges::MENU.address, 65536);
  SetupMemory::Put(menu, 4, SetupRanges::MENU.address + 0x40);
  size_t pos = 0x54;
  for (size_t offset = 133; offset < defaults.size(); offset += 4, pos += 0x40)
  {
    SetupMemory::Put(menu, pos, 0x40, 2);
    menu[pos + 2] = 1;
    menu[pos + 6] = 0x20;
    menu[pos + 32] = 'A';
    menu[pos + 33] = '%';
    std::copy_n(defaults.begin() + offset, 4, menu.begin() + pos + 8);
  }
  return BuildSetupKey(ram.read, 0);
}

TEST(BoControlGolden, FourSeatBarrier)
{
  const auto* dir = std::getenv("BO_GOLDEN_DIR");
  if (!dir)
    GTEST_SKIP() << "Set BO_GOLDEN_DIR to the decoded fixtures";
  std::ifstream singles(std::filesystem::path(dir) / "unranked/packets.jsonl");
  Bytes defaults;
  for (std::string line; std::getline(singles, line);)
  {
    if (line.find("\"setup_key\"") == line.npos)
      continue;
    Json row;
    ASSERT_TRUE(picojson::parse(row, line).empty());
    defaults = Unhex(row.get("control").get("setup_key"));
    break;
  }
  ASSERT_EQ(defaults.size(), 457u);

  std::ifstream stream(std::filesystem::path(dir) / "2v2/packets.jsonl");
  ASSERT_TRUE(stream);
  std::array<Json, 4> states;
  std::vector<Json> barriers;
  std::vector<std::pair<std::string, Json>> countdown;
  std::map<std::string, int> directions;
  MatchFound match;
  match.mode = 5;
  ControlOptions options;
  int assignments = 0;
  unsigned local_ports = 0;
  for (std::string line; std::getline(stream, line);)
  {
    if (line.find("\"get-ticket-resp\"") != line.npos)
    {
      Json row;
      ASSERT_TRUE(picojson::parse(row, line).empty());
      const auto& ticket = row.get("commands").get(0).get("json");
      ASSERT_EQ(ticket.get("players").get<Array>().size(), 4u);
      const auto reply = Mm::ParseReply(ticket.serialize(), 5, 46000);
      ASSERT_TRUE(reply && reply->match);
      const auto& found = *reply->match;
      ASSERT_TRUE(ValidSplits(found.twos_splits));
      EXPECT_EQ(found.is_host, found.local_slot == 0);
      local_ports |= 1u << found.local_slot;
      if (++assignments == 1)
      {
        options.stages = reply->stages;
        match.twos_splits = found.twos_splits;
        match.match_id = found.match_id;
      }
      EXPECT_EQ(found.match_id, match.match_id);
      EXPECT_EQ(found.twos_splits, match.twos_splits);
    }
    if (line.find("\"t\":\"cd\"") != line.npos)
    {
      Json row;
      ASSERT_TRUE(picojson::parse(row, line).empty());
      countdown.emplace_back(row.get("direction").get<std::string>(), row.get("control"));
      continue;
    }
    if (line.find("\"setup_key\"") == line.npos)
      continue;
    Json row;
    ASSERT_TRUE(picojson::parse(row, line).empty());
    const auto& v = row.get("control");
    ASSERT_NE(line.find("\"control\":" + v.serialize()), line.npos);
    ASSERT_EQ(row.get("SetupHash"), v.get("setup"));
    ++directions[row.get("direction").get<std::string>()];
    barriers.push_back(v);
    auto& state = states.at(Num(v.get("slot")));
    if (state.is<picojson::null>())
      state = v;
  }
  ASSERT_EQ(assignments, 4);
  ASSERT_EQ(local_ports, 15u);
  ASSERT_EQ(barriers.size(), 84u);
  ASSERT_EQ(directions.size(), 12u);
  ASSERT_TRUE(ValidSplits(match.twos_splits));
  options.host_seed = Num(states[0].get("seed"));
  InitBlock init{};
  const auto bytes = Unhex(states[0].get("init"));
  ASSERT_EQ(bytes.size(), init.size());
  std::copy(bytes.begin(), bytes.end(), init.begin());
  for (int port = 0; port < 4; ++port)
    match.peers.push_back({port, {}, 0, {}, states[port].get("name").get<std::string>()});

  std::array<std::unique_ptr<Control>, 4> seats;
  std::array<std::array<Json, 2>, 4> sent;
  for (int i = 0; i < 4; ++i)
  {
    match.is_host = i == 0;
    match.local_slot = i;
    options.selections = states[i].get("sel").serialize();
    auto& seat = seats[i];
    seat = std::make_unique<Control>(match, options);
    for (int port = 0; port < 4; ++port)
      if (port != i)
        seat->SetRtt(port, 1);
    ASSERT_TRUE(seat->LockIn(i, Selection{7}));
    for (int j = 3; j >= 0; --j)
      if (i != j)
        ASSERT_TRUE(seat->Receive(j, states[j].serialize()));
    seat->Tick(0ms);
    ASSERT_EQ(seat->Setup().game, 1u);
    ASSERT_EQ(seat->Init(init), init);
    seat->TakeMessages();
    const auto key = TeamKey(defaults, seat->Setup(), init);
    ASSERT_EQ(key.size(), 461u);
    ASSERT_EQ(key, Unhex(states[i].get("setup_key")));
    ASSERT_TRUE(seat->SetupReady(key, 0, 15, LoadSync(states[0].get("sync")),
                                 LoadTasks(states[0].get("tasks"))));
    const auto messages = seat->TakeMessages();
    ASSERT_EQ(messages.size(), 1u);
    ASSERT_TRUE(picojson::parse(sent[i][0], messages.front()).empty());
  }
  seats[0]->Tick(1ms);
  auto holds = seats[0]->TakeMessages();
  ASSERT_EQ(holds.size(), 1u);
  ASSERT_TRUE(picojson::parse(sent[0][1], holds.front()).empty());
  for (int i = 1; i < 4; ++i)
  {
    ASSERT_TRUE(seats[i]->Receive(0, holds.front()));
    seats[i]->Tick(1ms);
    seats[i]->SyncApplied();
    const auto applied = seats[i]->TakeMessages();
    ASSERT_EQ(applied.size(), 1u);
    ASSERT_TRUE(picojson::parse(sent[i][1], applied.front()).empty());
  }
  for (const auto& v : barriers)
  {
    const auto port = Num(v.get("slot"));
    const auto& emitted = sent[port][port ? v.get("applied").get<bool>() : v.contains("holds")];
    EXPECT_EQ(Unhex(emitted.get("setup_key")), Unhex(v.get("setup_key")));
    EXPECT_EQ(Hash(emitted), Hash(v));
    EXPECT_EQ(Hash(v), 0x17d6f879e091f007ULL);
    ASSERT_EQ(emitted.serialize(), v.serialize());
  }

  for (int i = 0; i < 4; ++i)
  {
    for (int j = 0; j < 4; ++j)
      if (i != j)
        ASSERT_TRUE(seats[i]->Receive(j, sent[j][1].serialize()));
    seats[i]->Tick(5ms);
    seats[i]->TakeMessages();
  }
  // Deliver every cd to its own destination, including guest-to-guest copies.
  // Rebuild the host agreement from the senders' own samples alone.
  constexpr std::string_view ports = "ABDC";
  std::array<Array, 4> own;
  int agreements = 0;
  ASSERT_EQ(countdown.size(), 1581u);
  for (const auto& [direction, cd] : countdown)
  {
    const auto src = ports.find(direction.front()), dst = ports.find(direction.back());
    ASSERT_LT(src, 4u);
    ASSERT_LT(dst, 4u);
    EXPECT_EQ(cd.contains("a"), src == 0);
    agreements += cd.contains("a");
    ASSERT_EQ(Num(cd.get("f")), 6u);
    ASSERT_TRUE(seats[dst]->Receive(static_cast<int>(src), cd.serialize()));
    if (Length(cd.get("o")) > own[src].size())
    {
      own[src].clear();
      const auto& runs = cd.get("o").get<Array>();
      for (size_t i = 0; i < runs.size(); i += 2)
        own[src].insert(own[src].end(), Num(runs.at(i + 1)), runs[i]);
    }
  }
  EXPECT_EQ(agreements, 390);
  for (const auto& samples : own)
    ASSERT_EQ(samples.size(), 114u);
  for (unsigned fc = 0; fc < START_GAME_FRAME - 1; ++fc)
  {
    Buttons expected{};
    for (int i = 0; i < 4; ++i)
      if (fc >= 5)
        expected[i] = static_cast<std::uint16_t>(Num(own[i][fc - 5]));
    for (int i = 0; i < 4; ++i)
    {
      const auto sample = static_cast<std::uint16_t>(Num(own[i][std::clamp(fc, 2u, 115u) - 2]));
      ASSERT_EQ(seats[i]->Countdown(fc, sample), expected) << i << " at " << fc;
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
