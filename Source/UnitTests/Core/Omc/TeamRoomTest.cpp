// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/TeamRoom.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <memory>
#include <utility>

#include "Common/ScopeGuard.h"
#include "Core/Orca/Session/Events.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/Controllers.h"
#include "Core/Omc/MatchState.h"
#include "Core/Omc/QueueRules.h"
#include "Core/Omc/TeamPads.h"
#include "FreeForAllOffer.h"
#include "MeshFixture.h"
#include "Core/Orca/Session/YouGameRoom.h"
#include "PrivateTeamWire.h"
#include "RandomTeamWire.h"
#include "TeamFixture.h"
#include "TeamWireChecks.h"

namespace OmcMeshTests
{
namespace
{
TEST(OmcTeamPads, RestorePresentAndAbsentOverridesWhenTheAttemptEnds)
{
  const auto layer = std::make_shared<Config::Layer>(Config::LayerType::Netplay);
  const auto& p3 = Config::GetInfoForSIDevice(2);
  const auto& p4 = Config::GetInfoForSIDevice(3);
  layer->Set(p3, SerialInterface::SIDEVICE_WIIU_ADAPTER);
  {
    Omc::TeamPads pads(layer);
    EXPECT_TRUE(pads.Active());
    EXPECT_EQ(layer->Get(p3), SerialInterface::SIDEVICE_GC_CONTROLLER);
    EXPECT_EQ(layer->Get(p4), SerialInterface::SIDEVICE_GC_CONTROLLER);
  }
  EXPECT_EQ(layer->Get(p3), SerialInterface::SIDEVICE_WIIU_ADAPTER);
  EXPECT_FALSE(layer->Exists(p4.GetLocation()));
  const auto base = std::make_shared<Config::Layer>(Config::LayerType::Base);
  EXPECT_FALSE(Omc::TeamPads(base).Active());
  EXPECT_FALSE(base->Exists(p3.GetLocation()));
}

constexpr std::string_view POOL = "omc-1:pplus-2v2";

class OmcTeamRoom : public OmcSignedMesh
{
protected:
  void SetUp() override
  {
    ASSERT_NO_FATAL_FAILURE(OmcSignedMesh::SetUp());
    ASSERT_NO_FATAL_FAILURE(Doubles());
    pool = MeshPool::Queue(decl, POOL);
    ASSERT_TRUE(pool);
    pool->Request(request);
    request["queue"] = Json("private");
    request["room"] = Json("YBCF");
    ticket = Parse(R"({"mode":"2v2","room":"abcdef","room_code":"YBCF"})");
    ticket.get<picojson::object>()["omc1"] = decl;
  }

  bool Bind() { return pool->BindRoom(ticket, request, "pplus", "1.2.3", std::string(40, 'a')); }
  picojson::object request;
  Json ticket;
};

Json TwoLocalLobby()
{
  return Parse(R"({
    "host":"0","lifecycle":"game","revision":7,"full":true,"playing":false,"ready":["1"],
    "players":[{"id":"0","name":"Ada"},{"id":"1","name":"Bo"}],
    "participants":[
      {"slot":0,"port":0,"team":0,"localIndex":0,"connectionId":"0","id":"0","name":"Ada"},
      {"slot":1,"port":1,"team":0,"localIndex":1,"connectionId":"0","name":"Ada P2",
       "id":"local:00000000-0000-4000-8000-000000000001","user":null},
      {"slot":2,"port":2,"team":1,"localIndex":0,"connectionId":"1","id":"1","name":"Bo"},
      {"slot":3,"port":3,"team":1,"localIndex":1,"connectionId":"1","name":"Bo P2",
       "id":"local:00000000-0000-4000-8000-000000000002","user":null}]})");
}

TEST_F(OmcTeamRoom, TwoComputersSignFourFixedSeats)
{
  ASSERT_EQ(request.at("local_players"), Json(1.));
  ASSERT_FALSE(request.contains("omc_player_2"));
  pool->local_players = pool->max_local = 2;
  pool->Request(request);
  request["queue"] = Json("private");
  request["omc_player"] = Json(Hex(players[0].id));
  request["omc_player_2"] = Json(Hex(players[1].id));
  auto& d = decl.get<picojson::object>();
  d["teams"] = Parse("[0,0,1,1]");
  d["local_players"] = Json(2.);
  d["lobby"].get<picojson::object>()["maxLocalPlayers"] = Json(2.);
  ticket.get<picojson::object>()["omc1"] = decl;
  EXPECT_FALSE(Bind());  // Older app omitted the echo.
  ticket.get<picojson::object>()["local_players"] = Json(2.);
  ASSERT_TRUE(Bind());
  ASSERT_TRUE(pool->TwoLocal());
  pool->Request(request);
  ASSERT_TRUE(Bind());  // The same long room, two keys and two seats on renewal.
  const auto second = request.extract("omc_player_2");
  EXPECT_FALSE(Bind());
  request["omc_player_2"] = request.at("omc_player");
  EXPECT_FALSE(Bind());
  request["omc_player_2"] = second.mapped();
  ASSERT_TRUE(Bind());
  const auto state = TwoLocalLobby();
  const Bytes wanted{2, 4, 3, 12, 0, 0, 0, 0, 1, 0, 1, 0, 2, 1, 0, 1, 3, 1, 1, 1};
  for (u8 i = 0; i < 2; ++i)
  {
    const auto live = DoublesRoster::Read(state, *pool, std::to_string(i));
    ASSERT_TRUE(live);
    EXPECT_EQ(live->roster, wanted);
    EXPECT_EQ(live->local, i);
    ASSERT_TRUE(Check("0011", "", i, false, &*live)) << refusal;
    EXPECT_EQ(signed_roster, wanted);
    auto fields = Parse(offer);
    const auto matches = [&] {
      return live->Matches(fields, *pool, mint_payload, fields.get("compatibility").to_str(),
                           std::time(nullptr), &refusal);
    };
    ASSERT_TRUE(matches()) << refusal;
    EXPECT_FALSE(fields.contains("release") || fields.contains("orca_branch"));
    EXPECT_EQ(fields.get("lobby").get("compatibility"), fields.get("compatibility"));
    fields.get<picojson::object>().erase("lobby");
    EXPECT_FALSE(matches());
    fields = Parse(offer);
    auto& lobby = fields.get("lobby").get<picojson::object>();
    lobby["compatibility"] = Json(pool->pool + ":b1111111111111111:t:yg");
    EXPECT_FALSE(matches());
    lobby["compatibility"] = fields.get("compatibility");
    lobby["maxLocalPlayers"] = Json(1.);
    EXPECT_FALSE(matches());
    lobby["maxLocalPlayers"] = Json(2.);
    EXPECT_FALSE(live->Matches(fields, *pool, mint_payload, pool->pool + ":b1111111111111111:t:yg",
                               std::time(nullptr)));
    ASSERT_TRUE(matches()) << refusal;
    auto& keys = fields.get("peers").get(i).get("playerKeys").get<picojson::array>();
    keys[1] = keys[0];
    EXPECT_FALSE(matches());
    fields = Parse(offer);
    fields.get("rows").get(1).get<picojson::object>()["seat"] = Json(0.);
    EXPECT_FALSE(matches());
    fields = Parse(offer);
    fields.get("declaration").get<picojson::object>()["minPeers"] = Json(4.);
    EXPECT_FALSE(matches());
    EXPECT_FALSE(Check("0011", "remoteSeat", i, false, &*live));
  }
  // Rooms 7fc2e0219d, omc-relay.test.mts:3274-3289 and omc-verdict.ts:10-16.
  // The guest voted first. Both votes appear host first on reconnect. A new
  // revision keeps the same four people but must not inherit the old result.
  auto playing = state;
  auto& frame = playing.get<picojson::object>();
  frame["playing"] = Json(true);
  frame["ready"] = frame["matchConnections"] = Parse(R"(["0","1"])");
  frame["matchParticipants"] = frame.at("participants");
  ASSERT_TRUE(DoublesRoster::ValidLocalLobby(playing, "1"));
  const auto live = DoublesRoster::Read(state, *pool, "1");
  ASSERT_TRUE(live);
  ASSERT_TRUE(DoublesRoster::Read(playing, *pool, "1", true) == live);
  RoomDecisions history;
  const auto first = Check("0011", "", 1, false, &*live);
  ASSERT_TRUE(first) << refusal;
  history.Track(*first);
  auto result = Parse(R"({"t":"match-result","rev":7,"status":"confirmed","ratings":null,)"
                      R"("places":[{"port":0,"placement":1},{"port":1,"placement":1},)"
                      R"({"port":2,"placement":2},{"port":3,"placement":2}]})");
  auto& verdict = result.get<picojson::object>();
  verdict["room"] = Json(first->Room());
  verdict["matchId"] = Parse(offer).get("matchId");
  history.Frame(result);
  EXPECT_EQ(first->Verdict(), TeamVerdict::Red);
  ++private_revision;
  decl.get<picojson::object>()["matchId"] = Json("20000000-0000-4000-8000-000000000008");
  const auto second_game = Check("0011", "", 1, false, &*live);
  ASSERT_TRUE(second_game) << refusal;
  history.Track(*second_game);
  history.Frame(result);
  EXPECT_EQ(second_game->Verdict(), TeamVerdict::Pending);
  verdict["rev"] = Json(double(private_revision));
  verdict["matchId"] = Parse(offer).get("matchId");
  history.Frame(result);
  EXPECT_EQ(second_game->Verdict(), TeamVerdict::Red);

  for (auto field : {"id", "connectionId", "port", "slot", "user", "localIndex", "team"})
  {
    auto broken = state;
    broken.get("participants").get(1).get<picojson::object>().erase(field);
    EXPECT_FALSE(DoublesRoster::Read(broken, *pool, "0")) << field;
  }
}

TEST_F(OmcTeamRoom, CreateJoinAndRenewStayPrivate)
{
  for (bool create : {false, true})
  {
    pool = MeshPool::Queue(decl, POOL);
    ASSERT_TRUE(pool);
    if (create)
    {
      request.erase("room");
      request["create_room"] = Json(true);
      EXPECT_FALSE(Bind());
      ticket.get<picojson::object>()["create_room"] = Json(true);
    }
    ASSERT_TRUE(Bind());
    ASSERT_TRUE(pool->menu_room);
    EXPECT_FALSE(pool->menu_queue);
    EXPECT_STREQ(pool->HelloRelease(), "");
    request.clear();
    pool->Request(request);
    EXPECT_EQ(request.at("room"), Json("abcdef"));
    EXPECT_EQ(request.at("queue"), Json("private"));
    EXPECT_EQ(request.at("ranked"), Json(false));
    for (auto key : {"create_room", "orca_branch", "orca_build", "slug", "omc_engine_release"})
      EXPECT_FALSE(request.contains(key));
    ASSERT_TRUE(Bind());
    for (u8 seat = 0; seat < 4; ++seat)
    {
      auto grant = Check("0123", "", seat);
      ASSERT_TRUE(grant) << refusal;
      EXPECT_TRUE(grant->Lineup().IsFriends());
      for (auto key : {"omc_session", "omc_player", "omc_fingerprint"})
        request[key] = mint_payload.at(key);
      EXPECT_TRUE(pool->MatchesLaunch(request, *grant->Config().me));
    }
    EXPECT_FALSE(Check("1203", ""));
    request["room"] = Json("ghijkl");
    EXPECT_FALSE(Bind());
  }
}

TEST_F(OmcTeamRoom, NoOpenQueueFallbackOrSubstitutedDeclaration)
{
  const auto good = ticket;
  for (auto key : {"mode", "room", "room_code", "omc1"})
  {
    ticket = good;
    ticket.get<picojson::object>().erase(key);
    EXPECT_FALSE(Bind()) << key;
  }
  for (auto key : {"mode", "room", "room_code", "queue", "slug", "orca_branch", "orca_build"})
  {
    ticket = good;
    ticket.get<picojson::object>()[key] = Json("other");
    EXPECT_FALSE(Bind()) << key;
  }
  for (auto key : {"issuer", "issuerName", "keyId", "slug", "orca_branch", "orca_build", "teams",
                   "lobby", "mode", "room", "queue", "caps"})
  {
    ticket = good;
    ticket.get<picojson::object>().at("omc1").get<picojson::object>().erase(key);
    EXPECT_FALSE(Bind()) << key;
  }
  ticket = good;
  auto& d = ticket.get<picojson::object>().at("omc1").get<picojson::object>();
  d["teams"] = Parse("[0,0,0,1]");
  EXPECT_FALSE(Bind());
  ticket = good;
  EXPECT_FALSE(pool->BindRoom(ticket, request, "other", "1.2.3", std::string(40, 'a')));
  EXPECT_FALSE(pool->BindRoom(ticket, request, "pplus", "1.2.4", std::string(40, 'a')));
  EXPECT_FALSE(pool->BindRoom(ticket, request, "pplus", "1.2.3", std::string(40, 'b')));
  request["queue"] = Json("casual");
  EXPECT_FALSE(Bind());
  EXPECT_TRUE(pool->launch.empty());
  EXPECT_FALSE(pool->menu_room);
}

TEST_F(OmcTeamRoom, CodeRoomWireChecksAllSeatsAndTheSignedReceipt)
{
  namespace Wire = PrivateWire;
  const auto authority = Parse(Wire::ISSUER);
  const auto welcome = Parse(Wire::WELCOME);
  const auto lobby = Parse(Wire::LOBBY);
  const auto frame = Parse(Wire::OFFER);
  const auto fields = Parse(Wire::PAYLOAD);
  const auto proofs = Parse(Wire::PROOFS);
  const auto receipt = Parse(Wire::RECEIPT);
  const auto room = welcome.get("room").get("code").to_str();
  const auto compatibility = welcome.get("room").get("lobby").get("compatibility").to_str();
  ASSERT_EQ(frame.get("revision"), Parse(Wire::REQUEST).get("revision"));
  ASSERT_EQ(frame.get("revision"), Parse(Wire::BEGIN).get("revision"));
  ASSERT_EQ(frame.get("claim"), Parse(Wire::BEGIN).get("claim"));
  ASSERT_EQ(frame.get("claim"), fields.get("claim"));
  ASSERT_EQ(frame.get("revision"), fields.get("revision"));
  const std::string payload = Wire::PAYLOAD;
  ASSERT_EQ(frame.get("offer"), Json(Base64(Bytes(payload.begin(), payload.end()))));

  // Only the local app declaration supplies the build. No build fields are added to the wire.
  auto& app = decl.get<picojson::object>();
  app["issuerName"] = Json("fixture.invalid");
  app["issuer"] = authority.get("publicKey");
  app["keyId"] = authority.get("id");
  app["teams"] = Parse("[0,0,1,1]");
  app["room"] = Json(room);
  app["slug"] = Json("sandbox-sumo");
  pool = MeshPool::Queue(decl, POOL);
  ASSERT_TRUE(pool);
  ticket.get<picojson::object>()["omc1"] = decl;
  ticket.get<picojson::object>()["room"] = Json(room);
  ASSERT_TRUE(pool->BindRoom(ticket, request, "sandbox-sumo", "1.2.3", std::string(40, 'a')));
  EXPECT_FALSE(fields.contains("lobby"));  // makeOffer only includes it with two local seats.
  ASSERT_EQ(fields.get("compatibility"), Json(compatibility));
  ASSERT_TRUE(pool->MatchesOffer(fields));
  auto invite = *pool;
  invite.menu_room = false;
  EXPECT_FALSE(invite.MatchesOffer(fields));
  auto partial = fields;
  partial.get("declaration").get<picojson::object>()["version"] = Json("1.2.3");
  EXPECT_FALSE(pool->MatchesOffer(partial));
  const auto bytes = Orca::Net::DecodeInlineKeyframe(receipt.get("receipt").to_str(),
                                                      Wire::RECEIPT_SIZE);
  ASSERT_TRUE(bytes);
  ASSERT_EQ(bytes->at(0), 1);
  const auto length = (size_t(bytes->at(1)) << 24) | (size_t(bytes->at(2)) << 16) |
                      (size_t(bytes->at(3)) << 8) | bytes->at(4);
  ASSERT_LE(length, bytes->size() - 5);
  Omc::Digest agreement;
  omc_sha256(bytes->data() + 5, length, agreement.data());
  EXPECT_FALSE(receipt.contains("matchId"));
  ASSERT_EQ(receipt.get("room"), Json(room));
  ASSERT_EQ(receipt.get("rev"), fields.get("revision"));
  request.clear();
  pool->Request(request);
  for (u8 i = 0; i < 4; ++i)
  {
    SCOPED_TRACE(int(i));
    const auto id = fields.get("ids").get(i).to_str();
    const auto roster = DoublesRoster::Read(welcome, *pool, id);
    ASSERT_TRUE(roster);
    ASSERT_EQ(roster->local, i);
    EXPECT_TRUE(DoublesRoster::Read(lobby, *pool, id) == roster);
    const auto vote = Parse(Wire::VOTES[i]);
    const auto start = Parse(Wire::STARTS[i]);
    ASSERT_EQ(vote.get("t"), Json("ready"));
    ASSERT_EQ(vote.get("claim"), frame.get("claim"));
    ASSERT_EQ(vote.get("offer"), frame.get("offer"));
    ASSERT_EQ(vote.get("revision"), frame.get("revision"));
    ASSERT_EQ(start.get("matchId"), fields.get("matchId"));
    ASSERT_EQ(start.get("matchConnections"), fields.get("ids"));
    ASSERT_EQ(start.get("revision"), frame.get("revision"));
    ASSERT_TRUE(DoublesRoster::Read(start, *pool, id) == roster);
    ASSERT_TRUE(DoublesRoster::Read(start, *pool, id, true) == roster);
    const auto& grant = start.get("omc1");
    for (const char* key : {"claim", "offer", "revision"})
      ASSERT_EQ(grant.get(key), frame.get(key));
    auto me = std::make_shared<omc_identity>();
    const auto& proof = proofs.get(i);
    const auto& identity = vote.get("identity");
    auto converted = proof;
    for (const auto* key : {"session", "player", "delegation"})
    {
      const auto decoded = Orca::Net::DecodeInlineKeyframe(
          proof.get(key).to_str(), std::string_view(key) == "delegation" ? 64 : 32);
      ASSERT_TRUE(decoded);
      converted.get<picojson::object>()[key] = Json(Hex(*decoded));
    }
    ASSERT_TRUE(PublicProof(converted, me.get()));
    ASSERT_EQ(identity.get("session"), proof.get("session"));
    for (const auto* key : {"player", "delegation", "notAfter"})
      ASSERT_EQ(identity.get("seats").get(0).get(key), proof.get(key));
    const auto sig = Orca::Net::DecodeInlineKeyframe(identity.get("sig").to_str(), 64);
    ASSERT_TRUE(sig);
    const auto claim = frame.get("claim").to_str();
    std::array<u8, 16> raw{};
    ASSERT_EQ(claim.size(), 2 * raw.size());
    for (size_t j = 0; j < raw.size(); ++j)
    {
      const auto* at = claim.data() + 2 * j;
      ASSERT_EQ(std::from_chars(at, at + 2, raw[j], 16).ptr, at + 2);
    }
    EXPECT_EQ(omc_verify(me->session.id, "yougame accept1", raw.data(), raw.size(), sig->data()), 0);
    request["omc_player"] = converted.get("player");
    request["omc_session"] = converted.get("session");
    const auto fp = Orca::Net::DecodeInlineKeyframe(identity.get("fingerprint").to_str(), 32);
    ASSERT_TRUE(fp);
    request["omc_fingerprint"] = Json(Hex(*fp));
    std::string why;
    ASSERT_TRUE(roster->Matches(fields, *pool, request, compatibility, 1800000000, &why)) << why;
    auto changed = fields;
    changed.get("peers").get((i + 1) % 4).get<picojson::object>()["fingerprint"] = Json("other");
    EXPECT_FALSE(roster->Matches(changed, *pool, request, compatibility, 1800000000));
    const auto admission = Admission::Verify(*pool, grant, payload, room, true, Hex(*fp), me,
                                             1800000000, &request, &*roster, &why);
    ASSERT_TRUE(admission) << why;
    EXPECT_EQ(admission->Revision(), 4);
    const auto checked = Omc::VerifyReceipt(*bytes, admission->TrustForReceipt(agreement),
                                             admission->Lineup());
    EXPECT_TRUE(checked.error.empty()) << checked.error;
    MeshRoom link(*admission, {}, [](std::string_view) { return 0; });
    const auto result = Parse(Wire::RESULT);
    ASSERT_EQ(result.get("rev"), frame.get("revision"));
    auto stale = result;
    stale.get<picojson::object>()["rev"] = Json(1.);
    link.Frame(stale, {});
    EXPECT_EQ(admission->Verdict(), TeamVerdict::Pending);
    link.Frame(result, {});
    EXPECT_EQ(admission->Verdict(), TeamVerdict::Red);
    const auto late = picojson::object{{"t", Json("matchVoid")}, {"reason", Json("drop")},
                                       {"room", Json(room)}, {"rev", frame.get("revision")},
                                       {"matchId", fields.get("matchId")}};
    link.Frame(Json(late), {});
    EXPECT_EQ(admission->Verdict(), TeamVerdict::Red);
  }
}

namespace Room = Omc::TeamRoom;

Json Lobby(int revision, int count = 4)
{
  picojson::array players, participants;
  for (int port = 0; port < count; ++port)
  {
    const Json id(std::to_string(port));
    players.emplace_back(picojson::object{{"id", id}, {"name", Json("Seat" + std::to_string(port))}});
    participants.emplace_back(picojson::object{
        {"id", id}, {"connectionId", id}, {"slot", Json(double(port))}, {"localIndex", Json(0.)},
        {"port", Json(double(port))}, {"team", Json(double(port / 2))}});
  }
  return Json(picojson::object{
      {"t", Json("lobby")}, {"host", Json("0")}, {"revision", Json(double(revision))},
      {"players", Json(players)}, {"participants", Json(participants)}, {"ready", Parse(R"(["1"])")},
      {"playing", Json(false)}, {"full", Json(count == 4)}});
}

class OmcTeamLobby : public testing::Test
{
protected:
  void TearDown() override { Room::Begin({}); }
};

TEST_F(OmcTeamLobby, ReadyCarriesOfflineOrderIntoTheMatchWithoutBorrowingASpare)
{
  using namespace Orca::UX;
  const Common::ScopeGuard cleanup([] {
    SetLocalPadCount(1);
    StopControllerStream();
    Orca::Events::SetLocalPadSource({});
  });
  Snapshot snapshot{.session = "pair", .held = true,
                    .pads = {{.index = 3, .id = "first"}, {.index = 1, .id = "second"}}};
  AcceptAppPads(snapshot);
  SharePads(true);
  snapshot.pads[0].pressed[0] = true;
  AcceptAppPads(snapshot);
  SharePads(false);
  Room::Begin({Omc::OnlineMode::LocalTeams, {}});
  Room::Observe("FAKE", "0", TwoLocalLobby());
  EXPECT_FALSE(Room::Ready());
  EXPECT_NE(Room::View().text.find("two controllers"), std::string::npos);
  snapshot.pads[1].pressed[2] = true;
  AcceptAppPads(snapshot);
  ASSERT_TRUE(Room::Ready());
  SetLocalPadCount(2);
  // Unassigned devices share offline in ascending slot order, independent of list order.
  ASSERT_TRUE(PeekLocalPad(0) && PeekLocalPad(1));
  EXPECT_FALSE(PeekLocalPad(0)->button & PAD_BUTTON_A);
  EXPECT_TRUE(PeekLocalPad(1)->button & PAD_BUTTON_A);
  std::ranges::reverse(snapshot.pads);
  snapshot.pads[1].id = "replacement";
  AcceptAppPads(snapshot);
  EXPECT_EQ(PeekLocalPad(1)->button, 0);
  EXPECT_NE(PeekLocalPad(0)->button, 0);
  snapshot.pads[1].id = "first";
  AcceptAppPads(snapshot);
  EXPECT_TRUE(PeekLocalPad(1)->button & PAD_BUTTON_A);
}

TEST_F(OmcTeamLobby, BothLocalRowsFollowTheConnectionAndCannotChangeTeams)
{
  Room::Begin({Omc::OnlineMode::LocalTeams, {}});
  auto half = TwoLocalLobby();
  half.get("participants").get<picojson::array>().resize(2);
  half.get("players").get<picojson::array>().resize(1);
  half.get("ready").get<picojson::array>().clear();
  half.get("full") = Json(false);
  Room::Observe("FAKE", "0", half, true);
  auto page = Room::View();
  EXPECT_EQ(page.state, Room::State::Waiting);
  EXPECT_TRUE(page.seats[0].you && page.seats[1].you);
  EXPECT_FALSE(page.seats[2].occupied || page.seats[3].occupied);
  EXPECT_FALSE(page.can_find_pair || page.can_change_team);
  EXPECT_FALSE(Room::SetTeamForPort(1, 1));
  EXPECT_FALSE(Room::FindPair());
  EXPECT_FALSE(Room::AcceptPair());

  auto full = TwoLocalLobby();
  Room::Observe("FAKE", "0", full, true);
  page = Room::View();
  EXPECT_EQ(page.state, Room::State::Ready);
  EXPECT_EQ(page.seats[1].name, "Ada P2");
  EXPECT_EQ(page.seats[3].name, "Bo P2");
  EXPECT_TRUE(page.seats[2].ready && page.seats[3].ready);
  EXPECT_FALSE(page.seats[2].you || page.seats[3].you || page.can_change_team);
  auto& remote = full.get("players").get(1).get<picojson::object>();
  remote["away"] = Json(true);
  Room::Observe("FAKE", "0", full);
  page = Room::View();
  EXPECT_TRUE(page.seats[2].away && page.seats[3].away);
  EXPECT_FALSE(Room::Ready());
  remote.erase("away");
  Room::Observe("FAKE", "0", full);
  EXPECT_EQ(Room::View().state, Room::State::Ready);
  full.get("participants").get<picojson::array>().pop_back();
  Room::Observe("FAKE", "0", full);
  EXPECT_EQ(Room::View().state, Room::State::Failed);
  EXPECT_FALSE(Room::Ready());
}

TEST_F(OmcTeamLobby, WaitForFourAndReleaseOnlyThisRevisionsVote)
{
  Room::Begin(Room::Join("YBCF"));
  for (int n = 1; n < 4; ++n)
  {
    Room::Observe("YBCF", "0", Lobby(n, n));
    const auto page = Room::View();
    EXPECT_EQ(page.code, "YBCF");
    EXPECT_EQ(page.state, Room::State::Waiting);
    EXPECT_FALSE(page.seats[n].occupied);
    EXPECT_FALSE(Room::Ready());
  }
  Room::Observe("YBCF", "0", Lobby(4));
  const auto page = Room::View();
  EXPECT_EQ(page.state, Room::State::Ready);
  EXPECT_TRUE(page.seats[0].you);
  EXPECT_TRUE(page.seats[1].ready);
  EXPECT_FALSE(page.seats[2].ready);
  EXPECT_EQ(page.seats[3].team, 1);
  EXPECT_EQ(page.seats[3].port, 3);
  EXPECT_EQ(page.seats[3].name, "Seat3");
  EXPECT_TRUE(Room::HoldVote(4, "four"));
  EXPECT_FALSE(Room::TakeAction());
  EXPECT_TRUE(Room::Ready());
  EXPECT_FALSE(Room::Ready());
  EXPECT_EQ(Room::View().state, Room::State::Starting);
  Room::Observe("YBCF", "0", Lobby(5, 3));  // left before the finder sent our vote
  EXPECT_FALSE(Room::TakeAction());
  Room::Observe("YBCF", "0", Lobby(4));
  EXPECT_EQ(Room::View().state, Room::State::Waiting);
  Room::Observe("YBCF", "0", Lobby(6));
  EXPECT_TRUE(Room::HoldVote(4, "stale"));
  EXPECT_TRUE(Room::HoldVote(6, "six"));
  EXPECT_TRUE(Room::Ready());
  const auto vote = Room::TakeAction();
  ASSERT_TRUE(vote);
  EXPECT_FALSE(vote->leave);
  EXPECT_EQ(vote->frame, "six");
  EXPECT_FALSE(Room::TakeAction());
  EXPECT_FALSE(Room::HoldVote(6, "six"));  // already consented, retry allowed
  Room::Playing();
  EXPECT_EQ(Room::View().state, Room::State::Playing);
  Room::Observe("YBCF", "0", Lobby(6));
  EXPECT_EQ(Room::View().state, Room::State::Playing);
  Room::Observe("YBCF", "0", Lobby(7));
  EXPECT_EQ(Room::View().state, Room::State::Ready);
  EXPECT_TRUE(Room::Ready());  // consent before offer
  EXPECT_FALSE(Room::HoldVote(7, "seven"));
  EXPECT_FALSE(Room::TakeAction());
}

TEST_F(OmcTeamLobby, TeamCommandsStayGatedAndCarryTheSeatRevision)
{
  Room::Begin(Room::Join("YBCF"));
  Room::Observe("YBCF", "1", Lobby(3, 3));
  EXPECT_FALSE(Room::View().can_change_team);
  EXPECT_FALSE(Room::SetTeam(1));
  Room::Observe("YBCF", "1", Lobby(3, 3), true);
  EXPECT_FALSE(Room::SetTeamForPort(2, 0));
  EXPECT_FALSE(Room::SetTeam(0));
  EXPECT_TRUE(Room::SetTeam(1));
  EXPECT_FALSE(Room::SetTeam(1));
  const auto own = Room::TakeAction();
  ASSERT_TRUE(own);
  EXPECT_EQ(Parse(own->frame), Parse(R"({"t":"team","revision":3,"team":1})"));
  Room::Refused("team_full");
  EXPECT_EQ(Room::View().text, "That team is full");
  Room::Begin(Room::Create());
  Room::Observe("YBCF", "0", Lobby(5), true);
  EXPECT_FALSE(Room::SetTeam(1));
  EXPECT_FALSE(Room::SetTeamForPort(0, 1));
  EXPECT_TRUE(Room::SetTeamForPort(2, 0));
  const auto guest = Room::TakeAction();
  ASSERT_TRUE(guest);
  EXPECT_EQ(Parse(guest->frame), Parse(R"({"t":"team","revision":5,"team":0,"id":"2"})"));
  Room::Refused("stale_revision");
  EXPECT_EQ(Room::View().text, "The room changed");
  EXPECT_TRUE(Room::SetTeamForPort(3, 0));
  Room::Observe("YBCF", "0", Lobby(6), true);
  EXPECT_FALSE(Room::TakeAction());
  EXPECT_TRUE(Room::Ready());
  EXPECT_FALSE(Room::SetTeamForPort(3, 0));
}

TEST_F(OmcTeamLobby, StaleTeamMovePreservesNamesByIdAndWaitsForTheNewLobby)
{
  Room::Begin(Room::Create());
  Room::Observe("YBCF", "0", Lobby(3), true);
  ASSERT_TRUE(Room::HoldVote(3, "stale"));
  ASSERT_TRUE(Room::SetTeamForPort(1, 1));
  ASSERT_TRUE(Room::TakeAction());
  Room::Refused("stale_revision", Parse(R"({"t":"command-error","action":"team",
    "code":"stale_revision","revision":4,"seats":[{"id":"0","slot":0,"port":0,"team":0},
    {"id":"2","slot":1,"port":1,"team":0},{"id":"1","slot":2,"port":2,"team":1}]})"));
  const auto page = Room::View();
  EXPECT_EQ(page.seats[1].name, "Seat2");
  EXPECT_EQ(page.seats[2].name, "Seat1");
  EXPECT_FALSE(page.seats[2].ready);
  EXPECT_FALSE(page.can_change_team);
  Room::Observe("YBCF", "0", Lobby(3), true);
  EXPECT_FALSE(Room::Ready());
  Room::Observe("YBCF", "0", Lobby(4), true);
  EXPECT_TRUE(Room::Ready());
  EXPECT_FALSE(Room::TakeAction());
}

TEST_F(OmcTeamLobby, OnlyTheHostCanSearchWithOnePresentTeammate)
{
  Room::Begin(Room::Create());
  Room::Observe("YBCF", "0", Lobby(1, 1), true);
  EXPECT_FALSE(Room::FindPair());
  Room::Observe("YBCF", "0", Lobby(2, 2), true);
  EXPECT_TRUE(Room::View().can_find_pair);
  EXPECT_FALSE(Room::AcceptPair());
  ASSERT_TRUE(Room::FindPair());
  EXPECT_FALSE(Room::FindPair());
  ASSERT_TRUE(Room::AcceptPair());
  const auto command = Room::TakeAction();
  ASSERT_TRUE(command);
  EXPECT_FALSE(command->vote);
  EXPECT_EQ(command->frame, R"({"t":"find-pair"})");
  Room::Refused("need_pair");
  EXPECT_FALSE(Room::AcceptPair());
  EXPECT_TRUE(Room::FindPair());
  Room::Observe("YBCF", "0", Lobby(3, 3), true);
  EXPECT_FALSE(Room::AcceptPair());
  EXPECT_FALSE(Room::TakeAction());
  Room::Begin(Room::Join("YBCF"));
  Room::Observe("YBCF", "1", Lobby(2, 2), true);
  EXPECT_FALSE(Room::FindPair());
  EXPECT_TRUE(Room::AcceptPair());
  auto away = Lobby(3, 2);
  away.get("players").get(0).get<picojson::object>()["away"] = Json(true);
  Room::Observe("YBCF", "1", away, true);
  EXPECT_FALSE(Room::AcceptPair());
  auto split = Lobby(4, 2);
  auto& row = split.get("participants").get(1).get<picojson::object>();
  row["slot"] = row["port"] = Json(2.);
  row["team"] = Json(1.);
  Room::Observe("YBCF", "0", split, true);
  EXPECT_FALSE(Room::FindPair());
}

TEST(OmcTeamQueueWire, BothFriendsSignTheExactPairBytesWithTheirOwnSession)
{
  omc_key sessions[2]{};
  for (auto& session : sessions)
    ASSERT_EQ(omc_key_new(&session), 0);
  for (int i : {0, 1})
  {
    const auto partner = Hex(sessions[1 - i].id);
    auto request = Parse(R"({"t":"pair","id":"0123456789abcdef0123456789abcdef"})");
    request.get<picojson::object>()["partner"] = Json(partner);
    const auto proof = PairProof(sessions[i], request);
    ASSERT_TRUE(proof.is<picojson::object>());
    EXPECT_EQ(proof.get("id"), request.get("id"));
    EXPECT_EQ(proof.get("partner"), Json(partner));
    const auto sig = Orca::Net::DecodeInlineKeyframe(proof.get("sig").to_str(), 64);
    ASSERT_TRUE(sig);
    const auto bytes = R"(["omc pair1","0123456789abcdef0123456789abcdef",")" + partner + R"("])";
    EXPECT_EQ(omc_verify(sessions[i].id, "", bytes.data(), bytes.size(), sig->data()), 0);
    EXPECT_NE(omc_verify(sessions[1 - i].id, "", bytes.data(), bytes.size(), sig->data()), 0);
    EXPECT_TRUE(PairProof(sessions[1 - i], request).is<picojson::null>());
    for (const char* key : {"id", "partner", "t"})
    {
      auto broken = request;
      broken.get<picojson::object>()[key] = Json("wrong");
      EXPECT_TRUE(PairProof(sessions[i], broken).is<picojson::null>());
    }
  }
}

TEST_F(OmcTeamLobby, AwayLeaveAndFailureCannotReleaseVotes)
{
  Room::Begin(Room::Create());
  auto partial = Lobby(4);
  partial.get("players").get(3).get<picojson::object>()["away"] = Json(true);
  Room::Observe("YBCF", "0", partial);
  EXPECT_TRUE(Room::View().seats[3].away);
  EXPECT_FALSE(Room::Ready());
  Room::Observe("YBCF", "0", Lobby(5));
  EXPECT_TRUE(Room::HoldVote(5, "held"));
  ASSERT_TRUE(Room::Ready());
  Room::Leave();
  Room::Leave();
  Room::Observe("YBCF", "0", Lobby(6));
  const auto leave = Room::TakeAction();
  ASSERT_TRUE(leave);
  EXPECT_TRUE(leave->leave);
  EXPECT_TRUE(leave->frame.empty());
  EXPECT_FALSE(Room::TakeAction());
  EXPECT_TRUE(Room::HoldVote(5, "retry"));
  EXPECT_EQ(Room::View().state, Room::State::Left);
  Room::Begin(Room::Create());
  Room::Failed("Not ready yet");
  EXPECT_FALSE(Room::Ready());
  EXPECT_EQ(Room::View().text, "Not ready yet");
  Room::Begin({Omc::OnlineMode::Teams, {}});
  EXPECT_FALSE(Room::HoldVote(7, "automatic"));
  EXPECT_FALSE(Room::TakeAction());
}

class OmcTeamQueue : public OmcSignedMesh
{
protected:
  void SetUp() override
  {
    ASSERT_NO_FATAL_FAILURE(OmcSignedMesh::SetUp());
    clock = 1800000000;
    Omc::Digest hash;
    omc_sha256(issuer.id, sizeof(issuer.id), hash.data());
    pin = Json(picojson::object{{"issuerName", Json("test")}, {"issuer", Json(Hex(issuer.id))},
                                {"keyId", Json(Hex(std::span(hash).first(8)))}});
    pool = MeshPool::Queue(pin, POOL);
    ASSERT_TRUE(pool);
    // Stand-in for the four-seat queue. Check() adds room, ids, rev and rosterDigest,
    // signs one ticket over the exact proposal bytes and issues just this seat's pairs.
    decl = Parse(R"({"pool":"omc-1:pplus-2v2","mode":"2v2","k":4,"min":4,"maxLocal":1,)"
                 R"("teams":[0,1,1,0],"matchId":"20000000-0000-4000-8000-000000000000"})");
  }

  enum class Run { Finish, LeavePicking, LeavePlaying, Disconnect, VersionedPeer };
  enum class Format { Queue, FreeForAll, LocalTeams };
  void Play(Run run, Format format = Format::Queue);

  Json pin;
};

// Native online 7073e7d04f, mesh.cpp:268,339-347,429-431. The library sends only outer
// "to" and the service may consume it on delivery. Minor zero is present, not missing.
void CheckNativeLinks(const Admission& admission)
{
  const auto& ids = admission.Ids();
  const auto local = admission.Lineup().LocalPeer();
  ASSERT_EQ(ids.size(), 4u);
  std::vector<Json> sent;
  MeshRoom room(admission, {}, [&](std::string_view text) {
    sent.push_back(Parse(std::string(text)));
    return 0;
  });
  auto welcome = Parse(R"({"t":"welcome","room":{"omc":{"fps":150}}})");
  auto& fields = welcome.get<picojson::object>();
  fields["me"] = Json(ids[local]);
  picojson::array players;
  for (const auto& id : ids)
    players.emplace_back(picojson::object{{"id", Json(id)}});
  fields["players"] = Json(players);
  room.Frame(welcome, {});
  ASSERT_EQ(sent.size(), 3u);
  for (const auto& capability : sent)
  {
    EXPECT_EQ(capability.get("d").get("k"), Json("relay"));
    EXPECT_EQ(capability.get("to"), capability.get("d").get("to"));
  }

  // SHA-256 of the decoded, signed ticket in all four public fixture grants.
  const Json ticket("3b84f550931271293289547449d4c409c90f653137cb66b751c5d10f6b776e85");
  for (u8 i = 0; i < ids.size(); ++i)
  {
    if (i == local)
      continue;
    sent.clear();
    room.Answer(i, {});
    ASSERT_EQ(sent.size(), 1u);
    const auto& outgoing = sent.front();
    const auto& link = outgoing.get("d");
    EXPECT_EQ(outgoing.get("t"), Json("msg"));
    EXPECT_EQ(outgoing.get("to"), Json(ids[i]));
    EXPECT_EQ(link.get("to"), Json(ids[i]));
    EXPECT_EQ(link.get("k"), Json("link"));
    EXPECT_EQ(link.get("v"), Json("no"));
    EXPECT_EQ(link.get("major"), Json(1.));
    EXPECT_EQ(link.get("minor"), Json(double(OMC_WIRE_MINOR_V4)));
    EXPECT_EQ(link.get("ticket"), ticket);

    auto native = Parse(R"({"t":"msg","d":{"k":"relay","v":"1"}})");
    auto& message = native.get<picojson::object>();
    message["from"] = Json(ids[i]);
    if (i % 2)
      message["to"] = Json(ids[local]);
    room.Frame(native, {});
    message["d"] = link;
    message["d"].get<picojson::object>().erase("to");
    room.Frame(native, {});
    room.Frame(native, {});
    ASSERT_FALSE(room.Voided()) << room.Why();
    EXPECT_EQ(sent.size(), 1u);
  }
  ASSERT_TRUE(room.Ready());
  omc_callbacks_v4 callbacks{};
  ASSERT_TRUE(room.Start(&callbacks));
  callbacks.done(callbacks.ctx);
}

TEST(OmcTeamQueueWire, FourRealGrantsBindTheExactOfferAndItsEcho)
{
  const auto pool = MeshPool::Queue(Parse(RandomWire::ISSUER), "omc-1:pplus-2v2");
  ASSERT_TRUE(pool);
  const auto proposal = Parse(RandomWire::PROPOSAL);
  ASSERT_EQ(proposal.get("type"), Json("proposal"));
  ASSERT_EQ(proposal.get("mode"), Json(pool->mode));
  const auto offer = proposal.get("omc1").get("offer").to_str();
  const auto fields = Parse(offer);
  ASSERT_TRUE(pool->MatchesOffer(fields));
  ASSERT_FALSE(MeshPool::QueueMatchId(offer).empty());
  const auto id = proposal.get("id").to_str();
  for (u8 i = 0; i < 4; ++i)
  {
    SCOPED_TRACE(int(i));
    const auto go = Parse(RandomWire::GO[i]);
    ASSERT_EQ(go.get("type"), Json("go"));
    ASSERT_EQ(go.get("slot"), Json(double(i)));
    ASSERT_TRUE(MeshPool::MatchesGo(go, id, offer));
    for (const auto* key : {"matchId", "slot", "proposal"})
    {
      auto changed = go;
      changed.get<picojson::object>().erase(key);
      EXPECT_FALSE(MeshPool::MatchesGo(changed, id, offer));
    }
    const auto proof = Parse(RandomWire::PROOF[i]);
    auto me = std::make_shared<omc_identity>();
    ASSERT_TRUE(PublicProof(proof, me.get()));
    const auto& peer = fields.get("peers").get(i);
    EXPECT_EQ(proof.get("machine"), go.get("slot"));
    EXPECT_EQ(proof.get("player"), peer.get("playerKey"));
    EXPECT_EQ(proof.get("session"), peer.get("session"));
    const auto& grant = go.get("omc1");
    for (const auto& pair : grant.get("pairs").get<picojson::array>())
      EXPECT_EQ(pair.get("peer"), pair.get("machine"));
    std::string why;
    const auto admission = Admission::Verify(*pool, grant, offer, go.get("room").to_str(), false,
                                             peer.get("fingerprint").to_str(), me, 1800000000,
                                             nullptr, nullptr, &why);
    ASSERT_TRUE(admission) << why;
    EXPECT_EQ(admission->Lineup().LocalPeer(), i);
    EXPECT_EQ(admission->Revision(), 1);
    EXPECT_STREQ(admission->Rules().HelloRelease(), "");
    ASSERT_NO_FATAL_FAILURE(CheckNativeLinks(*admission));
    MeshRoom room(*admission, {}, [](std::string_view) {
      ADD_FAILURE() << "a repeated offer or verdict sent a frame";
      return 0;
    });
    room.Frame(Parse(RandomWire::ECHO), {});
    EXPECT_FALSE(room.Voided());
    room.Frame(Parse(i % 2 ? RandomWire::RESULT : RandomWire::VOIDED), {});
    room.Frame(Parse(i % 2 ? RandomWire::VOIDED : RandomWire::RESULT), {});
    EXPECT_EQ(admission->Verdict(), i % 2 ? TeamVerdict::Red : TeamVerdict::Voided);
  }
}

TEST_F(OmcTeamQueue, AppPinsIssuerAndTicketHasNoRoomOrRelease)
{
  picojson::object ticket;
  pool->Request(ticket);
  EXPECT_EQ(Json(ticket), Parse(R"({"players":4,"local_players":1,"queue":"casual",)"
                                R"("mode":"2v2","ranked":false,"lobby":{"version":1,)"
                                R"("minPlayers":4,"maxLocalPlayers":1,)"
                                R"("compatibility":"omc-1:pplus-2v2"}})"));
  EXPECT_STREQ(pool->HelloRelease(), "");
  EXPECT_TRUE(pool->teams.empty());
  EXPECT_FALSE(MeshPool::Queue(pin, "omc-0:pplus"));
  for (const char* field : {"issuerName", "keyId", "issuer"})
  {
    auto bad = pin;
    bad.get<picojson::object>().erase(field);
    EXPECT_FALSE(MeshPool::Queue(bad, POOL));
  }
  pin.get<picojson::object>()["keyId"] = Json(std::string(16, '0'));
  EXPECT_FALSE(MeshPool::Queue(pin, POOL));
}

TEST_F(OmcTeamQueue, SignedGoAssignsRoomAndBalancedTeams)
{
  for (const auto teams : {"[0,1,1,0]", "[0,0,1,1]"})
  {
    decl.get<picojson::object>()["teams"] = Parse(teams);
    for (u8 i = 0; i < 4; ++i)
    {
      auto admitted = Check("0123", "", i, true);
      ASSERT_TRUE(admitted) << refusal;
      EXPECT_EQ(admitted->Room(), "abcdef");
      EXPECT_EQ(admitted->Revision(), 1);
      EXPECT_FALSE(admitted->Lineup().IsFriends());
      EXPECT_FALSE(admitted->Lineup().IsRanked());
      EXPECT_EQ(admitted->Lineup().LocalPeer(), i);
      EXPECT_EQ(admitted->Config().n_pairs, 3);
      ASSERT_EQ(admitted->Rules().teams.size(), 4u);
      for (u8 j = 0; j < 4; ++j)
        EXPECT_EQ(admitted->Lineup().TeamOf(j), admitted->Rules().teams[j]);
    }
  }
  EXPECT_FALSE(Check("0123", "", 0, false));  // private policy
  EXPECT_FALSE(Check("1203", "", 0, true));   // BO requires peer == port
  for (const char* change : {"binding", "release", "pool", "mode", "missing", "signature"})
    EXPECT_FALSE(Check("0123", change, 0, true)) << change;
  decl.get<picojson::object>()["teams"] = Parse("[0,0,0,1]");
  EXPECT_FALSE(Check("0123", "", 0, true));
}

TEST_F(OmcTeamQueue, WelcomeOfferIsOnlyAnEchoEvenAfterRejoining)
{
  EXPECT_FALSE(Check("0123", "rev", 0, true));
  EXPECT_FALSE(Check("0123", "goRevision", 0, true));
  const auto grant = Check("0123", "", 0, true);
  ASSERT_TRUE(grant) << refusal;
  const auto welcome = Parse(R"({"t":"welcome","me":"0","room":{"code":"abcdef","omc":{"fps":150}},)"
                             R"("players":[{"id":"0"},{"id":"1"},{"id":"2"},{"id":"3"}]})");
  const auto encoded = Base64(Bytes(offer.begin(), offer.end()));
  const auto echo = picojson::object{{"t", Json("omc1-offer")}, {"claim", Json(std::string(32, 'a'))},
                                     {"revision", Json(1.)}, {"offer", Json(encoded)}};
  for (bool change_revision : {false, true})
  {
    std::vector<Json> sent;
    MeshRoom::Time now{};
    MeshRoom room(*grant, now, [&](std::string_view text) {
      sent.emplace_back(Parse(std::string(text)));
      return 0;
    });
    for (int connection = 0; connection < 2; ++connection)
    {
      room.Frame(welcome, now);
      ASSERT_FALSE(room.Voided()) << room.Why();
      sent.clear();
      room.Frame(Json(echo), now);
      room.Frame(Json(echo), now);
      EXPECT_TRUE(sent.empty());
      EXPECT_TRUE(room.Pending(1));
      ASSERT_FALSE(room.Voided()) << room.Why();
      now += 1s;
    }

    auto changed = echo;
    if (change_revision)
      changed["revision"] = Json(2.);
    else
    {
      Bytes different(offer.begin(), offer.end());
      different.push_back(' ');  // same JSON value, different signed bytes
      changed["offer"] = Json(Base64(different));
    }
    room.Frame(Json(changed), now);
    EXPECT_TRUE(room.Voided());
    EXPECT_TRUE(room.RoomConflict());
    ASSERT_EQ(sent.size(), 4u);
    EXPECT_EQ(sent.front().get("d").get("k"), Json("failed"));
    EXPECT_EQ(sent.front().get("d").get("v"), Json("update_required"));
    EXPECT_EQ(sent.front().get("d").get("commit_digest"), Json(Hex(grant->Config().commit_digest)));
    for (size_t i = 1; i < sent.size(); ++i)
      EXPECT_EQ(sent[i].get("d").get("k"), Json("void_all"));
    room.Frame(Json(echo), now);
    EXPECT_EQ(sent.size(), 4u);
  }
}

TEST_F(OmcTeamQueue, DisplayNamesFollowAdmittedPeersAcrossPartialAndReorderedLists)
{
  const auto grant = Check("0123", "", 0, true);
  ASSERT_TRUE(grant) << refusal;
  MeshRoom room(*grant, {}, [](std::string_view) { return 0; });
  room.Frame(Parse(R"({"t":"welcome","me":"0","players":[{"id":"3","name":"3"},)"
                   R"({"id":"0","name":"Local"},{"id":"1","name":"Red\nFox"}]})"), {});
  EXPECT_EQ(room.Names()[0], "Local");
  EXPECT_EQ(room.Names()[1], "RedFox");
  EXPECT_TRUE(room.Names()[2].empty());
  EXPECT_TRUE(room.Names()[3].empty());
  room.Frame(Parse(R"({"t":"join","players":[{"id":"2","name":"Blue"},)"
                   R"({"id":"3","name":"Guest"},{"id":"1"},{"id":"0"}]})"), {});
  ASSERT_FALSE(room.Voided()) << room.Why();
  EXPECT_EQ(room.Names()[0], "Local");
  EXPECT_EQ(room.Names()[1], "RedFox");
  EXPECT_EQ(room.Names()[2], "Blue");
  EXPECT_EQ(room.Names()[3], "Guest");
}

TEST_F(OmcTeamQueue, LinkAcceptsLegacyOrBoundVotesButNeverAChangedVote)
{
  const auto grant = Check("0123", "", 0, true);
  ASSERT_TRUE(grant) << refusal;
  const auto ignore = [](std::string_view) { return 0; };
  const auto legacy = Parse(R"({"t":"msg","from":"1","d":{"to":"0","k":"link","v":"yes"}})");
  MeshRoom old(*grant, {}, ignore);
  old.Frame(legacy, {});
  old.Frame(legacy, {});
  EXPECT_FALSE(old.Voided());

  const auto& config = grant->Config();
  Omc::Digest ticket{};
  omc_sha256(config.ticket, config.ticket_len, ticket.data());
  auto bound = legacy;
  auto& d = bound.get("d").get<picojson::object>();
  d["major"] = Json(1.);
  d["minor"] = Json(0.);
  d["ticket"] = Json(Hex(ticket));
  for (const auto* missing : {"major", "minor", "ticket"})
  {
    MeshRoom room(*grant, {}, ignore);
    auto partial = bound;
    partial.get("d").get<picojson::object>().erase(missing);
    room.Frame(partial, {});
    EXPECT_TRUE(room.Voided()) << missing;
  }
  for (const auto& [key, value] : std::vector<std::pair<std::string, Json>>{
           {"major", Json(2.)}, {"major", Json("1")}, {"minor", Json(-1.)},
           {"minor", Json(256.)}, {"minor", Json(0.5)}, {"minor", Json("0")},
           {"ticket", Json(Hex(config.commit_digest))}, {"v", Json("maybe")}})
  {
    MeshRoom room(*grant, {}, ignore);
    auto wrong = bound;
    wrong.get("d").get<picojson::object>()[key] = value;
    room.Frame(wrong, {});
    EXPECT_TRUE(room.Voided()) << key;
  }
  for (const auto* changed : {"minor", "v", "legacy"})
  {
    MeshRoom room(*grant, {}, ignore);
    auto first = bound;
    first.get("d").get<picojson::object>()["minor"] = Json(255.);
    room.Frame(first, {});
    room.Frame(first, {});
    ASSERT_FALSE(room.Voided());
    if (std::string_view(changed) == "legacy")
      room.Frame(legacy, {});
    else
    {
      first.get("d").get<picojson::object>()[changed] =
          std::string_view(changed) == "minor" ? Json(1.) : Json("no");
      room.Frame(first, {});
    }
    EXPECT_TRUE(room.Voided()) << changed;
  }
}

TEST_F(OmcTeamQueue, LegacyBroadcastVoidsOnlyFromAnAdmittedRemotePeer)
{
  const auto grant = Check("0123", "", 0, true);
  ASSERT_TRUE(grant) << refusal;
  MeshRoom room(*grant, {}, [](std::string_view) { return 0; });
  const auto leave = Parse(R"({"t":"msg","from":"1","d":{"k":"void_all","v":"1"}})");
  for (const auto* from : {"0", "unknown"})
  {
    auto other = leave;
    other.get<picojson::object>()["from"] = Json(from);
    room.Frame(other, {});
  }
  auto wrong = leave;
  wrong.get<picojson::object>()["to"] = Json("2");
  room.Frame(wrong, {});
  wrong = leave;
  wrong.get("d").get<picojson::object>()["to"] = Json("3");
  room.Frame(wrong, {});
  EXPECT_FALSE(room.Voided());
  room.Frame(leave, {});
  EXPECT_TRUE(room.Voided());
}

TEST_F(OmcTeamQueue, FailureRequiresTheCurrentOfferAndARemoteSeat)
{
  const auto grant = Check("0123", "", 0, true);
  ASSERT_TRUE(grant) << refusal;
  Omc::Digest commit{};
  std::vector<Json> sent;
  MeshRoom room(*grant, {}, [&](std::string_view text) {
    sent.push_back(Parse(std::string(text)));
    return 0;
  });
  auto failure = Parse(R"({"t":"msg","from":"1","d":{"k":"failed","v":"void_all"}})");
  room.Frame(failure, {});  // absent digest
  auto& d = failure.get("d").get<picojson::object>();
  const auto previous = offer + " ";
  omc_sha256(previous.data(), previous.size(), commit.data());
  d["commit_digest"] = Json(Hex(commit));
  room.Frame(failure, {});  // same JSON value, different signed bytes
  auto companion = failure;
  companion.get("d").get<picojson::object>()["k"] = Json("void_all");
  companion.get("d").get<picojson::object>()["to"] = Json("0");
  room.Frame(companion, {});
  omc_sha256(offer.data(), offer.size(), commit.data());
  d["commit_digest"] = Json(Hex(commit));
  for (const auto* id : {"0", "stranger"})
  {
    auto other = failure;
    other.get<picojson::object>()["from"] = Json(id);
    room.Frame(other, {});
  }
  auto elsewhere = failure;
  elsewhere.get<picojson::object>()["to"] = Json("2");
  room.Frame(elsewhere, {});
  EXPECT_FALSE(room.Voided());
  EXPECT_TRUE(sent.empty());
  room.Frame(failure, {});
  room.Frame(failure, {});
  EXPECT_TRUE(room.Voided());
  EXPECT_NE(room.Why().find("peer 1"), std::string::npos);
  ASSERT_EQ(sent.size(), 4u);
  failure.get<picojson::object>().erase("from");
  EXPECT_EQ(sent.front(), failure);
  for (size_t i = 1; i < sent.size(); ++i)
  {
    EXPECT_EQ(sent[i].get("d").get("k"), Json("void_all"));
    EXPECT_EQ(sent[i].get("d").get("to"), Json(std::to_string(i)));
    EXPECT_EQ(sent[i].get("d").get("commit_digest"), Json(Hex(commit)));
  }
}

Json Decision(int red, int blue)
{
  auto frame = Parse(R"({"t":"match-result","status":"confirmed","room":"abcdef","rev":1,)"
                     R"("matchId":"20000000-0000-4000-8000-000000000000","ratings":null})");
  picojson::array places;
  for (int port : {2, 0, 3, 1})
  {
    const auto position = port == 0 || port == 3 ? red : blue;
    places.emplace_back(picojson::object{{"port", Json(double(port))},
                                         {"placement", Json(double(position))}});
  }
  frame.get<picojson::object>()["places"] = Json(places);
  return frame;
}

constexpr char FFA_POOL[] = "omc-1:pplus-ffa";

void Individual(Json& decl)
{
  auto& fields = decl.get<picojson::object>();
  fields["mode"] = Json("ffa");
  fields["teams"] = Parse("[255,255,255,255]");
  fields["lobby"].get<picojson::object>()["compatibility"] = Json(FFA_POOL);
}

Json IndividualLobby(int revision, int count = 4)
{
  auto lobby = Lobby(revision, count);
  lobby.get<picojson::object>()["lifecycle"] = Json("game");
  for (auto& row : lobby.get("participants").get<picojson::array>())
    row.get<picojson::object>()["team"] = row.get("port");
  return lobby;
}

TEST_F(OmcTeamLobby, FreeForAllHidesTeamsAndRequiresFreshConsentForEveryGame)
{
  Room::Begin({Omc::OnlineMode::RoomFreeForAll, {}});
  for (int n = 1; n <= 4; ++n)
  {
    Room::Observe("YBCF", "0", IndividualLobby(n, n), true, true);
    const auto page = Room::View();
    EXPECT_EQ(page.code, "YBCF");
    EXPECT_EQ(page.seats[0].name, "Seat0");
    EXPECT_FALSE(page.can_change_team);
    for (const auto& seat : page.seats)
      EXPECT_EQ(seat.team, OMC_TEAM_NONE);
    EXPECT_EQ(Room::Ready(), n == 4);
  }
  EXPECT_FALSE(Room::HoldVote(4, "first"));
  Room::Playing();
  Room::Observe("YBCF", "0", IndividualLobby(5, 3), false, true);
  EXPECT_FALSE(Room::Ready());
  Room::Observe("YBCF", "0", IndividualLobby(6), false, true);
  EXPECT_TRUE(Room::HoldVote(6, "next"));
  ASSERT_TRUE(Room::Ready());
  ASSERT_TRUE(Room::TakeAction());
  Room::Leave();
  EXPECT_EQ(Room::View().state, Room::State::Left);
}

TEST_F(OmcTeamRoom, FreeForAllServiceOfferChecksEveryPortAndFingerprint)
{
  Individual(decl);
  auto& fields = decl.get<picojson::object>();
  fields["issuerName"] = Json("rooms.example");
  fields["room"] = Json("omcaaaaa");
  fields["slug"] = Json("sandbox-sumo");
  pool = MeshPool::Queue(decl, FFA_POOL, "ffa");
  ASSERT_TRUE(pool);
  request.clear();
  pool->Request(request);
  request["room"] = Json("YBCF");
  ticket = Parse(R"({"mode":"ffa","room":"omcaaaaa","room_code":"YBCF"})");
  ticket.get<picojson::object>()["omc1"] = decl;
  ASSERT_TRUE(pool->BindRoom(ticket, request, "sandbox-sumo", "1.2.3", std::string(40, 'a')));
  const auto example = Parse(FFA_OFFER);
  auto lobby = IndividualLobby(8);
  lobby.get<picojson::object>()["host"] = Json("a");
  for (int i = 0; i < 4; ++i)
  {
    const Json id(std::string(1, static_cast<char>('a' + i)));
    auto& row = lobby.get("participants").get(i).get<picojson::object>();
    row["id"] = row["connectionId"] = id;
    lobby.get("players").get(i).get<picojson::object>()["id"] = id;
    EXPECT_EQ(example.get("ids").get(i), id);
  }
  for (int i = 0; i < 4; ++i)
  {
    const auto& peer = example.get("peers").get(i);
    const auto roster = DoublesRoster::Read(lobby, *pool, peer.get("player").to_str());
    ASSERT_TRUE(roster);
    request["omc_session"] = peer.get("session");
    request["omc_player"] = peer.get("playerKey");
    request["omc_fingerprint"] = peer.get("fingerprint");
    const auto matches = [&](const Json& v) {
      return roster->Matches(v, *pool, request, "omc-1:pplus-ffa:b0123456789abcdef:t:yg",
                             1798091893 - OFFER_LIFETIME, &refusal);
    };
    EXPECT_TRUE(matches(example)) << refusal;
    auto bad = example;
    bad.get("peers").get(3).get<picojson::object>()["fingerprint"] = Json("wrong");
    EXPECT_FALSE(matches(bad));
    bad = example;
    bad.get<picojson::object>()["release"] = Json("wrong");
    EXPECT_FALSE(matches(bad));
    bad = example;
    bad.get("declaration").get<picojson::object>().erase("codeRoom");
    EXPECT_FALSE(matches(bad));
    bad = example;
    bad.get("rows").get(2).get<picojson::object>()["team"] = Json(2.);
    EXPECT_FALSE(matches(bad));
    pool->menu_room = false;
    EXPECT_FALSE(matches(example));
    pool->menu_room = true;
  }
}

TEST_F(OmcTeamRoom, FreeForAllRequiresPrivateEchoAndIndependentPorts)
{
  for (const char* wrong : {"[0,1,2,3]", "[255,255,255,255]"})
  {
    ticket.get("omc1").get<picojson::object>()["teams"] = Parse(wrong);
    EXPECT_FALSE(Bind());
  }
  Individual(decl);
  EXPECT_FALSE(MeshPool::Queue(decl, POOL, "ffa"));
  EXPECT_FALSE(MeshPool::Queue(decl, FFA_POOL, "2v2"));
  pool = MeshPool::Queue(decl, FFA_POOL, "ffa");
  ASSERT_TRUE(pool);
  request.clear();
  pool->Request(request);
  EXPECT_EQ(request.at("queue"), Json("private"));
  request["create_room"] = Json(true);
  ticket = Parse(R"({"mode":"ffa","room":"abcdef","room_code":"YBCF","create_room":true})");
  ticket.get<picojson::object>()["omc1"] = decl;
  const auto good = ticket;
  for (auto key : {"mode", "room", "room_code", "create_room", "omc1"})
  {
    ticket = good;
    ticket.get<picojson::object>().erase(key);
    EXPECT_FALSE(Bind()) << key;
  }
  for (const char* wrong : {"[0,1,2,3]", "[0,0,1,1]"})
  {
    ticket = good;
    ticket.get("omc1").get<picojson::object>()["teams"] = Parse(wrong);
    EXPECT_FALSE(Bind());
  }
  ticket = good;
  ASSERT_TRUE(Bind());
  const auto match = Check("0123", "");
  ASSERT_TRUE(match) << refusal;
  MeshRoom room(*match, {}, [](std::string_view) { return 0; });
  auto frame = Decision(1, 2);
  auto& f = frame.get<picojson::object>();
  f["rev"] = Json(double(private_revision));
  f["places"] = Parse(R"([{"port":2,"placement":2},{"port":1,"placement":1},)"
                      R"({"port":0,"placement":2},{"port":3,"placement":4}])");
  f["ratings"] = Json(0.);
  room.Frame(frame, {});
  EXPECT_FALSE(match->IndividualPlaces());
  f["ratings"] = Json();
  room.Frame(frame, {});
  ASSERT_TRUE(match->IndividualPlaces());
  EXPECT_EQ(*match->IndividualPlaces(), (std::array<u8, 4>{2, 1, 2, 4}));
}

TEST_F(OmcTeamRoom, FreeForAllServiceVerdictsUseTheOfferRevisionAndSettleOnlyOnce)
{
  // Use the example's routing fields in a locally signed admission.
  const auto example = Parse(FFA_OFFER);
  private_revision = 8;
  ASSERT_EQ(example.get("revision"), Json(double(private_revision)));
  Individual(decl);
  decl.get<picojson::object>()["room"] = example.get("code");
  decl.get<picojson::object>()["matchId"] = example.get("matchId");
  pool = MeshPool::Queue(decl, FFA_POOL, "ffa");
  ASSERT_TRUE(pool);
  request.clear();
  pool->Request(request);
  request["room"] = Json("YBCF");
  ticket = Parse(R"({"mode":"ffa","room":"omcaaaaa","room_code":"YBCF"})");
  ticket.get<picojson::object>()["omc1"] = decl;
  ASSERT_TRUE(Bind());

  const auto result = Parse(
      R"({"t":"match-result","room":"omcaaaaa","rev":8,)"
      R"("matchId":"1db4b5f1-bf5b-4947-81ce-7f28fb1c2840","status":"confirmed",)"
      R"("places":[{"port":0,"placement":2},{"port":1,"placement":1},)"
      R"({"port":2,"placement":2},{"port":3,"placement":4}],"ratings":null})");
  const auto cancelled = Parse(
      R"({"t":"matchVoid","room":"omcaaaaa","rev":8,)"
      R"("matchId":"1db4b5f1-bf5b-4947-81ce-7f28fb1c2840","reason":"drop","reporter":"rooms"})");
  for (const char* reason : {"", "drop", "future_reason"})
  {
    const auto match = Check("0123", "");
    ASSERT_TRUE(match) << refusal;
    ASSERT_EQ(match->Revision(), 8);
    MeshRoom room(*match, {}, [](std::string_view) { return 0; });
    for (auto stale : {result, cancelled})
    {
      stale.get<picojson::object>()["rev"] = Json(1.);
      room.Frame(stale, {});
      EXPECT_EQ(match->Verdict(), TeamVerdict::Pending);
    }
    if (*reason)
    {
      auto frame = cancelled;
      frame.get<picojson::object>()["reason"] = Json(reason);
      room.Frame(frame, {});
      room.Frame(result, {});
      EXPECT_EQ(match->Verdict(), TeamVerdict::Voided);
      EXPECT_FALSE(match->IndividualPlaces());
    }
    else
    {
      room.Frame(result, {});
      room.Frame(cancelled, {});
      ASSERT_TRUE(match->IndividualPlaces());
      EXPECT_EQ(*match->IndividualPlaces(), (std::array<u8, 4>{2, 1, 2, 4}));
    }
  }
  EXPECT_FALSE(Omc::VoidLines("future_reason", 1200, "omcaaaaa", 8));
}

TEST_F(OmcTeamRoom, LateVerdictsSettleOnlyTheirOwnGameAfterAnotherStart)
{
  ASSERT_TRUE(Bind());
  RoomDecisions history;
  private_revision = 7;
  const auto first = Check("0123", "");
  ASSERT_TRUE(first) << refusal;
  history.Track(*first);
  auto decision = Parse(R"({"t":"matchVoid","reason":"drop","rev":7})");
  auto& fields = decision.get<picojson::object>();
  fields["room"] = Json(first->Room());
  fields["matchId"] = Parse(offer).get("matchId");
  private_revision = 8;
  decl.get<picojson::object>()["matchId"] = Json("20000000-0000-4000-8000-000000000008");
  const auto second = Check("0123", "");
  ASSERT_TRUE(second) << refusal;
  history.Track(*second);
  history.Frame(decision);
  history.Frame(decision);
  EXPECT_EQ(first->Verdict(), TeamVerdict::Voided);
  EXPECT_EQ(second->Verdict(), TeamVerdict::Pending);
  fields["rev"] = Json(8.);
  history.Frame(decision);  // Correct revision, previous game's ID.
  EXPECT_EQ(second->Verdict(), TeamVerdict::Pending);
  fields["matchId"] = Parse(offer).get("matchId");
  history.Frame(decision);
  EXPECT_EQ(second->Verdict(), TeamVerdict::Voided);
}

TEST_F(OmcTeamRoom, PrivateVerdictsBelongToThisOfferRevision)
{
  ASSERT_TRUE(Bind());
  private_revision = 3;
  for (bool cancel : {false, true})
  {
    const auto match = Check("0123", "");
    ASSERT_TRUE(match) << refusal;
    ASSERT_EQ(match->Revision(), 3);
    MeshRoom room(*match, {}, [](std::string_view) { return 0; });
    auto frame = cancel ? Parse(R"({"t":"matchVoid","reason":"drop","reporter":"peer2"})") :
                          Decision(1, 2);
    auto& fields = frame.get<picojson::object>();
    fields["room"] = Json(match->Room());
    fields["matchId"] = Parse(offer).get("matchId");
    if (!cancel)
    {
      for (auto& row : fields.at("places").get<picojson::array>())
      {
        const auto port = static_cast<u8>(row.get("port").get<double>());
        row.get<picojson::object>()["placement"] = Json(match->Lineup().TeamOf(port) == 1 ? 2. : 1.);
      }
    }
    for (double other : {1., 2., 4.})
    {
      fields["rev"] = Json(other);
      room.Frame(frame, {});
      EXPECT_EQ(match->Verdict(), TeamVerdict::Pending);
    }
    fields["rev"] = Json(3.);
    room.Frame(frame, {});
    EXPECT_EQ(match->Verdict(), cancel ? TeamVerdict::Voided : TeamVerdict::Red);
  }
}

TEST_F(OmcTeamQueue, VerdictRequiresThisSignedMatchAndPersistsThroughLinger)
{
  const auto cancelled = Parse(R"({"t":"matchVoid","room":"abcdef","rev":1,"reason":"drop",)"
                               R"("matchId":"20000000-0000-4000-8000-000000000000"})");
  const auto send = [](std::string_view) {
    ADD_FAILURE() << "A verdict should not send any frame";
    return 0;
  };
  decl.get<picojson::object>().erase("matchId");
  EXPECT_FALSE(Check("0123", "", 0, true));
  EXPECT_EQ(refusal, "grant: queue offer has no valid matchId");
  EXPECT_TRUE(MeshPool::QueueMatchId(offer).empty());
  EXPECT_TRUE(MeshPool::QueueMatchId(R"({"matchId":"bad"})").empty());

  decl.get<picojson::object>()["matchId"] = cancelled.get("matchId");
  const auto grant = Check("0123", "", 0, true);
  ASSERT_TRUE(grant) << refusal;
  {
    MeshRoom room(*grant, {}, send);
    for (auto field : {"room", "rev", "matchId", "reason"})
    {
      auto other = cancelled;
      other.get<picojson::object>()[field] = std::string_view(field) == "rev" ? Json(2.) : Json();
      room.Frame(other, {});
    }
    EXPECT_EQ(grant->Verdict(), TeamVerdict::Pending);
    room.Frame(cancelled, {});
    room.Frame(cancelled, {});
    room.Frame(Decision(1, 2), {});  // no second decision
    EXPECT_FALSE(room.Voided());     // no transport teardown during the final ACKs
  }
  EXPECT_EQ(grant->Verdict(), TeamVerdict::Voided);
  decl.get<picojson::object>()["matchId"] = Json("20000000-0000-4000-8000-000000000001");
  const auto next = Check("0123", "", 0, true);
  ASSERT_TRUE(next) << refusal;
  MeshRoom room(*next, {}, send);
  room.Frame(cancelled, {});
  room.Frame(Decision(1, 2), {});
  EXPECT_EQ(next->Verdict(), TeamVerdict::Pending);
}

TEST_F(OmcTeamQueue, ConfirmedPlacesFollowTheRosterAndRequireAllFourPorts)
{
  decl.get<picojson::object>()["matchId"] = Decision(1, 2).get("matchId");
  for (TeamVerdict expected : {TeamVerdict::Red, TeamVerdict::Blue, TeamVerdict::Draw})
  {
    const auto grant = Check("0123", "", 3, true);
    ASSERT_TRUE(grant) << refusal;
    MeshRoom room(*grant, {}, [](std::string_view) { return 0; });
    for (const auto field : {"room", "rev", "matchId", "ratings", "status", "places"})
    {
      auto malformed = Decision(1, 2);
      malformed.get<picojson::object>().erase(field);
      room.Frame(malformed, {});
    }
    auto bad = Decision(1, 2);
    bad.get("places").get(0).get<picojson::object>()["port"] = Json(1.);
    room.Frame(bad, {});  // duplicate port
    bad = Decision(1, 2);
    bad.get("places").get(0).get<picojson::object>()["placement"] = Json(1.);
    room.Frame(bad, {});  // different placements for teammates
    room.Frame(Decision(2, 2), {});
    room.Frame(Decision(1, 4), {});
    EXPECT_EQ(grant->Verdict(), TeamVerdict::Pending);
    const auto result = Decision(expected == TeamVerdict::Blue ? 3 : 1,
                                 expected == TeamVerdict::Red ? 2 : 1);
    room.Frame(result, {});
    room.Frame(result, {});
    room.Frame(Decision(2, 1), {});
    EXPECT_EQ(grant->Verdict(), expected);
  }
}

// Four real v4 sessions. The only stand-ins are the broker, the delivery queues,
// the clock and the game's snapshots. No sleep or network access.
struct Machine
{
  std::span<Machine> group;
  u8 index = 0;
  bool connected = false, started = false, offline = false;
  u32 next = OMC_BPP0_START_FRAME;
  int submissions = 0, refusals = 0;
  Bytes receipt;
  std::vector<std::string> voids;
  std::deque<Bytes> packets;
  std::shared_ptr<MeshMatch> match;
  std::unique_ptr<Omc::MeshSession> session;

  omc_callbacks_v4 Link()
  {
    omc_callbacks_v4 io{};
    io.struct_size = sizeof io;
    io.ctx = this;
    io.send = [](void* ctx, u8 peer, const void* data, size_t len) {
      auto& sender = *static_cast<Machine*>(ctx);
      if (!sender.offline && peer < sender.group.size() && !sender.group[peer].offline)
      {
        auto* p = static_cast<const u8*>(data);
        sender.group[peer].packets.emplace_back(p, p + len);
      }
    };
    io.read = [](void* ctx, u8* from, u8* path, void* data, size_t cap) -> size_t {
      auto& inbox = static_cast<Machine*>(ctx)->packets;
      if (inbox.empty() || inbox.front().size() > cap)
        return 0;
      auto packet = std::move(inbox.front());
      inbox.pop_front();
      *from = packet[24];
      *path = OMC_PATH_DIRECT;
      std::memcpy(data, packet.data(), packet.size());
      return packet.size();
    };
    return io;
  }
};

void OmcTeamQueue::Play(Run run, Format format)
{
  using namespace Omc;
  const bool ffa = format == Format::FreeForAll;
  const bool local = format == Format::LocalTeams;
  if (local)
  {
    decl = pin;
    decl.get<picojson::object>()["caps"] = Parse(R"(["omc1:0"])");
    decl.get<picojson::object>()["teams"] = Parse("[0,0,1,1]");
    ASSERT_NO_FATAL_FAILURE(Doubles());
    deadline = clock + OFFER_LIFETIME;
    decl.get<picojson::object>()["local_players"] = Json(2.);
    decl.get("lobby").get<picojson::object>()["maxLocalPlayers"] = Json(2.);
    pool = MeshPool::Queue(pin, POOL);
    ASSERT_TRUE(pool);
    pool->local_players = pool->max_local = 2;
    picojson::object request;
    pool->Request(request);
    request["queue"] = Json("private");
    request["room"] = Json("FAKE");
    request["omc_player"] = Json(Hex(players[0].id));
    request["omc_player_2"] = Json(Hex(players[1].id));
    auto ticket = Parse(R"({"mode":"2v2","room":"abcdef","room_code":"FAKE","local_players":2})");
    ticket.get<picojson::object>()["omc1"] = decl;
    ASSERT_TRUE(pool->BindRoom(ticket, request, "pplus", "1.2.3", std::string(40, 'a')));
  }
  if (ffa)
  {
    decl = pin;
    decl.get<picojson::object>()["caps"] = Parse(R"(["omc1:0"])");
    decl.get<picojson::object>()["teams"] = Parse("[0,0,1,1]");
    ASSERT_NO_FATAL_FAILURE(Doubles());
    Individual(decl);
    pool = MeshPool::Queue(pin, FFA_POOL, "ffa");
    ASSERT_TRUE(pool);
    picojson::object request;
    pool->Request(request);
    request["room"] = Json("YBCF");
    auto ticket = Parse(R"({"mode":"ffa","room":"abcdef","room_code":"YBCF"})");
    ticket.get<picojson::object>()["omc1"] = decl;
    ASSERT_TRUE(pool->BindRoom(ticket, request, "pplus", "1.2.3", std::string(40, 'a')));
    deadline = clock + OFFER_LIFETIME;
  }
  std::array<Machine, 4> storage;
  auto machines = std::span{storage}.first(local ? 2 : 4);
  constexpr u32 first = OMC_BPP0_START_FRAME, last = first + OMC_BPP0_EVERY;
  constexpr u64 tick = 16683;
  std::string accepted;
  for (u8 i = 0; i < machines.size(); ++i)
  {
    auto& m = machines[i];
    m.group = machines;
    m.index = i;
    std::optional<DoublesRoster> live;
    if (local)
    {
      live = DoublesRoster::Read(TwoLocalLobby(), *pool, std::to_string(i));
      ASSERT_TRUE(live);
    }
    const auto grant = local ? Check("0011", "", i, false, &*live) : Check("0123", "", i, !ffa);
    ASSERT_TRUE(grant) << refusal;
    if (!i)
      accepted = offer;
    ASSERT_TRUE(offer == accepted);
    if (local)
    {
      const auto fields = Parse(offer);
      ASSERT_TRUE(live->Matches(fields, *pool, mint_payload, fields.get("compatibility").to_str(),
                                clock, &refusal)) << refusal;
      EXPECT_TRUE(grant->Lineup().IsFriends());
      EXPECT_FALSE(grant->Lineup().IsRanked());
      ASSERT_EQ(std::ranges::distance(grant->Lineup().LocalSeats()), 2);
    }
    const auto& config = grant->Config();
    EXPECT_STREQ(config.engine_release, "");
    const std::string id(32, 'a');
    const auto proof = DoublesIdentity(*config.me, id, Hex(config.fingerprint), clock,
                                       &refusal, pool->mode, local ? 2 : 1);
    ASSERT_TRUE(proof.is<picojson::object>()) << refusal;
    const auto accept = Parse(QueueRules::Accept(id, proof.serialize()));
    ASSERT_EQ(accept.get("identity").get("mode"), Json(pool->mode));
    ASSERT_EQ(accept.get("identity").get("session"), Json(Base64(config.me->session.id)));
    auto results = [&m, rev = grant->Revision()](const Peers& peers) {
      return LiveResults(peers, "abcdef", rev, [&m](ResultBytes bytes) {
        ++m.submissions;
        m.receipt.assign(bytes.begin(), bytes.end());
      }, [&m](std::string_view line) { m.voids.emplace_back(line); });
    };
    m.match = std::make_shared<MeshMatch>(grant);
    if (i == 1 && !local)
    {
      // The independent peer either omits the release, or insists on its own.
      auto c = config;
      c.engine_release = run == Run::VersionedPeer ? "other" : nullptr;
      c.build = "kit";
      c.frame_us = tick;
      c.first_frame = first;
      c.hash_every = OMC_BPP0_EVERY;
      c.delay = 1;
      c.max_prediction = 7;
      const MeshDeclaration own{pool->mode, c.engine_release ? c.engine_release : "", 4, 4, 1, 1};
      m.session = MeshSession::Open(c, m.Link(), own, results, grant->VoucherKeys());
    }
    else
    {
      m.match->callbacks = m.Link();
      m.session = m.match->Open(results(grant->Lineup()), {}, clock, tick, 7, 1);
    }
    ASSERT_TRUE(m.session);
  }

  const auto snapshot = [ffa, local](u32 frame) {
    MatchState state;
    state.count = 4;
    state.base.game_frame = frame;
    for (u8 port = 0; port < 4; ++port)
    {
      auto& f = state.Fighter(port);
      f.found = 1;
      f.instance = port;
      f.stocks = frame == last && (port == 1 || port == 2) ? 0 : 4;
      if (local && frame == last)
        f.stocks = port < 2 ? 4 : 0;
      if (ffa && frame == last)
        f.stocks = std::array<u32, 4>{2, 4, 2, 0}[port];
    }
    return state;
  };
  bool departed = false;
  for (u64 now = 1; now < 15'000'000; now += tick)
  {
    if (!departed &&
        ((run == Run::LeavePicking && std::ranges::all_of(machines, &Machine::connected)) ||
         ((run == Run::LeavePlaying || run == Run::Disconnect) &&
          std::ranges::all_of(machines, [](const Machine& m) { return m.next > first + 3; }))))
    {
      departed = true;
      if (run == Run::Disconnect)
        machines.back().offline = true;
      else
        machines.back().session->Leave(now);
    }
    for (auto& m : machines)
    {
      auto& session = *m.session;
      auto* handle = session.Handle();
      if (m.started && m.next <= last && m.voids.empty())
      {
        for (const auto& row : session.Lineup().LocalSeats())
        {
          std::array<u8, OMC_BPP0_PAD_BYTES> pad{};
          if (local)
            pad[0] = row.port + 1;
          ASSERT_EQ(omc_add_input_v4(handle, row.port, pad.data(), pad.size()), 0);
        }
      }
      for (const auto& e : session.Update(now))
      {
        switch (e.type)
        {
        case OMC_CONNECTED:
          m.connected = true;
          if (run != Run::LeavePicking || m.index != 3)
          {
            auto picks = Omc::Test::Proposal(session.Lineup(), m.index);
            if (local)
              for (auto& [port, pick] : picks)
                pick.layout = DEFAULT_LAYOUT;
            ASSERT_TRUE(session.Propose(picks));
          }
          break;
        case OMC_SETUP:
          if (m.index)
          {
            ASSERT_EQ(omc_accept_v4(handle), 0);
            break;
          }
          else
          {
            const auto loaded = Omc::Test::Loaded(session.Setup());
            ASSERT_EQ(omc_barrier_v4(handle, loaded.data(), loaded.size()), 0);
          }
          [[fallthrough]];
        case OMC_BARRIER:
          ASSERT_EQ(omc_ready_v4(handle, snapshot(first - 1).Hash()), 0);
          break;
        case OMC_START:
          m.started = true;
          break;
        case OMC_LOAD:
          m.next = e.frame;
          break;
        case OMC_ADVANCE:
        {
          ASSERT_EQ(e.frame, m.next++);
          if (local && e.frame == last)
          {
            ASSERT_EQ(e.len, 4 * OMC_BPP0_PAD_BYTES);
            for (u8 port = 0; port < 4; ++port)
              EXPECT_EQ(e.data[port * OMC_BPP0_PAD_BYTES], port + 1);
          }
          const auto state = snapshot(e.frame);
          if (e.frame % OMC_BPP0_EVERY == 0)
            ASSERT_EQ(omc_add_hash_v4(handle, e.frame, state.Hash()), 0);
          omc_frame_done_v4(handle, e.frame);
          if (e.frame == last)
            ASSERT_TRUE(session.Finish(state, last, false));
          break;
        }
        case OMC_REJECTED:
          ++m.refusals;
          if (m.index == 1)
            EXPECT_EQ(e.admission_error, OMC_ADMIT_RELEASE);
          break;
        case OMC_DESYNC:
          FAIL() << "desync at " << e.frame;
        }
      }
      omc_take_pacing_us_at_v4(handle, now);
    }
    if (std::ranges::all_of(machines, [](const Machine& m) {
          return m.submissions || !m.voids.empty();
        }))
      break;
  }
  for (const auto& m : machines)
  {
    SCOPED_TRACE(int(m.index));
    EXPECT_EQ(m.started, run != Run::LeavePicking && run != Run::VersionedPeer);
    EXPECT_EQ(m.connected, run != Run::VersionedPeer);
    EXPECT_EQ(m.refusals, run == Run::VersionedPeer ? 1 : 0);
    if (run == Run::Finish)
    {
      ASSERT_EQ(m.submissions, 1);
      ASSERT_TRUE(m.voids.empty());
      EXPECT_TRUE(m.receipt == machines.front().receipt);
      const auto* result = m.session->Results().Verified();
      ASSERT_NE(result, nullptr);
      if (local)
      {
        ASSERT_EQ(result->roster.n_peers, 2);
        ASSERT_EQ(result->result.n_ports, 4);
        for (u8 i = 0; i < 2; ++i)
          EXPECT_TRUE(std::ranges::equal(result->signers[i].session_key, sessions[i].id));
        for (u8 port = 0; port < 4; ++port)
        {
          const auto& owner = result->result.ports[port].owner;
          EXPECT_EQ(owner.peer_id, port / 2);
          EXPECT_EQ(owner.local_seat, port % 2);
          EXPECT_EQ(owner.team_id, port / 2);
          EXPECT_TRUE(std::ranges::equal(result->players[port], players[port].id));
        }
      }
      // A leave during the last ACKs cannot replace a complete receipt with a void.
      m.session->Leave(16'000'000);
      EXPECT_EQ(m.session->Results().Verified(), result);
      EXPECT_EQ(m.submissions, 1);
      EXPECT_TRUE(m.voids.empty());
      EXPECT_EQ(result->result.final_frame, last);
      for (u8 i = 0; i < 4; ++i)
      {
        const u8 place = local ? (i < 2 ? 1 : 2) :
                         ffa ? std::array<u8, 4>{2, 1, 2, 4}[i] : (i == 0 || i == 3 ? 1 : 2);
        EXPECT_EQ(result->result.ports[i].placement, place);
        if (ffa)
          EXPECT_EQ(result->result.ports[i].owner.team_id, OMC_TEAM_NONE);
      }
    }
    else
    {
      EXPECT_TRUE(departed || run == Run::VersionedPeer);
      EXPECT_EQ(m.submissions, 0);
      ASSERT_EQ(m.voids.size(), 1u);
      EXPECT_NE(m.voids.front().find("matchVoid"), std::string::npos);
      EXPECT_EQ(m.session->Results().Verified(), nullptr);
    }
  }
}

TEST_F(OmcTeamQueue, TwoComputersPlayFourPortsAndSignOnePrivateResult)
{
  Play(Run::Finish, Format::LocalTeams);
}

TEST_F(OmcTeamQueue, LosingOneComputerVoidsBothLocalTeammates)
{
  Play(Run::Disconnect, Format::LocalTeams);
}

TEST_F(OmcTeamQueue, FreeForAllFourSignersAgreeOnATieAndFourthPlace)
{
  Play(Run::Finish, Format::FreeForAll);
}

TEST_F(OmcTeamQueue, FreeForAllDropVoidsAllFourWithoutAReceipt)
{
  Play(Run::Disconnect, Format::FreeForAll);
}

TEST_F(OmcTeamQueue, FourSessionsFinishWithAnUnversionedPeer)
{
  Play(Run::Finish);
}

TEST_F(OmcTeamQueue, VersionedPeerRefusesBeforeFighterSelect)
{
  Play(Run::VersionedPeer);
}

TEST_F(OmcTeamQueue, LeaveDuringPicksVoidsAllFour)
{
  Play(Run::LeavePicking);
}

TEST_F(OmcTeamQueue, LeaveDuringPlayVoidsAllFour)
{
  Play(Run::LeavePlaying);
}

TEST_F(OmcTeamQueue, BrokenConnectionDuringPlayVoidsAllFour)
{
  Play(Run::Disconnect);
}
}  // namespace
}  // namespace OmcMeshTests
