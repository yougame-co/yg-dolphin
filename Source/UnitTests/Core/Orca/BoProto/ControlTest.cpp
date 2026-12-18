// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Control.h"

#include <algorithm>
#include <chrono>
#include <string>

#include <gtest/gtest.h>

namespace Orca::BoProto
{
namespace
{
using namespace std::chrono_literals;
using Kind = ControlEvent::Kind;
using Time = std::chrono::microseconds;
constexpr std::array<std::uint8_t, 2> KEY{1, 2};

MatchFound Match(bool host)
{
  MatchFound match;
  match.mode = 1;
  match.local_slot = host ? 0 : 1;
  match.is_host = host;
  match.peers = {{0}, {1}};
  return match;
}

bool Saw(Control& control, Kind kind)
{
  const auto events = control.TakeEvents();
  return std::any_of(events.begin(), events.end(),
                     [=](const auto& event) { return event.kind == kind; });
}

TEST(BoControl, AdvertisesSuggestionSupportIndependently)
{
  ControlOptions options;
  options.suggestions = false;
  Control host(Match(true));
  Control join(Match(false), options);
  host.Tick(20ms);
  join.Tick(20ms);
  for (const auto& text : host.TakeMessages())
    ASSERT_TRUE(join.Receive(0, text));
  for (const auto& text : join.TakeMessages())
    ASSERT_TRUE(host.Receive(1, text));
  EXPECT_TRUE(join.Remote().suggestions);
  EXPECT_TRUE(host.Remote().bundles);
  EXPECT_FALSE(host.Remote().suggestions);
}

struct Pair
{
  Control host{Match(true), ControlOptions{42}};
  Control join{Match(false)};
  Time now{};

  void Step()
  {
    now += 20ms;
    host.Tick(now);
    for (const auto& text : host.TakeMessages())
      EXPECT_TRUE(join.Receive(0, text));
    join.Tick(now);
    for (const auto& text : join.TakeMessages())
      EXPECT_TRUE(host.Receive(1, text));
  }

  void Lobby()
  {
    host.SetRtt(5);
    join.SetRtt(5);
    ASSERT_TRUE(join.LockIn(1, Selection{7, 1}));
    ASSERT_TRUE(host.LockIn(0, Selection{7}));
    Step();
    Step();
    ASSERT_TRUE(Saw(host, Kind::SetupDecided));
    ASSERT_TRUE(Saw(join, Kind::SetupDecided));
    ASSERT_EQ(join.CurrentGame().rng_words, host.CurrentGame().rng_words);
    ASSERT_EQ(join.CurrentGame().session_seed, 42u);
    ASSERT_FALSE(join.Init({}));
    InitBlock init{};
    init[20] = 7;
    ASSERT_TRUE(host.Init(init));
    Step();
    EXPECT_EQ(join.Init({}), init);
    InitBlock different{};
    different[1] = 3;
    EXPECT_EQ(join.Init(different), different);
  }

  void Run()
  {
    Lobby();
    SyncBlock sync;
    sync.serial = 123;
    ASSERT_TRUE(host.SetupReady(KEY, 0xffff, 3, sync, {{"Task"}}));
    ASSERT_TRUE(join.SetupReady(KEY, 0x2000, 3));
    Step();
    Step();
    ASSERT_TRUE(Saw(join, Kind::SyncReady));
    EXPECT_EQ(join.Sync().serial, 123u);
    ASSERT_EQ(join.Tasks(), TaskOrder{{"Task"}});
    Step();
    EXPECT_FALSE(Saw(host, Kind::BarrierPassed));
    join.SyncApplied();
    Step();
    Step();
    ASSERT_TRUE(Saw(join, Kind::BarrierPassed));
    ASSERT_TRUE(Saw(host, Kind::BarrierPassed));
    EXPECT_EQ(join.Holds()[0], 0x3f7f);
    EXPECT_EQ(join.Holds()[1], 0x2000);
    EXPECT_EQ(join.HoldsUntil(), 140u);
    for (unsigned fc = 2; fc < 119; ++fc)
    {
      auto a = host.Countdown(fc, 0);
      auto b = join.Countdown(fc, 0xffff);
      ASSERT_TRUE(a);
      ASSERT_EQ(a, b);
      if (fc >= 5)
        EXPECT_EQ((*a)[1], 0x2f7f);
      Step();
    }
    EXPECT_EQ(host.LastCountdown()[1], 0x0f7f);
    EXPECT_EQ(host.LastCountdown(), join.LastCountdown());
    host.AtStart(false);
    join.AtStart(true);
    Step();
    EXPECT_FALSE(Saw(join, Kind::GameStart));
    host.AtStart(true);
    Step();
    EXPECT_TRUE(Saw(join, Kind::GameStart));
    EXPECT_FALSE(Saw(host, Kind::GameStart));
    Step();
    EXPECT_TRUE(Saw(host, Kind::GameStart));
  }
};

TEST(BoControl, CadenceAndEndTail)
{
  Pair pair;
  pair.Run();
  auto& host = pair.host;
  host.SetPerformance(true, 55.35);
  auto tick = [&](Time offset) {
    host.Tick(pair.now + offset);
    return host.TakeMessages();
  };
  auto changed = tick(0ms);
  ASSERT_EQ(changed.size(), 1u);
  EXPECT_NE(changed[0].find("\"slow\":55."), std::string::npos);
  EXPECT_TRUE(tick(1ms).empty());
  EXPECT_EQ(tick(50ms), changed);
  EXPECT_EQ(tick(100ms), changed);
  EXPECT_TRUE(tick(550ms).empty());
  EXPECT_EQ(tick(600ms), changed);
  host.GameSet(919, 0);
  host.Advance(937);
  EXPECT_TRUE(host.TakeEvents().empty());
  host.Advance(938);
  const auto events = host.TakeEvents();
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].kind, Kind::GameEnd);
  EXPECT_EQ(events[0].end.end_frame, 938);
  EXPECT_EQ(events[1].kind, Kind::NextGame);
  EXPECT_EQ(events[1].game.match_index, 1u);
  EXPECT_NE(events[1].game.rng_words, events[0].game.rng_words);
  pair.join.Quit(919);
  pair.join.Advance(938);
  EXPECT_EQ(pair.join.CurrentGame().match_index, 1u);
}

TEST(BoControl, RejectMismatch)
{
  Pair pair;
  pair.Lobby();
  ASSERT_TRUE(pair.host.SetupReady(KEY, 0, 3));
  ASSERT_TRUE(pair.join.SetupReady(std::array<std::uint8_t, 1>{2}, 0, 3));
  pair.Step();
  pair.Step();
  EXPECT_TRUE(Saw(pair.host, Kind::SetupMismatch));
  EXPECT_TRUE(Saw(pair.join, Kind::SetupMismatch));
}

TEST(BoControl, DesyncAndLeave)
{
  Pair pair;
  pair.Run();
  DesyncParts parts;
  parts.history.push_back({23, 1, false, {{}}});
  pair.host.Desync(23, &parts);
  auto messages = pair.host.TakeMessages();
  ASSERT_EQ(messages.size(), 5u);
  EXPECT_EQ(messages[0], R"({"t":"desync","v":1,"m":0,"f":23})");
  EXPECT_EQ(messages[2], messages[0]);
  EXPECT_EQ(messages[3], messages[4]);
  EXPECT_NE(messages[3].find("\"fs\":"), std::string::npos);
  EXPECT_TRUE(pair.join.Receive(0, messages[4]));
  EXPECT_FALSE(pair.join.Receive(0, messages[0]));
  EXPECT_TRUE(Saw(pair.join, Kind::Desync));
  pair.host.Leave("bye\n");
  messages = pair.host.TakeMessages();
  ASSERT_EQ(messages.size(), 3u);
  EXPECT_EQ(messages[0], R"({"slot":0,"t":"leave","v":1,"why":"bye?"})");
  EXPECT_TRUE(pair.join.Receive(0, messages[0]));
  EXPECT_TRUE(Saw(pair.join, Kind::PeerLeft));
}

TEST(BoControl, MalformedAndTimeout)
{
  Control c(Match(false));
  c.Tick(0ms);
  EXPECT_FALSE(c.Receive(0, "{}garbage"));
  EXPECT_FALSE(c.Receive(0, std::string(16385, '[')));
  EXPECT_FALSE(c.Receive(0, R"({"t":"leave","slot":1})"));
  EXPECT_FALSE(c.Receive(1, R"({"t":"leave","slot":0})"));
  EXPECT_FALSE(c.Receive(0, R"({"t":"st","slot":0,"host":true,"match":1,"seed":1})"));
  c.Tick(21s);
  EXPECT_TRUE(Saw(c, Kind::Timeout));
}

TEST(BoControl, SyncKeepsLocalFields)
{
  SyncBlock host, local;
  host.game_frame.fill(0xff);
  host.start_pos = {{1, 2, 3, 4}};
  local.start_pos = {{0, 1, 2, 3}};
  auto result = host.MergeInto(local);
  EXPECT_EQ(result.start_pos, local.start_pos);
  EXPECT_EQ(result.game_frame[4], 255);
  EXPECT_EQ(result.game_frame[20], 255);
  EXPECT_EQ(result.game_frame[12], 0);
  EXPECT_EQ(result.game_frame[0], 0);
  host.game_frame[12] = 0x3f;
  host.start_pos = {{1, 0, 2, 3}};
  result = host.MergeInto(local);
  EXPECT_EQ(result.game_frame[12], 0x3f);
  EXPECT_EQ(result.start_pos, host.start_pos);
}
}  // namespace
}  // namespace Orca::BoProto
