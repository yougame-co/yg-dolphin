// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/TeamRoom.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <memory>
#include <utility>

#include "Core/Omc/MatchState.h"
#include "Core/Omc/QueueRules.h"
#include "Core/Omc/TeamPads.h"
#include "MeshFixture.h"
#include "TeamFixture.h"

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
                 R"("teams":[0,1,1,0]})");
  }

  enum class Run { Finish, LeavePicking, LeavePlaying, Disconnect, VersionedPeer };
  void Play(Run run);

  Json pin;
};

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
    ASSERT_EQ(sent.size(), 3u);
    for (const auto& frame : sent)
      EXPECT_EQ(frame.get("d").get("k"), Json("void_all"));
    room.Frame(Json(echo), now);
    EXPECT_EQ(sent.size(), 3u);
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

TEST_F(OmcTeamQueue, VerdictRequiresThisSignedMatchAndPersistsThroughLinger)
{
  const auto cancelled = Parse(R"({"t":"matchVoid","room":"abcdef","rev":1,"reason":"drop",)"
                               R"("matchId":"20000000-0000-4000-8000-000000000000"})");
  const auto send = [](std::string_view) {
    ADD_FAILURE() << "A verdict should not send any frame";
    return 0;
  };
  const auto older = Check("0123", "", 0, true);
  ASSERT_TRUE(older) << refusal;
  MeshRoom legacy(*older, {}, send);
  legacy.Frame(cancelled, {});
  EXPECT_EQ(older->Verdict(), TeamVerdict::Pending);  // no matchId in that offer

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
  Machine* group = nullptr;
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
      if (!sender.offline && peer < 4 && !sender.group[peer].offline)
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

void OmcTeamQueue::Play(Run run)
{
  using namespace Omc;
  std::array<Machine, 4> machines;
  constexpr u32 first = OMC_BPP0_START_FRAME, last = first + OMC_BPP0_EVERY;
  constexpr u64 tick = 16683;
  std::string accepted;
  for (u8 i = 0; i < 4; ++i)
  {
    auto& m = machines[i];
    m.group = machines.data();
    m.index = i;
    const auto grant = Check("0123", "", i, true);
    ASSERT_TRUE(grant) << refusal;
    if (!i)
      accepted = offer;
    ASSERT_EQ(offer, accepted);
    const auto& config = grant->Config();
    EXPECT_STREQ(config.engine_release, "");
    const std::string id(32, 'a');
    const auto proof = DoublesIdentity(*config.me, id, Hex(config.fingerprint), clock,
                                       &refusal, pool->mode);
    ASSERT_TRUE(proof.is<picojson::object>()) << refusal;
    const auto accept = Parse(QueueRules::Accept(id, proof.serialize()));
    ASSERT_EQ(accept.get("identity").get("mode"), Json("2v2"));
    ASSERT_EQ(accept.get("identity").get("session"), Json(Base64(config.me->session.id)));
    auto results = [&m](const Peers& peers) {
      return LiveResults(peers, "abcdef", 1, [&m](ResultBytes bytes) {
        ++m.submissions;
        m.receipt.assign(bytes.begin(), bytes.end());
      }, [&m](std::string_view line) { m.voids.emplace_back(line); });
    };
    m.match = std::make_shared<MeshMatch>(grant);
    if (i == 1)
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
      const MeshDeclaration own{"2v2", c.engine_release ? c.engine_release : "", 4, 4, 1, 1};
      m.session = MeshSession::Open(c, m.Link(), own, results, grant->VoucherKeys());
    }
    else
    {
      m.match->callbacks = m.Link();
      m.session = m.match->Open(results(grant->Lineup()), {}, clock, tick, 7, 1);
    }
    ASSERT_TRUE(m.session);
  }

  const auto snapshot = [](u32 frame) {
    MatchState state;
    state.count = 4;
    state.base.game_frame = frame;
    for (u8 port = 0; port < 4; ++port)
    {
      auto& f = state.Fighter(port);
      f.found = 1;
      f.instance = port;
      f.stocks = frame == last && (port == 1 || port == 2) ? 0 : 4;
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
        machines[3].offline = true;
      else
        machines[3].session->Leave(now);
    }
    for (auto& m : machines)
    {
      auto& session = *m.session;
      auto* handle = session.Handle();
      if (m.started && m.next <= last && m.voids.empty())
      {
        std::array<u8, OMC_BPP0_PAD_BYTES> pad{};
        ASSERT_EQ(omc_add_input_v4(handle, m.index, pad.data(), pad.size()), 0);
      }
      for (const auto& e : session.Update(now))
      {
        switch (e.type)
        {
        case OMC_CONNECTED:
          m.connected = true;
          if (run != Run::LeavePicking || m.index != 3)
            ASSERT_TRUE(session.Propose(Omc::Test::Proposal(session.Lineup(), m.index)));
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
      EXPECT_EQ(m.receipt, machines.front().receipt);
      const auto* result = m.session->Results().Verified();
      ASSERT_NE(result, nullptr);
      EXPECT_EQ(result->result.final_frame, last);
      for (u8 i = 0; i < 4; ++i)
        EXPECT_EQ(result->result.ports[i].placement, i == 0 || i == 3 ? 1 : 2);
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
