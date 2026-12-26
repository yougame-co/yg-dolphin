// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Control.h"
#include "Core/Orca/BoProto/InputDelay.h"
#include "Core/Orca/BoProto/Scheduler.h"
#include "Core/Orca/BrawlOnline/ProtoRoomSet.h"
#include "Core/Orca/BrawlOnline/ProtoTicket.h"

#include "BrawlOnline/Online/GameSetup.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "BrawlOnline/Online/OnlineSession.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace Orca::BoProto
{
namespace
{
using namespace std::chrono_literals;
using Kind = ControlEvent::Kind;
using Time = std::chrono::microseconds;
constexpr std::array<std::uint8_t, 48> KEY{1, 2};

MatchFound Match(bool host, int mode = 1)
{
  MatchFound match;
  match.mode = mode;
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

TEST(BoControl, RoomAdmissionUsesOccupiedPortsAndDesignatedHost)
{
  ::Online::Match room;
  room.mode = 3;
  room.local_player_index = 3;
  room.room_host_port = 3;
  for (int port : {4, 3, 1, 2})
  {
    auto& player = room.players.emplace_back();
    player.port = port;
    player.is_local = port == 4;
  }
  for (int count : {4, 3, 2})
  {
    SCOPED_TRACE(count);
    const auto match = Backend::MatchForTicket(room, "");
    ASSERT_TRUE(match);
    EXPECT_FALSE(match->room_teams);
    EXPECT_FALSE(match->is_host);
    EXPECT_EQ(match->room_host, 2);
    EXPECT_EQ(bool(Backend::MatchForTicket(room, "0")), count == 2);
    auto invalid = *match;
    invalid.is_host = true;
    EXPECT_NE(Backend::AdmissionError(invalid, ""), nullptr);
    invalid = *match;
    invalid.peers.front().local = false;
    EXPECT_NE(Backend::AdmissionError(invalid, ""), nullptr);
    room.room_teams = room.room_team_colors = true;
    const auto teams = Backend::MatchForTicket(room, "");
    ASSERT_TRUE(teams);
    EXPECT_EQ(teams->room_teams, count > 2);
    EXPECT_EQ(teams->room_team_colors, count > 2);
    room.room_teams = room.room_team_colors = false;
    room.players.pop_back();
    room.room_host_port = 2;
    EXPECT_FALSE(Backend::MatchForTicket(room, ""));
    room.room_host_port = 3;
  }
}

TEST(BoControl, RoomSetCoversOnlyDeclaredSides)
{
  ::Online::Match room;
  room.mode = 3;
  room.players.emplace_back().port = 3;
  room.players.emplace_back().port = 1;
  auto& set = room.set.emplace();
  EXPECT_FALSE(Backend::RoomSet(room));  // Right count, wrong ports.
  set.members[1] = {2};
  set.side_ports[1] = 2;
  EXPECT_TRUE(Backend::RoomSet(room));
  room.players.emplace_back().port = 2;
  EXPECT_FALSE(Backend::RoomSet(room));
  set.members[0].push_back(1);
  set.members[1].push_back(3);
  room.players.emplace_back().port = 4;
  EXPECT_FALSE(Backend::RoomSet(room));  // Four-player FFA.
  room.room_teams = true;
  EXPECT_TRUE(Backend::RoomSet(room));
  set.members[1].back() = 1;
  EXPECT_FALSE(Backend::RoomSet(room));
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
  EXPECT_TRUE(join.Remote(0).suggestions);
  EXPECT_TRUE(host.Remote(1).bundles);
  EXPECT_FALSE(host.Remote(1).suggestions);
}

struct Pair
{
  explicit Pair(int mode = 1, ControlOptions options = ControlOptions{42})
      : host(Match(true, mode), options), join(Match(false, mode), std::move(options))
  {
  }
  Control host, join;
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
    host.SetRtt(1, 5);
    join.SetRtt(0, 5);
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

TEST(BoControl, SkinIdsAreOptionalAndKeepTheStockCostume)
{
  for (const std::string ids : {"", "012345abcdef", "012345abcdef012345abcdef", "not-a-skin"})
  {
    SCOPED_TRACE(ids);
    Pair pair;
    pair.host.SetRtt(1, 5);
    pair.join.SetRtt(0, 5);
    Selection pick{7, 1};
    pick.skin = ids;
    ASSERT_TRUE(pair.join.LockIn(1, pick));
    ASSERT_TRUE(pair.host.LockIn(0, Selection{7}));
    pair.Step();
    pair.Step();
    const auto expected = ids == "not-a-skin" ? std::string{} : ids;
    ASSERT_TRUE(pair.host.Setup().players[1]);
    EXPECT_EQ(pair.host.Setup().players[1]->skin, expected);
    ASSERT_TRUE(pair.join.Setup().players[1]);
    EXPECT_EQ(pair.join.Setup().players[1]->skin, expected);
    EXPECT_EQ(pair.join.Setup().players[1]->costume, 1);
    ASSERT_TRUE(pair.join.Setup().players[0]);
    EXPECT_TRUE(pair.join.Setup().players[0]->skin.empty());
  }
}

TEST(BoControl, RoomFfaUsesThePlayingHostForSparseAndFullRosters)
{
  MatchFound room;
  room.mode = 3;
  room.room_host = 2;
  room.peers = {{3}, {2}, {0}};
  for (int count : {3, 4})
  {
    SCOPED_TRACE(count);
    std::array<std::unique_ptr<Control>, 4> seats;
    for (const auto& player : room.peers)
    {
      const int port = player.slot;
      room.local_slot = port;
      room.is_host = port == room.room_host;
      auto& seat = seats[port];
      seat = std::make_unique<Control>(room, ControlOptions{42});
      ASSERT_TRUE(seat->LockIn(port, Selection{static_cast<u8>(port + 1)}));
      seat->Tick(0ms);
    }
    auto& host = *seats[2];
    host.TakeMessages();
    for (const auto& player : room.peers)
    {
      if (player.slot == 2)
        continue;
      EXPECT_EQ(host.Setup().game, 0u);
      ASSERT_TRUE(host.Receive(player.slot, seats[player.slot]->TakeMessages().at(0)));
      host.Tick(1ms);
    }
    ASSERT_EQ(host.Setup().game, 1u);
    const auto state = host.TakeMessages().back();
    auto& guest = *seats[3];
    EXPECT_FALSE(guest.Receive(0, state));
    if (count == 3)
    {
      auto forged = state;
      const auto row = forged.find(",255,3]");
      ASSERT_NE(row, state.npos);
      forged.replace(row, 7, ",0,3]");
      ASSERT_TRUE(guest.Receive(2, forged));
      EXPECT_EQ(guest.Setup().game, 0u);
    }
    ASSERT_TRUE(guest.Receive(2, state));
    EXPECT_EQ(guest.Setup().game, 1u);
    EXPECT_FALSE(guest.Setup().teams);
    EXPECT_EQ(guest.Setup().players[1].has_value(), count == 4);
    EXPECT_EQ(guest.CurrentGame().session_seed, 42u);
    ASSERT_TRUE(host.Init({}));
    std::array<u8, 52> wrong{};
    wrong[11] = 1;
    EXPECT_FALSE(host.SetupReady(wrong, 0, host.Ports()));
    EXPECT_TRUE(Saw(host, Kind::SetupMismatch));
    if (count == 3)
      room.peers.push_back({1});
  }
}

TEST(BoControl, SparseTeamRoomUsesOnlyOccupiedSeats)
{
  MatchFound room;
  room.mode = 3;
  room.room_host = room.local_slot = 2;
  room.is_host = room.room_teams = true;
  room.peers = {{0}, {2}, {3}};
  Control host(room);
  ASSERT_TRUE(host.LockIn(2, Selection{7, 0, 7, 1}));
  for (int port : {0, 3})
  {
    room.local_slot = port;
    room.is_host = false;
    Control guest(room);
    ASSERT_TRUE(guest.LockIn(port, Selection{7, 0, 7, 0}));
    guest.Tick(0ms);
    ASSERT_TRUE(host.Receive(port, guest.TakeMessages().at(0)));
  }
  host.Tick(1ms);
  ASSERT_TRUE(host.Setup().teams);
  ASSERT_FALSE(host.Setup().players[1]);
  ASSERT_TRUE(host.Init({}));
  std::array<u8, 52> key{};
  key[11] = 1;
  key[41] = 255;  // Vacant P2.
  key[46] = 1;
  EXPECT_TRUE(host.SetupReady(key, 0, 0xd));
}

TEST(BoControl, TeamRoomUsesPortOrderAndOnlyTheRoomHost)
{
  MatchFound match;
  match.mode = 3;
  match.room_host = 2;
  match.room_teams = match.room_team_colors = true;
  match.room_pickers = 1 << 3;
  match.peers = {{3}, {1}, {0}, {2}};
  std::array<std::unique_ptr<Control>, 4> seats;
  std::array<std::string, 4> locks;
  for (int i = 0; i < 4; ++i)
  {
    match.local_slot = i;
    match.is_host = i == match.room_host;
    auto& seat = seats[i];
    seat = std::make_unique<Control>(match);
    Selection lock{static_cast<u8>(i + 1)};
    lock.team = i % 2;
    lock.stage = i + 1;
    ASSERT_TRUE(seat->LockIn(i, lock));
    seat->Tick(0ms);
    locks[i] = seat->TakeMessages().at(0);
  }
  auto& host = *seats[2];
  ASSERT_TRUE(host.Receive(0, locks[0]));
  ASSERT_TRUE(host.Receive(1, locks[1]));
  host.Tick(1ms);
  EXPECT_EQ(host.Setup().game, 0u);
  ASSERT_TRUE(host.Receive(3, locks[3]));
  host.Tick(2ms);
  const auto setup = host.TakeMessages().at(0);
  EXPECT_NE(setup.find("\"teamColors\":true"), setup.npos);
  auto& guest = *seats[1];
  auto forged = setup;
  forged.replace(forged.find("\"slot\":2"), 8, "\"slot\":3");
  EXPECT_FALSE(guest.Receive(3, forged));
  auto duplicate = setup;
  duplicate.replace(duplicate.find(",1,3]"), 5, ",1,1]");
  ASSERT_TRUE(guest.Receive(2, duplicate));
  EXPECT_EQ(guest.Setup().game, 0u);
  ASSERT_TRUE(guest.Receive(2, setup));
  ASSERT_EQ(guest.Setup().stage, 4);
  for (int i = 0; i < 4; ++i)
  {
    ASSERT_TRUE(guest.Setup().players[i]);
    EXPECT_EQ(guest.Setup().players[i]->team, i % 2);
    EXPECT_EQ(guest.Setup().players[i]->kind, i + 1);
  }
  ASSERT_TRUE(host.Init({}));
  EXPECT_FALSE(host.SetupReady(std::array<u8, 52>{}, 0, 15));
  EXPECT_TRUE(Saw(host, Kind::SetupMismatch));
}

TEST(BoControl, TeamSetWaitsForValidTeamsAndStrikes)
{
  MatchFound room;
  room.mode = 3;
  room.room_host = 2;
  room.room_teams = true;
  room.room_pickers = 15;
  room.peers = {{3}, {1}, {0}, {2}};
  bool decided = false;
  ControlOptions options{42};
  options.set_stage = [&](unsigned) -> std::optional<std::pair<u16, u16>> {
    if (!decided)
      return {};
    return std::pair{33, 2};
  };
  std::array<std::unique_ptr<Control>, 4> seats;
  auto lock = [&](int i, u8 team) {
    Selection pick{7};
    pick.team = team;
    pick.stage = 4;
    ASSERT_TRUE(seats[i]->LockIn(i, pick));
  };
  for (int i = 0; i < 4; ++i)
  {
    room.local_slot = i;
    room.is_host = i == room.room_host;
    seats[i] = std::make_unique<Control>(room, options);
    lock(i, 0);
  }
  auto& host = *seats[2];
  auto deliver = [&](int i, Time now) {
    seats[i]->Tick(now);
    for (const auto& msg : seats[i]->TakeMessages())
      ASSERT_TRUE(host.Receive(i, msg));
  };
  host.Tick(0ms);
  seats[0]->SetCursor(std::array{2, -10, 20, 3});
  for (int i : {0, 1, 3})
    deliver(i, 1ms);
  host.Tick(2ms);
  EXPECT_NE(host.SetupError(), 0);
  ASSERT_TRUE(host.Remote(0).cursor);
  EXPECT_EQ(host.Remote(0).cursor->x, -10);
  lock(3, 1);
  deliver(3, 3ms);
  host.Tick(1000ms);
  EXPECT_FALSE(host.Remote(0).cursor);
  EXPECT_EQ(host.SetupError(), 0);
  EXPECT_EQ(host.Setup().game, 0u);
  decided = true;
  host.Tick(1001ms);
  ASSERT_EQ(host.Setup().stage, 33);
  EXPECT_EQ(host.Setup().asl, 2);
}

void LockRoom(Control& host, const MatchFound& room, Selection own)
{
  ASSERT_TRUE(host.LockIn(room.local_slot, own));
  for (const auto& player : room.peers)
  {
    if (player.slot == room.local_slot)
      continue;
    auto other = room;
    other.local_slot = player.slot;
    other.is_host = false;
    Control guest(other);
    ASSERT_TRUE(guest.LockIn(player.slot, Selection{7}));
    guest.Tick(0ms);
    ASSERT_TRUE(host.Receive(player.slot, guest.TakeMessages().at(0)));
  }
  host.Tick(1ms);
  ASSERT_EQ(host.Setup().game, 1u);
}

TEST(BoControl, EmptyTicketStagesDoNotRestrictRoomPicks)
{
  auto room = Match(true, 3);
  room.room_host = 0;
  room.room_pickers = 1;
  room.pick_from_stages = true;
  for (int count : {2, 3})
  {
    SCOPED_TRACE(count);
    if (count == 3)
      room.peers.push_back({2});
    Control host(room, ControlOptions{42});
    Selection own{7};
    own.stage = 7;  // Valid pick outside the fallback random draw.
    ASSERT_NO_FATAL_FAILURE(LockRoom(host, room, own));
    EXPECT_EQ(host.Setup().stage, 7);
  }
}

TEST(BoControl, RoomStageRightsFollowOccupiedPortsAndTheLastResult)
{
  MatchFound room;
  room.mode = 3;
  room.is_host = true;
  room.room_host = room.local_slot = 2;
  room.peers = {{2}, {0}};
  room.room_pickers = 6;  // P2 is vacant, P3 is the picker.
  room.pick_from_stages = true;
  for (int count : {2, 3, 4})
  {
    SCOPED_TRACE(count);
    ControlOptions options{42};
    options.stages = {33};
    Control host(room, options);
    EXPECT_EQ(host.StagePickers(), count == 4 ? 6 : 4);
    Selection own{7};
    own.stage = 4;  // Disallowed, so the host draws from the room list.
    ASSERT_TRUE(host.LockIn(2, own));
    for (const auto& player : room.peers)
    {
      if (player.slot == 2)
        continue;
      auto other = room;
      other.local_slot = player.slot;
      other.is_host = false;
      Control guest(other);
      Selection lock{7};
      if (player.slot == 0)
        lock.stage = 0xfffe;  // Ineligible pending picks never stall the draw.
      ASSERT_TRUE(guest.LockIn(player.slot, lock));
      guest.Tick(0ms);
      ASSERT_TRUE(host.Receive(player.slot, guest.TakeMessages().at(0)));
    }
    host.Tick(1ms);
    EXPECT_EQ(host.Setup().stage, 33);
    host.SetWinner(2, 1);
    EXPECT_EQ(host.StagePickers(), 1);
    host.SetWinner(0xfe, 15);
    EXPECT_EQ(host.StagePickers(), host.Ports());
    options.anyone_picks = true;
    Control anyone(room, options);
    anyone.SetWinner(2, 1);
    EXPECT_EQ(anyone.StagePickers(), anyone.Ports());
    if (count < 4)
      room.peers.push_back({count == 2 ? 3 : 1});
  }
}

TEST(BoControl, SeededStageDraw)
{
  ControlOptions options{42};
  options.stages = {1, 2, 4, 5, 6, 9, 12, 13, 28, 31, 33, 35, 45, 46};
  Pair pair(1, options);
  pair.Lobby();
  // The Windows host draws index 12 for seed 42 and game 1.
  EXPECT_EQ(pair.host.Setup().stage, 45);
  EXPECT_EQ(pair.join.Setup().stage, 45);
}

ControlOptions RankedOptions()
{
  ControlOptions options{42};
  options.set_stage = [](unsigned) { return std::pair<u16, u16>{33, 2}; };
  return options;
}

TEST(BoControl, RankedResumesAtLastCommonFrame)
{
  auto options = RankedOptions();
  options.restore = [](int f, const RecoveryFrame* r) {
    EXPECT_EQ(f, 100);
    EXPECT_TRUE(r);
    return picojson::value(picojson::object{{"frame", picojson::value(double(f))}});
  };
  Pair pair(0, std::move(options));
  pair.Run();
  pair.host.Desync(101);
  auto messages = pair.host.TakeMessages();
  ASSERT_FALSE(messages.empty());
  ASSERT_TRUE(pair.join.Receive(0, messages.front()));
  std::vector<RecoveryFrame> frames(3);
  frames[0].state.crc = 11;
  frames[1].state.crc = 12;
  frames[2].state.crc = 13;
  pair.host.Recover(100, frames);
  frames[1].state.crc = 14;
  pair.join.Recover(100, frames);
  ASSERT_TRUE(pair.host.LockIn(0, Selection{8}));
  ASSERT_TRUE(pair.join.LockIn(1, Selection{8}));
  pair.Step();
  pair.Step();
  ASSERT_TRUE(Saw(pair.join, Kind::SetupDecided));
  EXPECT_EQ(pair.join.Setup().game, 2u);
  EXPECT_EQ(pair.join.Setup().stage, 33);
  ASSERT_TRUE(pair.join.Setup().players[0]);
  EXPECT_EQ(pair.join.Setup().players[0]->kind, 7);
  EXPECT_EQ(pair.join.Setup().restore.get("frame"), picojson::value(100.0));
}

TEST(BoControl, RankedQualityAbortReachesBothPlayers)
{
  Pair pair(0, RankedOptions());
  pair.Run();
  EXPECT_FALSE(pair.host.CheckQuality(120, 0s, 0, 0));
  EXPECT_FALSE(pair.host.CheckQuality(270, 5s, 0, 150));
  ASSERT_TRUE(pair.host.CheckQuality(420, 10s, 0, 300));
  EXPECT_EQ(pair.host.QualityAbort(), Gprb::PeerData::QualityCause::OwnPc);
  auto messages = pair.host.TakeMessages();
  ASSERT_FALSE(messages.empty());
  ASSERT_TRUE(pair.join.Receive(0, messages.front()));
  EXPECT_EQ(pair.join.QualityAbort(), Gprb::PeerData::QualityCause::Link);
}

// Her 0.2.59 (bug report #817): in the countdown an unchanged state goes twice, then only every
// STATE_KEEPALIVE (it went every 50 ms tick before), and an unchanged "cd" again only after
// CD_RESEND (10 ms before). A grown sample list still goes at once.
TEST(BoControl, CountdownRepeatsLikeHer0259)
{
  Pair pair;
  pair.Lobby();
  SyncBlock sync;
  sync.serial = 1;
  ASSERT_TRUE(pair.host.SetupReady(KEY, 0xffff, 3, sync, {{"Task"}}));
  ASSERT_TRUE(pair.join.SetupReady(KEY, 0x2000, 3));
  pair.Step();
  pair.Step();
  pair.join.SyncApplied();
  for (int i = 0; i < 3; ++i)
    pair.Step();
  ASSERT_TRUE(Saw(pair.host, Kind::BarrierPassed));
  auto& host = pair.host;
  const auto is_cd = [](const std::string& text) {
    return text.find("\"t\":\"cd\"") != std::string::npos;
  };
  const auto tick = [&](Time at, bool cd) {
    host.Tick(at);
    const auto messages = host.TakeMessages();
    return std::count_if(messages.begin(), messages.end(),
                         [&](const std::string& text) { return is_cd(text) == cd; });
  };
  // The countdown's own change and its two repeats.
  Time t = pair.now;
  for (int i = 1; i <= 3; ++i)
    tick(t + i * 50ms, false);
  t += 150ms;
  // Nothing changes: no state until STATE_KEEPALIVE after the last one went.
  long states = 0;
  for (int i = 1; i <= 6; ++i)
    states += tick(t + i * 50ms, false);
  EXPECT_EQ(states, 0);  // every 50 ms tick before 0.2.59: 6
  // Then the keepalive, once, within STATE_KEEPALIVE of the last one.
  states = 0;
  for (int i = 7; i <= 13; ++i)
    states += tick(t + i * 50ms, false);
  EXPECT_EQ(states, 1);

  // A "cd" goes as soon as there are samples, again only after CD_RESEND, at once when they grow.
  t += 700ms;
  ASSERT_TRUE(host.Countdown(2, 0));
  EXPECT_EQ(tick(t + 1ms, true), 1);
  EXPECT_EQ(tick(t + 11ms, true), 0);
  EXPECT_EQ(tick(t + 41ms, true), 0);
  EXPECT_EQ(tick(t + 1ms + CD_RESEND, true), 1);
  ASSERT_TRUE(host.Countdown(3, 0));
  EXPECT_EQ(tick(t + 61ms, true), 1);
}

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

// Only the socket owner and matchmaking are stand-ins. Compile the backend's
// Status and the pinned GameBridge cleanup branch together (bo-proto-tests).
namespace Client
{
struct Connection
{
  std::atomic<bool> ended{false};
};
std::mutex s_mutex;
std::optional<Connection> s_pending;

#include "BackendStatus.inc"

struct MatchState
{
  std::string handoff;
  Online::SessionStatus session;
  bool idle;
};

void Cleanup()
{
  s_pending.reset();
}

MatchState GetMatchState()
{
  return {s_pending ? "started" : "", Status(), !s_pending};
}

#include "PeerGone.inc"

// The stand-in has no game thread. Check the pinned cleanup orders the
// opponent's departure before releasing the session.
bool notified = false;
void TellRankedPeerGone(const Gprb::Session::Lobby&)
{
  EXPECT_TRUE(s_pending.has_value());
  notified = true;
}

bool PollMatchState()
{
  auto ms = GetMatchState();
#define NOTICE_LOG_FMT(...)
#include "PeerCleanup.inc"
#undef NOTICE_LOG_FMT
  return ms.idle;
}
}  // namespace Client

TEST(BoControl, UnrankedStartFindsOpponentAfterPeerLeaves)
{
  for (const bool timeout : {false, true})
  {
    SCOPED_TRACE(timeout);
    Pair pair;
    pair.Run();
    if (timeout)
      pair.host.GameSet(919, 0);
    else
      pair.host.Quit(919);
    pair.host.Advance(938);
    ASSERT_TRUE(Saw(pair.host, Kind::NextGame));

    Transport transport(pair.host, Match(true), [](int, const auto&) { return true; },
                        [] { return std::optional<Mm::Client::Packet>{}; });
    Client::notified = false;
    Client::s_pending.emplace();
    constexpr u8 CMD_FIND_OPPONENT = 0xB4;
    std::vector<u8> requests;
    const auto press_start = [&] {
      // Connection::Drive publishes a failed poll as ended.
      if (!transport.Poll(TimeSync::Clock::time_point(pair.now)))
        Client::s_pending->ended = true;
      // Model PPOnline's Unranked CSS with a character selected. onMatchState
      // unlocks on MM_IDLE, then START posts a search (online_menu.cpp:5595).
      if (Client::PollMatchState())
        requests.push_back(CMD_FIND_OPPONENT);
    };
    press_start();
    ASSERT_TRUE(requests.empty());  // A game ending alone keeps the set.
    ASSERT_EQ(Client::Status().phase, "running");
    if (timeout)
      pair.now += 21s;
    else
    {
      pair.join.Leave();
      const auto messages = pair.join.TakeMessages();
      ASSERT_FALSE(messages.empty());
      ASSERT_TRUE(pair.host.Receive(1, messages.front()));
    }
    press_start();
    EXPECT_EQ(requests, std::vector<u8>{CMD_FIND_OPPONENT});
    EXPECT_TRUE(Client::notified);
    EXPECT_EQ(Client::Status().phase, "idle");
  }
}

TEST(BoControl, BarrierKeepsNonzeroHashAcrossLegacyStates)
{
  for (int count : {2, 3, 4})
  {
    SCOPED_TRACE(count);
    auto room = Match(true, 3);
    room.room_host = 0;
    for (int i = 2; i < count; ++i)
      room.peers.push_back({i});
    Control host(room);
    const auto state = [&](int port, std::string fields) {
      return host.Receive(port, R"({"t":"st","host":false,"at_s":true,"slot":)" +
                                    std::to_string(port) + "," + fields + "}");
    };
    EXPECT_FALSE(state(1, R"("match":1,"setup":"ffffffffffffffff","at_start":true)"));
    EXPECT_TRUE(state(1, R"("match":0,"setup":"0000000000000000")"));
    EXPECT_TRUE(state(1, R"("match":0,"setup":"1234567890abcdef","gb":1)"));
    EXPECT_TRUE(state(1, R"("match":0)"));
    EXPECT_TRUE(state(1, R"("match":0,"setup":"0000000000000000")"));
    EXPECT_TRUE(host.Remote(1).bundles);
    if (count > 2)
    {
      EXPECT_TRUE(state(2, R"("match":0,"setup":"ffffffffffffffff","gb":0)"));
      EXPECT_FALSE(host.Remote(2).bundles);
    }
    EXPECT_FALSE(state(1, R"("match":0,"setup":"ffffffffffffffff")"));
    EXPECT_TRUE(Saw(host, Kind::SetupMismatch));
  }
}

void CheckLateSetupHash(int count, bool at_start, bool matches)
{
  SCOPED_TRACE(count);
  SCOPED_TRACE(at_start);
  auto room = Match(true, 3);
  room.room_host = 0;
  if (count == 3)
    room.peers.push_back({2});
  Control host(room, ControlOptions{42});
  ASSERT_NO_FATAL_FAILURE(LockRoom(host, room, Selection{7}));
  ASSERT_TRUE(host.Init({}));
  ASSERT_TRUE(host.SetupReady(KEY, 0, host.Ports()));
  picojson::value local;
  ASSERT_TRUE(picojson::parse(local, host.TakeMessages().back()).empty());
  ASSERT_TRUE(local.get("setup").is<std::string>());
  auto hash = local.get("setup").get<std::string>();
  ASSERT_EQ(hash.size(), 16u);
  if (!matches)
    hash[0] = hash[0] == '1' ? '2' : '1';

  // The last peer clears the barrier without a hash. Its first hash arrives with at_start.
  const int last = count - 1;
  auto state = [&](int port, bool start) {
    picojson::object fields{{"t", picojson::value("st")}, {"host", picojson::value(false)},
                            {"match", picojson::value(0.)}, {"slot", picojson::value(double(port))},
                            {"at_s", picojson::value(true)}, {"hold", picojson::value(0.)},
                            {"applied", picojson::value(true)}, {"at_start", picojson::value(start)}};
    if (port != last)
      fields["setup"] = local.get("setup");
    else if (start)
      fields["setup"] = picojson::value(hash);
    return host.Receive(port, picojson::value(fields).serialize());
  };
  for (int port = 1; port < count; ++port)
    ASSERT_TRUE(state(port, false));
  host.Tick(2ms);
  ASSERT_TRUE(Saw(host, Kind::BarrierPassed));
  ASSERT_TRUE(host.Countdown(118, 0));
  if (at_start)
    host.AtStart(true);
  for (int port = 1; port < last; ++port)
    ASSERT_TRUE(state(port, true));
  EXPECT_EQ(state(last, true), matches);
  if (!at_start)
    host.AtStart(true);
  host.Tick(3ms);
  host.Tick(100ms);
  const auto events = host.TakeEvents();
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events.front().kind, matches ? Kind::GameStart : Kind::SetupMismatch);
  bool sent_go = false;
  for (const auto& message : host.TakeMessages())
  {
    picojson::value sent;
    ASSERT_TRUE(picojson::parse(sent, message).empty());
    sent_go |= sent.get("go") == picojson::value(true);
  }
  EXPECT_EQ(sent_go, matches);
}

TEST(BoControl, LateSetupMismatchAbortsBeforeGo)
{
  for (int count : {2, 3})
    for (bool at_start : {false, true})
      CheckLateSetupHash(count, at_start, false);
}

TEST(BoControl, LateMatchingSetupAllowsGo)
{
  for (int count : {2, 3})
    for (bool at_start : {false, true})
      CheckLateSetupHash(count, at_start, true);
}

TEST(BoControl, RejectMismatch)
{
  Pair pair;
  pair.Lobby();
  ASSERT_TRUE(pair.host.SetupReady(KEY, 0, 3));
  // The joiner sees the peer hash before establishing its own, the host afterwards.
  ASSERT_TRUE(pair.join.Receive(0, pair.host.TakeMessages().back()));
  ASSERT_TRUE(pair.join.SetupReady(std::array<std::uint8_t, 48>{2}, 0, 3));
  EXPECT_FALSE(pair.host.Receive(1, pair.join.TakeMessages().back()));
  pair.join.Tick(pair.now + 20ms);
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

// Her Normal setting: the delay is her ProfileInputDelay(0, GameRoundTrip(rtt)), picked from the
// control channel's round trip at the game's start; unmeasured gives 2; a fixed delay stays.
TEST(BoControl, RankedPingCheckCountsOnlyAReplyFromTheCurrentPeer)
{
  using ::Online::GameSetup::LeaveIsFreeInPingCheck;
  Control c(Match(false));
  c.SetRtt(1, 5);  // local
  EXPECT_FALSE(c.PeerAnswered());
  EXPECT_TRUE(LeaveIsFreeInPingCheck(2, c.PeerAnswered(), false));
  c.SetRtt(0, 0);  // a reply within one clock tick still counts
  ASSERT_TRUE(c.PeerAnswered());
  EXPECT_TRUE(LeaveIsFreeInPingCheck(0.99, c.PeerAnswered(), false));
  EXPECT_FALSE(LeaveIsFreeInPingCheck(1, c.PeerAnswered(), false));
  EXPECT_FALSE(LeaveIsFreeInPingCheck(14.99, c.PeerAnswered(), false));
  EXPECT_TRUE(LeaveIsFreeInPingCheck(15, c.PeerAnswered(), false));
  EXPECT_TRUE(LeaveIsFreeInPingCheck(2, c.PeerAnswered(), true));
  EXPECT_FALSE(Control(Match(false)).PeerAnswered());
}

TEST(BoControl, NormalDelayIsHerRuleFromTheRoundTrip)
{
  EXPECT_EQ(Delay::NormalInputDelay(-1), 2);
  EXPECT_EQ(Delay::NormalInputDelay(60), 1);   // 77 ms in game
  EXPECT_EQ(Delay::NormalInputDelay(95), 2);   // 0.9.945 live match
  EXPECT_EQ(Delay::NormalInputDelay(140), 3);  // 157 ms in game
  EXPECT_EQ(Delay::NormalInputDelay(300), 6);
  ControlOptions normal;
  normal.auto_delay = true;
  Control c(Match(false), normal);
  double rtt = 0;
  EXPECT_EQ(c.PickInputDelay(&rtt), 2);  // nothing measured yet
  EXPECT_EQ(rtt, -1);
  c.SetRtt(0, 60);
  EXPECT_EQ(c.PickInputDelay(&rtt), 1);
  EXPECT_EQ(rtt, 60);
  EXPECT_EQ(c.CurrentGame().input_delay, 1);
  ControlOptions fixed;
  fixed.input_delay = 4;
  Control f(Match(false), fixed);
  f.SetRtt(0, 60);
  EXPECT_EQ(f.PickInputDelay(&rtt), 4);
  EXPECT_EQ(rtt, -1);
}

TEST(BoControl, AutoProfilesUseBasePingRuleWithoutExtraPadFrame)
{
  Control control(Match(false));
  struct Sample
  {
    double game_rtt_ms;
    int normal, aggressive, smooth;
  };
  for (const Sample sample : {Sample{80, 1, 1, 2}, Sample{120, 2, 1, 3}, Sample{150, 3, 1, 4},
                              Sample{200, 4, 3, 5}})
  {
    // The profile adds one poll interval to the measured control RTT.
    control.SetRtt(0, sample.game_rtt_ms - Delay::GAME_POLL_RTT_MS);
    for (const auto& [setting, frames] : {std::pair{Delay::DELAY_NORMAL, sample.normal},
                                         std::pair{Delay::DELAY_AGGRESSIVE, sample.aggressive},
                                         std::pair{Delay::DELAY_SMOOTH, sample.smooth}})
    {
      control.SetDelaySetting(setting, {});
      EXPECT_EQ(control.PickInputDelay(), frames)
          << "setting " << setting << " at " << sample.game_rtt_ms << " ms";
    }
  }
}

// Her [Online] InputDelay setting: -3 is 0 frames, 1-9 fixed frames (every mode), 0 Normal, -1
// Aggressive and -2 Smooth profiles; ORCA_BO_DELAY (one digit) wins.
TEST(BoControl, DelaySettingMapsAsHers)
{
  const auto resolve = [](int setting, std::string_view env = {}) {
    ControlOptions o;
    ResolveDelay(o, setting, env);
    return o;
  };
  EXPECT_FALSE(resolve(-3).auto_delay);
  EXPECT_EQ(resolve(-3).input_delay, 0);
  EXPECT_FALSE(resolve(4).auto_delay);
  EXPECT_EQ(resolve(4).input_delay, 4);
  EXPECT_FALSE(resolve(9).auto_delay);
  EXPECT_EQ(resolve(9).input_delay, 9);
  EXPECT_TRUE(resolve(0).auto_delay);
  EXPECT_EQ(resolve(0).delay_level, 0);
  EXPECT_TRUE(resolve(-1).auto_delay);
  EXPECT_EQ(resolve(-1).delay_level, -1);
  EXPECT_TRUE(resolve(-2).auto_delay);
  EXPECT_EQ(resolve(-2).delay_level, 1);
  EXPECT_FALSE(resolve(-1, "5").auto_delay);
  EXPECT_EQ(resolve(-1, "5").input_delay, 5);
  // The level reaches the pick: at a 127 ms round trip Aggressive 1, Normal 3, Smooth 4.
  for (const auto& [setting, frames] : {std::pair{-1, 1}, std::pair{0, 3}, std::pair{-2, 4}})
  {
    Control c(Match(false), resolve(setting));
    c.SetRtt(0, 127);
    EXPECT_EQ(c.PickInputDelay(), frames) << "setting " << setting;
  }
  // Re-read at a game's start: a change applies from the next game.
  Control c(Match(false), resolve(0));
  c.SetRtt(0, 127);
  c.SetDelaySetting(-3, {});
  EXPECT_EQ(c.PickInputDelay(), 0);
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
  Transport transport(c, Match(false), [](int, const auto&) { return true; },
                      [] { return std::optional<Mm::Client::Packet>{}; });
  ASSERT_TRUE(transport.Poll({}));
  EXPECT_FALSE(transport.Poll(TimeSync::Clock::time_point{} + 21s));
  EXPECT_EQ(transport.Unheard(), 1);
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

namespace Orca::BoProto
{
TEST(BoControl, RankedWaitsForStrikesAndExchangesChoices)
{
  auto a = Match(true);
  auto b = Match(false);
  a.mode = b.mode = 0;
  ControlOptions options;
  std::optional<std::pair<std::uint16_t, std::uint16_t>> decision;
  options.set_stage = [&](std::uint32_t game) {
    EXPECT_EQ(game, 1u);
    return decision;
  };
  Control host(a, options), join(b);
  ASSERT_TRUE(host.LockIn(0, Selection{7}));
  ASSERT_TRUE(join.LockIn(1, Selection{9}));
  const picojson::object extra{{"gs", picojson::value(picojson::object{{"g", picojson::value(1.)}})}};
  join.SetExtra(extra);
  join.Tick(20ms);
  for (const auto& text : join.TakeMessages())
    ASSERT_TRUE(host.Receive(1, text));
  host.Tick(40ms);
  ASSERT_EQ(host.PeerExtra(1), extra);
  ASSERT_TRUE(host.PlayerLock(1));
  EXPECT_EQ(host.PlayerLock(1)->kind, 9);
  EXPECT_EQ(host.Setup().game, 0u);
  decision = {{33, 0}};
  host.Tick(100ms);
  for (const auto& text : host.TakeMessages())
    ASSERT_TRUE(join.Receive(0, text));
  EXPECT_EQ(host.Setup().stage, 33);
  EXPECT_EQ(join.Setup().stage, 33);
}
}  // namespace Orca::BoProto
