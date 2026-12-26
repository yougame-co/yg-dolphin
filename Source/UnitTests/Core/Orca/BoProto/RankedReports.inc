// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BrawlOnline/ProtoResult.h"

#include <cmath>
#include <mutex>

#include <fmt/format.h>
#include <gtest/gtest.h>

namespace Orca::BoProto::RankedTest
{
namespace
{
using Clock = TimeSync::Clock;
#include "StockRanked.inc"

std::mutex s_mutex;
std::deque<Job> jobs;
std::vector<std::pair<std::string, picojson::value>> requests;

void Enqueue(Job job)
{
  jobs.push_back(std::move(job));
}

Outcome Post(const std::string&, const std::string& path, picojson::object body)
{
  requests.emplace_back(path, picojson::value(body));
  return Outcome::Done;
}

Outcome FetchResult(const std::string& id)
{
  requests.emplace_back("/v1/ranked/result", picojson::value(id));
  return Outcome::Done;
}

struct Match
{
  int mode;
  std::string match_id;
};
constexpr int MODE_RANKED = 0;
namespace GameSetup
{
u32 retries;
bool active;
std::mutex s_mutex;
std::array<std::vector<u8>, 2> s_members;
bool IsActive() { return active; }
bool LeaveIsFree() { return !s_stage_select; }
void OnGameRestarting(u32, u16, u16) { ++retries; }
u32 SetGameOf(u32 game) { return game - retries; }
void OnGameResult(u8, u16) {}
void OnGameNotCounted() {}
void End() { active = false; }
#include "StockSide.inc"
}  // namespace GameSetup
namespace Rooms
{
constexpr u8 SIDE_VOID = 0xff;
struct Report
{
  u32 game;
  u8 side;
  u16 stage;
};
std::vector<Report> reports;
void ReportSetGame(u32 game, u8 side, u16 stage) { reports.push_back({game, side, stage}); }
}  // namespace Rooms

#define NOTICE_LOG_FMT(...) ((void)0)
#include "StockReports.inc"
#undef NOTICE_LOG_FMT

class BoRanked : public testing::Test
{
protected:
  Gprb::Session::Lobby lobby;
  Checksum final;
  u32 desyncs = 0;
  ModeProperties mode;

  // The pinned reporter tracks its two-port set separately from history and
  // GameSetup. A room can have active strikes without a ranked result poll.
  void Configure(ModeProperties rules, std::array<std::string, 4> uids)
  {
    mode = rules;
    s_uids = std::move(uids);
    s_room = mode.report == ReportShape::RoomPorts;
    s_twos = mode.report == ReportShape::TeamPorts;
    s_reporting = mode.report != ReportShape::None && !lobby.pair_room;
    s_active = mode.set == SetSource::FixedPorts;
    GameSetup::active = mode.stage == StagePolicy::Strikes;
    s_stage_select = GameSetup::active;
    lobby.twos = mode.twos_group;
  }

  void SetUp() override
  {
    requests.clear();
    jobs.clear();
    Rooms::reports.clear();
    GameSetup::s_members = {};
    Configure(PropertiesFor(0), {"a", "b"});
    s_set_over = s_peer_gone = s_left_reported = s_desync_cancelled = false;
    s_match_id = "set";
    s_wins = {};
    GameSetup::retries = 0;
    lobby.game = 1;
    lobby.stage = 33;
    lobby.players[0] = {true, 7};
    lobby.players[1] = {true, 9};
    final.game_frame = 1045;
    final.fighters[0][1] = std::bit_cast<u32>(31.5f);
    final.fighters[0][2] = 2;
  }

  void Teams(ModeProperties rules = PropertiesFor(5))
  {
    Configure(rules, {"UID_A", "UID_B", "UID_D", "UID_C"});
    lobby.teams = true;
    final = {};
    final.game_frame = 1056;
    for (int i = 0; i < 4; ++i)
      lobby.players[i] = {true, 7, 0, {}, static_cast<u8>(i / 2)};
  }

  void Drain()
  {
    while (!jobs.empty())
    {
      auto job = std::move(jobs.front());
      jobs.pop_front();
      ASSERT_EQ(job.run(), Outcome::Done);
    }
  }

  void End(int winner, u8 quit_by = 0, bool desync = false, bool gone = false,
           bool confirmed = false)
  {
    Rig rig;
    Scheduler scheduler(rig, rig.transport, {}, 0, PadRules{3});
    if (desync)
      scheduler.ReceiveHealth(1, {0, 123});
    else if (!gone || confirmed)
      (quit_by ? rig.quit : rig.set) = 919;
    for (int frame = 0; frame < 938; ++frame)
    {
      if (gone && frame == 920)
        rig.Enqueue(1, Wire::Disconnect{});
      rig.Enqueue(1, Wire::Inputs{frame, {Pad{}}});
      const Step step = rig.NextPastHardSync(scheduler);
      if (step == Step::Ended)
        break;
      ASSERT_EQ(step, Step::Run);
    }
    ASSERT_EQ(rig.Next(scheduler), Step::Ended);
    ASSERT_TRUE(scheduler.Result());
    const auto& result = *scheduler.Result();
    ASSERT_EQ(result.end.desync, desync);
    ASSERT_EQ(result.end.peer_left, gone);
    final.game_frame = result.guest_frame;
    const bool cancelled = desync && mode.use_stock_desync_limit && ++desyncs >= DESYNC_LIMIT;
    if (auto game = GameResultFor(lobby, result, final, winner, quit_by, true, mode, cancelled))
      OnGameResult(*game);
    if (gone)
      OnPeerGone(false);
    ++lobby.game;
    Drain();
  }

  void ExpectGame(size_t index, const char* winner, int duration = 1045)
  {
    ASSERT_LT(index, requests.size());
    EXPECT_EQ(requests[index].first, "/v1/ranked/report-game");
    picojson::value expected;
    ASSERT_TRUE(picojson::parse(expected, R"({
      "matchId":"set","gameIndex":1,"winner":"a","stageId":33,"durationFrames":1045,
      "players":[{"uid":"a","characterId":7,"stocksRemaining":2,"damage":31.5},
                 {"uid":"b","characterId":9,"stocksRemaining":0,"damage":0}]})").empty());
    expected.get<picojson::object>()["winner"] = picojson::value(winner);
    expected.get<picojson::object>()["durationFrames"] = picojson::value(double(duration));
    expected.get<picojson::object>()["gameIndex"] = picojson::value(double(index + 1));
    EXPECT_EQ(requests[index].second.serialize(), expected.serialize());
  }

  void ExpectResult(size_t n)
  {
    ASSERT_EQ(requests.size(), n + 1);
    EXPECT_EQ(requests[n].first, "/v1/ranked/result");
    EXPECT_EQ(requests[n].second, picojson::value("set"));
  }
};

TEST_F(BoRanked, SparseRoomReportsFfaPlacementsByOriginalPort)
{
  Configure(PropertiesFor(3).Resolve({}), {"a", "", "c", "d"});
  lobby.players[1] = {};
  lobby.players[2] = {true, 9};
  lobby.players[3] = {true, 8};
  PortFinish finish;
  finish.out = {3, 0, 1, 2};  // P1 got stocks back in sudden death.
  const BoProto::Outcome set{{}, 1045, 919, false, -1};
  const auto game = GameResultFor(lobby, set, final, -1, 0, false, mode, false, &finish);
  ASSERT_TRUE(game);
  EXPECT_EQ(game->place, (std::array<u8, 4>{1, 0, 3, 2}));
  EXPECT_EQ(game->pickers, 4);
  OnGameResult(*game);
  Drain();
  ASSERT_EQ(requests.size(), 1u);
  const auto& body = requests.front().second;
  EXPECT_EQ(body.get("winner"), picojson::value("a"));
  const auto& rows = body.get("players");
  ASSERT_EQ(rows.get<picojson::array>().size(), 3u);
  EXPECT_EQ(rows.get(1).serialize(),
            R"({"characterId":9,"damage":0,"place":3,"port":3,"stocksRemaining":0,"uid":"c"})");
  EXPECT_EQ(rows.get(2).get("place"), picojson::value(2.0));
  lobby.session_wins[0] = 255;
  CountWins(lobby, *game);
  EXPECT_EQ(lobby.session_wins[0], 255);
}

TEST_F(BoRanked, FourPlayerRoomScoreTiesAndDeparture)
{
  Configure(PropertiesFor(3).Resolve({}), {"a", "b", "c", "d"});
  lobby.players[2] = {true, 9};
  lobby.players[3] = {true, 8};
  final.fighters[0][2] = 0;
  PortFinish finish;
  finish.score_place = {3, 1, 1, 3};
  const BoProto::Outcome set{{}, 1045, 919, false, -1};
  const auto result = [&] {
    return GameResultFor(lobby, set, final, -1, 0, false, mode, false, &finish);
  };
  const auto draw = result();
  ASSERT_TRUE(draw);
  EXPECT_EQ(draw->winner, 0xfe);
  EXPECT_EQ(draw->place, (std::array<u8, 4>{3, 1, 1, 3}));
  EXPECT_EQ(draw->pickers, 1);
  CountWins(lobby, *draw);
  EXPECT_EQ(lobby.session_wins, (std::array<u8, 4>{}));
  OnGameResult(*draw);
  Drain();
  ASSERT_EQ(requests.size(), 1u);
  EXPECT_TRUE(requests[0].second.get("winner").is<picojson::null>());
  EXPECT_EQ(requests[0].second.get("players").get<picojson::array>().size(), 4u);
  finish.gone = 2;
  finish.quit_ports = 1;
  const auto stayed = result();
  ASSERT_TRUE(stayed);
  EXPECT_EQ(stayed->place, (std::array<u8, 4>{0, 0, 1, 2}));
  EXPECT_EQ(stayed->pickers, 8);
  CountWins(lobby, *stayed);
  EXPECT_EQ(lobby.session_wins[2], 1);
}

TEST_F(BoRanked, TwosReportsMatchAllFourStockSeats)
{
  const auto* root = std::getenv("BO_GOLDEN_DIR");
  if (!root)
    GTEST_SKIP() << "Set BO_GOLDEN_DIR to the sanitized JSONL root";
  std::ifstream file(std::filesystem::path(root) / "2v2" / "packets.jsonl");
  ASSERT_TRUE(file);
  Teams();
  final.fighters[0][2] = 4;
  final.fighters[1][2] = 1;
  PortFinish team;
  team.out = {0, 0, 1, 2};
  const BoProto::Outcome set{{}, 1056, 929, false, -1};
  const auto game = GameResultFor(lobby, set, final, -1, 0, false, mode, false, &team);
  ASSERT_TRUE(game);
  EXPECT_EQ(game->pickers, 4);
  int count = 0;
  std::string line;
  while (std::getline(file, line))
  {
    if (line.find("POST /v1/ranked/report-game ") == std::string::npos)
      continue;
    picojson::value row;
    ASSERT_TRUE(picojson::parse(row, line).empty());
    auto body = row.get("http").get(0).get("body").get<picojson::object>();
    s_match_id = body.at("matchId").get<std::string>();
    // The HTTP wrapper adds the per-seat identity and engine metadata.
    for (auto field : {"uid", "playKey", "engine", "engineVersion"})
      body.erase(field);
    OnGameResult(*game);
    Drain();
    ASSERT_EQ(requests.size(), 1u);
    EXPECT_EQ(requests.front().first, "/v1/ranked/report-game");
    EXPECT_EQ(requests.front().second.serialize(), picojson::value(body).serialize());
    requests.clear();
    ++count;
  }
  EXPECT_EQ(count, 4);
}

TEST_F(BoRanked, CurrentTwosReportsLeavesAndDrawsWithoutDuelForfeit)
{
  Teams();
  PortFinish team;
  BoProto::Outcome set{{}, 1056, 929, false, -1};
  const auto result = [&] { return GameResultFor(lobby, set, final, -1, 2, false, mode, false, &team); };
  ASSERT_TRUE(result());
  EXPECT_EQ(result()->winner, 0xfe);
  EXPECT_EQ(result()->pickers, 5);
  team.score_place = {2, 2, 1, 1};
  EXPECT_EQ(result()->winner, 2);
  team.score_place = {};
  team.out = {1, 2, 3, 4};
  EXPECT_EQ(result()->winner, 2);
  final.fighters[0][2] = 1;  // Sudden death supersedes elimination.
  EXPECT_EQ(result()->winner, 0);
  team.quit_ports = 2;
  team.gone = 8;
  team.left_with_stocks = 2;
  const auto game = result();
  ASSERT_TRUE(game);
  EXPECT_EQ(game->num_players, 2);
  EXPECT_EQ(game->place, (std::array<u8, 4>{1, 0, 2, 0}));
  OnGameResult(*game);
  Drain();
  ASSERT_EQ(requests.size(), 1u);
  const auto& players = requests.front().second.get("players");
  EXPECT_EQ(players.get(1).serialize(), R"({"left":true,"port":2,"team":0,"uid":"UID_B"})");
  EXPECT_EQ(players.get(3).serialize(),
            R"({"eliminated":true,"left":true,"port":4,"team":1,"uid":"UID_C"})");
  set.end.peer_left = set.final_before_leave = true;
  EXPECT_FALSE(result());  // The other peers never saw this late gone mask.
  set.end.peer_left = false;
  set.quit = true;
  ASSERT_TRUE(result());
  OnGameResult(*result());
  Drain();
  EXPECT_EQ(requests.size(), 1u);
  set.end.desync = true;
  EXPECT_FALSE(result());
}

// 12-21 cross-play (Twos rerun G2): P4 dropped mid-game, every survivor marked it gone, and the
// other two left the group at game set one frame before our end frame. Orca reports that game as
// the seats that reached their end frame do.
TEST_F(BoRanked, TwosReportsAFinalSetWhenTheGroupLeavesAFrameEarly)
{
  Teams();
  final.fighters[0][2] = 2;
  final.fighters[1][2] = 1;
  PortFinish team;
  team.gone = 8;
  team.out = {0, 0, 1, 0};
  BoProto::Outcome reached{{1152, -1, false, false}, 1259, 1133, false, -1};
  BoProto::Outcome left{{1151, -1, false, true}, 1258, 1133, false, -1};
  left.final_before_leave = true;
  left.gone_at_set = 8;
  const auto result = [&](const BoProto::Outcome& outcome) {
    return GameResultFor(lobby, outcome, final, -1, 0, false, mode, false, &team);
  };
  const auto theirs = result(reached);
  const auto ours = result(left);
  ASSERT_TRUE(theirs);
  ASSERT_TRUE(ours);
  EXPECT_EQ(ours->winner, theirs->winner);
  EXPECT_EQ(ours->place, theirs->place);
  EXPECT_EQ(ours->pickers, theirs->pickers);
  EXPECT_EQ(ours->present, theirs->present);
  EXPECT_FALSE(ours->present[3]);
  EXPECT_EQ(ours->num_players, 3);
  OnGameResult(*ours);
  Drain();
  ASSERT_EQ(requests.size(), 1u);
  EXPECT_EQ(requests.front().first, "/v1/ranked/report-game");
  // Not final before the leave, or a port gone only after the set (here, not at it): no report.
  left.gone_at_set = 0;
  EXPECT_FALSE(result(left));
  left.gone_at_set = 8;
  left.final_before_leave = false;
  EXPECT_FALSE(result(left));
}

TEST_F(BoRanked, RatingDoesNotDiscardPortResultsOrEnableDuelRules)
{
  // A test declaration only. There is no search ID or new stock set counter.
  auto rated_teams = PropertiesFor(5);
  rated_teams.ranked = true;
  rated_teams.twos_group = false;
  Teams(rated_teams);
  ASSERT_TRUE(mode.ranked);
  ASSERT_FALSE(s_active);
  PortFinish finish;
  finish.out = {1, 2, 0, 0};
  final.fighters[2][2] = final.fighters[3][2] = 1;
  BoProto::Outcome set{{}, 1056, 929, false, -1};
  const auto game = GameResultFor(lobby, set, final, -1, 0, false, mode, false, &finish);
  ASSERT_TRUE(game);
  EXPECT_EQ(game->winner, 2);
  CountWins(lobby, *game);
  EXPECT_EQ(lobby.session_wins, (std::array<u8, 4>{0, 0, 1, 1}));
  OnGameResult(*game);
  Drain();
  ASSERT_EQ(requests.size(), 1u);
  EXPECT_EQ(requests.front().first, "/v1/ranked/report-game");
  const auto& body = requests.front().second;
  EXPECT_EQ(body.get("winner"), picojson::value("UID_D"));
  const auto& rows = body.get("players");
  ASSERT_EQ(rows.get<picojson::array>().size(), 4u);
  EXPECT_EQ(rows.get(3).get("team"), picojson::value(1.0));
  EXPECT_EQ(rows.get(3).get("place"), picojson::value(1.0));
  set.quit = true;
  const auto quit = GameResultFor(lobby, set, final, -1, 1, true, mode, false, &finish);
  ASSERT_TRUE(quit);
  EXPECT_EQ(quit->end, Gprb::Session::GameEnd::Runback);
  EXPECT_EQ(quit->winner, 0xff);
  OnGameResult(*quit);
  Drain();
  EXPECT_EQ(requests.size(), 1u);
}

TEST_F(BoRanked, RoomSetScoresTheSideOfTheWinningPort)
{
  Teams(PropertiesFor(3).Resolve(5));
  GameSetup::s_members = {std::vector<u8>{0, 1}, std::vector<u8>{2, 3}};
  PortFinish finish;
  finish.out = {1, 2, 0, 0};
  final.fighters[2][2] = 1;
  BoProto::Outcome set{{}, 1056, 929, false, -1};
  const auto game = GameResultFor(lobby, set, final, -1, 0, false, mode, false, &finish);
  ASSERT_TRUE(game);
  ASSERT_EQ(game->winner, 2);
  OnGameResult(*game);
  Drain();
  ASSERT_EQ(requests.size(), 1u);
  ASSERT_EQ(Rooms::reports.size(), 1u);
  EXPECT_EQ(Rooms::reports.front().game, 1u);
  EXPECT_EQ(Rooms::reports.front().side, 1);
  EXPECT_EQ(Rooms::reports.front().stage, 33);
  lobby.pair_room = true;
  EXPECT_FALSE(GameResultFor(lobby, set, final, -1, 0, false, mode, false, &finish));
}

TEST_F(BoRanked, SearchFighterDoesNotLockGameOne)
{
  Gprb::Session::LockIn lock;
  lock.ready = true;
  lock.char_kind = 7;
  EXPECT_FALSE(LockForGame(lock, 1, PropertiesFor(0)));
  EXPECT_TRUE(LockForGame(lock, 1, PropertiesFor(1)));
  EXPECT_FALSE(LockForGame(lock, 1, PropertiesFor(5)));
  lock.game = 1;
  EXPECT_TRUE(LockForGame(lock, 1, PropertiesFor(0)));
  EXPECT_FALSE(LockForGame(lock, 2, PropertiesFor(0)));
}

TEST_F(BoRanked, WinTwoOne)
{
  End(0);
  End(1);
  EXPECT_EQ(requests.size(), 2u);
  End(0);
  OnPeerGone(false);
  OnCleanup(nullptr);
  Drain();
  ExpectGame(0, "a");
  ExpectGame(1, "b");
  ExpectGame(2, "a");
  ExpectResult(3);
}

TEST_F(BoRanked, QuitLosesOneGameThenLeave)
{
  End(-1, 1);
  ExpectGame(0, "b");
  EXPECT_FALSE(s_set_over);
  OnCleanup(nullptr);
  Drain();
  ExpectResult(2);
  ASSERT_GE(requests.size(), 2u);
  EXPECT_EQ(requests[1].first, "/v1/ranked/report-leave");
  EXPECT_EQ(requests[1].second.serialize(), R"({"kind":"left","matchId":"set"})");
}

TEST_F(BoRanked, PeerGoneMidSet)
{
  End(0);
  End(-1, 0, false, true);
  OnCleanup(nullptr);
  Drain();
  ExpectGame(0, "a");
  ExpectResult(2);
  ASSERT_GE(requests.size(), 2u);
  EXPECT_EQ(requests[1].first, "/v1/ranked/report-leave");
  EXPECT_EQ(requests[1].second.serialize(), R"({"early":false,"kind":"opponent_left","matchId":"set"})");
}

TEST_F(BoRanked, ConfirmedDeciderBeforeDisconnect)
{
  End(0);
  End(0, 0, false, true, true);
  OnCleanup(nullptr);
  Drain();
  ExpectGame(0, "a");
  ExpectGame(1, "a", 1039);
  ExpectResult(2);
}

TEST_F(BoRanked, PoorQualityVoidsSet)
{
  OnQualityAbort(Gprb::PeerData::QualityCause::Link, true);
  OnPeerGone(true);
  OnCleanup(nullptr);
  Drain();
  ExpectResult(1);
  ASSERT_FALSE(requests.empty());
  EXPECT_EQ(requests[0].first, "/v1/ranked/report-leave");
  EXPECT_EQ(requests[0].second.serialize(),
            R"({"cause":"link","early":true,"kind":"match_quality","matchId":"set"})");
}

TEST_F(BoRanked, DesyncRetriesSameIndexThenCancels)
{
  End(-1, 0, true);
  EXPECT_TRUE(requests.empty());
  End(0);
  ExpectGame(0, "a");
  End(-1, 0, true);
  EXPECT_EQ(requests.size(), 1u);
  End(-1, 0, true);
  OnCleanup(nullptr);
  Drain();
  ExpectResult(2);
  ASSERT_GE(requests.size(), 2u);
  EXPECT_EQ(requests[1].first, "/v1/ranked/report-leave");
  EXPECT_EQ(requests[1].second.serialize(), R"({"kind":"desync","matchId":"set"})");
}

TEST_F(BoRanked, UnrankedReportsFinishedGamesOnly)
{
  Configure(PropertiesFor(1), {"a", "b"});
  End(0);
  End(-1, 1);
  End(-1, 0, true);
  End(-1, 0, false, true);
  ExpectGame(0, "a");
  EXPECT_EQ(requests.size(), 1u);
}
}  // namespace
}  // namespace Orca::BoProto::RankedTest
