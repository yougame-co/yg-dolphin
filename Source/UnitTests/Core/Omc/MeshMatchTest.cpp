// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/MeshMatch.h"

#include <chrono>
#include <deque>
#include <optional>
#include <thread>
#include <utility>

#include <fmt/format.h>

#include "Core/Omc/OMC0/udp.h"
#include "Core/Orca/Mod.h"
#include "MeshFixture.h"
#include "TeamFixture.h"

namespace OmcMeshTests
{
// A real session constructor takes the link even if it rejects admission.
void GiveLink(MeshMatch& match, int* released)
{
  auto& link = match.callbacks;
  link.struct_size = sizeof link;
  link.ctx = released;
  link.done = [](void* ctx) { ++*static_cast<int*>(ctx); };
  link.read = [](void*, u8*, u8*, void*, size_t) -> size_t { return 0; };
  link.send = [](void*, u8, const void*, size_t) {};
}

TEST_F(OmcSignedMesh, OnlyTheSignedLineupAndTicketCanFreeze)
{
  for (const std::string owners : {"0123", "0112", "0011"})
  {
    const auto n = *std::max_element(owners.begin(), owners.end()) - '0' + 1;
    for (uint8_t local = 0; local < n; ++local)
    {
      const auto grant = Check(owners, "", local);
      ASSERT_TRUE(grant);
      int released = 0;
      MeshMatch match(grant);
      GiveLink(match, &released);
      auto live = [&] { return Omc::LiveResults(grant->Lineup(), "abcdef", 7, {}, {}); };
      auto session = match.Open(live(), {}, 100, 16683, 7, 1);
      ASSERT_TRUE(session);
      EXPECT_FALSE(match.Open(live(), {}, 100, 16683, 7, 1));
      EXPECT_EQ(session->Lineup().LocalPeer(), local);
      EXPECT_TRUE(std::ranges::equal(session->Status().roster_hash, grant->RosterDigest()));
      EXPECT_EQ(match.callbacks.ctx, nullptr);
      EXPECT_EQ(released, 0);
      session.reset();
      EXPECT_EQ(released, 1);
    }
  }
}

TEST_F(OmcSignedMesh, DepartureNamesOnlyOneUnambiguousGamePort)
{
  const auto grant = Check("0123", "");
  ASSERT_TRUE(grant);
  MeshMatch match(grant);
  const auto unknown = match.DropMessage();
  for (const auto* rows : {R"([{"id":"0"},{"id":"1"}])",
                           R"([{"id":"1"},{"id":"2"},{"id":"3"}])",
                           R"([{"id":"0"},{"id":"1"},{"id":"1"}])",
                           R"([{"id":"0"},{"id":"1"},{"id":"stranger"}])",
                           R"([{"id":"0"},{"id":"1"},null])"})
  {
    match.NoteDeparture(Parse(rows));
    EXPECT_EQ(match.DropMessage(), unknown);
  }
  match.NoteDeparture(Parse(R"([{"id":"3"},{"id":"0"},{"id":"1"}])"));
  EXPECT_EQ(match.DropMessage(), "P3 left. This match doesn't count.");

  // Peer 1 has two controllers. Peer 2 plays on P4, not on P3.
  const auto shared = Check("0112", "");
  ASSERT_TRUE(shared);
  MeshMatch multi(shared);
  multi.NoteDeparture(Parse(R"([{"id":"0"},{"id":"2"}])"));
  EXPECT_EQ(multi.DropMessage(), unknown);
  multi.NoteDeparture(Parse(R"([{"id":"0"},{"id":"1"}])"));
  EXPECT_EQ(multi.DropMessage(), "P4 left. This match doesn't count.");
}

TEST_F(OmcSignedMesh, RefuseEveryOwnerAndSubstitutedRoster)
{
  for (uint8_t local : {0, 1})
    EXPECT_FALSE(Check("0111", "", local));
  const auto good = Check("0112", "");
  ASSERT_TRUE(good);
  auto c = good->Config();
  c.roster = Check("0122", "")->Config().roster;
  c.frame_us = 16683;
  c.hash_every = 30;
  int released = 0;
  MeshMatch match(good);
  GiveLink(match, &released);
  EXPECT_FALSE(Omc::MeshSession::Open(c, std::exchange(match.callbacks, {}),
      {"teams", "r1", 4, 3, 2, 1}, [](const Omc::Peers& peers) {
        ADD_FAILURE();
        return Omc::LiveResults(peers, "abcdef", 7, {}, {});
      }));
  EXPECT_EQ(released, 1);
}

TEST_F(OmcSignedMesh, SignedButUnsupportedModeVoidsAtTeamSetup)
{
  decl.get<picojson::object>()["mode"] = Json("other");
  pool = MeshPool::Read(decl, "omc-1:pplus");
  ASSERT_TRUE(pool);
  for (uint8_t local = 0; local < 4; ++local)
  {
    const auto grant = Check("0123", "", local);
    ASSERT_TRUE(grant);
    int released = 0;
    MeshMatch match(grant);
    GiveLink(match, &released);
    std::vector<std::string> signals;
    EXPECT_FALSE(match.Open(Omc::LiveResults(grant->Lineup(), "abcdef", 7, {},
        [&](auto lines) { signals.emplace_back(lines); }), {}, 100, 16683, 7, 1));
    EXPECT_TRUE(match.void_all);
    EXPECT_EQ(released, 1);
    ASSERT_EQ(signals.size(), 1u);
    EXPECT_EQ(signals.front(), *Omc::VoidLines("admission", 0, "abcdef", 7));
  }
}

TEST_F(OmcSignedMesh, LocalCancelFinishesBeforeFinderLeave)
{
  const auto grant = Check("0123", "");
  ASSERT_TRUE(grant);
  int released = 0;
  MeshMatch match(grant);
  GiveLink(match, &released);
  std::vector<std::string> signals;
  auto session = match.Open(Omc::LiveResults(grant->Lineup(), "abcdef", 7, {},
      [&](auto lines) {
        EXPECT_EQ(released, 0);
        signals.emplace_back(lines);
      }), {}, 100, 16683, 7, 1);
  ASSERT_TRUE(session);
  session->Leave(1);
  match.void_all = true;
  session->Leave(2);
  session.reset();
  ASSERT_EQ(signals.size(), 1u);
  EXPECT_EQ(released, 1);
}

TEST_F(OmcSignedMesh, PairLossAndFinderCloseSignalOnce)
{
  const auto grant = Check("0123", "");
  ASSERT_TRUE(grant);
  for (bool before_open : {false, true})
  {
    int released = 0;
    MeshMatch match(grant);
    GiveLink(match, &released);
    match.void_all = before_open;
    std::vector<std::string> signals;
    auto session = match.Open(Omc::LiveResults(grant->Lineup(), "abcdef", 7, {},
        [&](auto lines) { signals.emplace_back(lines); }), {}, 100, 16683, 7, 1);
    ASSERT_EQ(bool(session), !before_open);
    if (session)
    {
      match.void_all = true;
      session->Leave(1);
      session->Leave(2);
    }
    ASSERT_EQ(signals.size(), 1u);
    EXPECT_NE(signals.front().find("matchVoid"), std::string::npos);
  }
}

TEST_F(OmcSignedMesh, PrivateMintAndRefreshMustMatchSignedAttempt)
{
  Private("1.2.3", std::string(40, 'a'));
  auto grant = Check("0123", "");
  ASSERT_TRUE(grant);
  const auto& me = *grant->Config().me;
  auto mint = mint_payload;
  pool->Request(mint);
  ASSERT_EQ(mint, mint_payload);
  ASSERT_TRUE(pool->MatchesLaunch(mint, me));
  for (const auto& [key, value] : mint)
  {
    auto refresh = mint;
    refresh.erase(key);
    EXPECT_FALSE(pool->MatchesLaunch(refresh, me)) << key;
    refresh[key] = Json("changed");
    EXPECT_FALSE(pool->MatchesLaunch(refresh, me)) << key;
  }
  for (const auto field : {"slug", "queue", "room", "orca_branch", "mode", "k", "min",
                           "maxLocal", "release", "pool", "revision", "teams", "binding"})
    EXPECT_FALSE(Check("0123", field)) << field;
  EXPECT_FALSE(Check("0112", "", 0));
}

// OMC1 HELLO field 10, the engine release, is the pool's declared one exactly, and absent when the
// pool declares none or the seats come from a private launch: never this build's own version
// (MeshMatch::Open). libomc's check is exact (session_v4.inc, hello1): a seat with a release admits
// only that field 10, byte for byte, and a seat without one only a HELLO without field 10. So what
// a kit seat (its own release, none for the kit forks today) makes of the Orca seats says what they
// sent.
class OmcHelloRelease : public OmcSignedMesh
{
protected:
  struct HelloSeat
  {
    bool kit = false;
    const char* release = nullptr;  // a kit's own engine release; null: none
    bool connected = false;
    // The seat's end, if it ended: OMC_REJECTED or OMC_VOID_ALL_V4, and its admission error.
    std::optional<std::pair<u32, u8>> ended;
  };

  // Four seats of one attempt ("0123", OmcSignedMesh's signed grants) on in-memory links, until
  // each connected or ended. The pool's declaration states `declared` as its release (null: no
  // "release"). An Orca seat opens as the CPU does (MeshMatch::Open), a kit seat with its own.
  void Meet(const char* declared, std::array<HelloSeat, 4>& seats)
  {
    auto& d = decl.get<picojson::object>();
    if (declared)
      d["release"] = Json(declared);
    else
      d.erase("release");
    pool = MeshPool::Read(decl, "omc-1:pplus");
    ASSERT_TRUE(pool);
    ASSERT_NO_FATAL_FAILURE(Connect(seats, true));
  }

  // The same four in a friend's hosted 2v2 room: a launch and offer with version and commit.
  void MeetInFriendRoom(std::array<HelloSeat, 4>& seats)
  {
    ASSERT_NO_FATAL_FAILURE(Doubles());
    ASSERT_EQ(pool->release, LAUNCH_RELEASE);
    ASSERT_NO_FATAL_FAILURE(Connect(seats, false));
  }

  // Seat 1 refused on the release, and nobody connected.
  static void ExpectRefused(const std::array<HelloSeat, 4>& seats)
  {
    for (u8 i = 0; i < 4; ++i)
    {
      SCOPED_TRACE(fmt::format("seat {}", i));
      EXPECT_FALSE(seats[i].connected);
      ASSERT_TRUE(seats[i].ended.has_value());
      EXPECT_EQ(seats[i].ended->first, u32(OMC_REJECTED));
      const int error = seats[i].ended->second;
      if (i == 1)
        EXPECT_EQ(error, int(OMC_ADMIT_RELEASE));
      else
        EXPECT_TRUE(error == OMC_ADMIT_RELEASE || error == OMC_ADMIT_VERSION) << error;
    }
  }

  static constexpr const char LAUNCH_RELEASE[] = "1.2.3";  // MeshFixture's Doubles

private:
  void Connect(std::array<HelloSeat, 4>& seats, bool queue)
  {
    clock = std::time(nullptr);
    for (auto& inbox : m_inboxes)
      inbox.clear();
    std::array<std::shared_ptr<const Admission>, 4> grants;
    std::array<std::shared_ptr<MeshMatch>, 4> matches;
    std::array<std::unique_ptr<Omc::MeshSession>, 4> opened;
    for (u8 i = 0; i < 4; ++i)
    {
      SCOPED_TRACE(fmt::format("seat {}", i));
      const auto& grant = grants[i] = Check("0123", "", i, queue);
      ASSERT_TRUE(grant) << refusal;
      const auto results = [](const Omc::Peers& peers) {
        return Omc::LiveResults(peers, "abcdef", 7, [](Omc::ResultBytes) {},
                                [](std::string_view) {});
      };
      if (!seats[i].kit)
      {
        matches[i] = std::make_shared<MeshMatch>(grant, false);
        matches[i]->callbacks = Link(i);
        opened[i] = matches[i]->Open(results(grant->Lineup()), {}, clock, 16683, 7, 1);
      }
      else
      {
        auto c = grant->Config();
        c.engine_release = seats[i].release;
        c.build = "kit";
        c.frame_us = 16683;
        c.first_frame = OMC_BPP0_START_FRAME;
        c.hash_every = OMC_BPP0_EVERY;
        c.delay = 1;
        c.max_prediction = 7;
        c.unix_time = clock;
        const auto& rules = grant->Rules();
        const Omc::MeshDeclaration own{rules.mode, seats[i].release ? seats[i].release : "",
                                       rules.k, rules.min, rules.max_local, rules.local_players};
        opened[i] = Omc::MeshSession::Open(c, Link(i), own, results, grant->VoucherKeys());
      }
      ASSERT_TRUE(opened[i]);
    }
    const auto start = std::chrono::steady_clock::now();
    const auto settled = [&seats] {
      return std::ranges::all_of(seats, [](const HelloSeat& s) { return s.connected || s.ended; });
    };
    while (!settled() && std::chrono::steady_clock::now() - start < 5s)
    {
      const u64 now = 1 + std::chrono::duration_cast<std::chrono::microseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count();
      for (u8 i = 0; i < 4; ++i)
      {
        for (const auto& e : opened[i]->Update(now))
        {
          seats[i].connected = seats[i].connected || e.type == OMC_CONNECTED;
          if ((e.type == OMC_REJECTED || e.type == OMC_VOID_ALL_V4) && !seats[i].ended)
            seats[i].ended = std::pair<u32, u8>(e.type, e.admission_error);
        }
      }
      std::this_thread::sleep_for(1ms);
    }
    ASSERT_TRUE(settled()) << "a seat neither connected nor ended in 5 s";
  }

  struct LinkEnd
  {
    OmcHelloRelease* self = nullptr;
    u8 id = 0;
  };

  omc_callbacks_v4 Link(u8 id)
  {
    m_ends[id] = {this, id};
    omc_callbacks_v4 link{};
    link.struct_size = sizeof link;
    link.ctx = &m_ends[id];
    link.send = [](void* ctx, u8 to, const void* packet, size_t len) {
      const auto& from = *static_cast<const LinkEnd*>(ctx);
      const auto* p = static_cast<const u8*>(packet);
      if (to < 4)
        from.self->m_inboxes[to].emplace_back(p, p + len);
    };
    link.read = [](void* ctx, u8* from, u8* path, void* data, size_t cap) -> size_t {
      const auto& to = *static_cast<const LinkEnd*>(ctx);
      auto& inbox = to.self->m_inboxes[to.id];
      if (inbox.empty() || inbox.front().size() > cap)
        return 0;
      const auto packet = std::move(inbox.front());
      inbox.pop_front();
      *from = packet[24];
      *path = OMC_PATH_DIRECT;
      std::memcpy(data, packet.data(), packet.size());
      return packet.size();
    };
    return link;
  }

  std::array<LinkEnd, 4> m_ends;
  std::array<std::deque<Bytes>, 4> m_inboxes;
};

// A release no Orca build has: a seat that sent this build's version instead is refused.
constexpr const char POOL_RELEASE[] = "2026.12-pool";

// The pool declares none (no "release", or an empty one): the Orca seats send no field 10, and a
// kit without a release admits them, as they admit it. The ticket request states none either.
TEST_F(OmcHelloRelease, NoDeclaredReleaseSendsNoField10AndAKitAdmitsIt)
{
  for (const char* declared : {static_cast<const char*>(nullptr), ""})
  {
    SCOPED_TRACE(declared ? "\"release\":\"\"" : "no \"release\"");
    std::array<HelloSeat, 4> seats{};
    seats[3].kit = true;
    ASSERT_NO_FATAL_FAILURE(Meet(declared, seats));
    for (const auto& seat : seats)
    {
      EXPECT_TRUE(seat.connected);
      EXPECT_FALSE(seat.ended.has_value());
    }
    picojson::object request;
    pool->Request(request);
    EXPECT_FALSE(request.at("omc1").contains("release"));
  }
}

// The pool declares one: the Orca seats send exactly it, which a kit with that release admits,
// and the ticket request states it.
TEST_F(OmcHelloRelease, ADeclaredReleaseIsField10Exactly)
{
  ASSERT_NE(std::string_view(POOL_RELEASE), Orca::Mod::EngineVersion());
  std::array<HelloSeat, 4> seats{};
  seats[2] = {true, POOL_RELEASE};
  ASSERT_NO_FATAL_FAILURE(Meet(POOL_RELEASE, seats));
  for (const auto& seat : seats)
  {
    EXPECT_TRUE(seat.connected);
    EXPECT_FALSE(seat.ended.has_value());
  }
  picojson::object request;
  pool->Request(request);
  EXPECT_EQ(request.at("omc1").get("release"), Json(POOL_RELEASE));
}

// A pool's release that differs, none against one included, is refused at HELLO both ways. Pools
// only: a private launch's offer already pins version and commit, so it sends none (tests below).
// Seat 0's HELLO goes out first and seat 1 reads it first: with the kit on seat 0 an Orca seat
// judges the kit's field 10, with the kit on seat 1 the kit judges Orca's. Either way seat 1
// refuses on the release. A seat that meets a peer's refusal first (its LEAVE) reports that as
// OMC_ADMIT_VERSION (session_v4.inc); none connects.
TEST_F(OmcHelloRelease, AMismatchedReleaseIsRefused)
{
  const std::pair<const char*, const char*> cases[] = {
      {POOL_RELEASE, nullptr}, {nullptr, POOL_RELEASE}, {POOL_RELEASE, "2026.11-pool"}};
  for (const auto& [declared, kit] : cases)
  {
    for (const u8 kit_seat : {0, 1})
    {
      SCOPED_TRACE(fmt::format("pool {}, kit {} on seat {}", declared ? declared : "none",
                               kit ? kit : "none", kit_seat));
      std::array<HelloSeat, 4> seats{};
      seats[kit_seat] = {true, kit};
      ASSERT_NO_FATAL_FAILURE(Meet(declared, seats));
      ExpectRefused(seats);
    }
  }
}

// F81: a friend's 2v2 room launches Orca with its version. Three Orca seats and one kit seat
// (Brawl Online, the P+ fork: no release of their own) all connect, wherever the kit sits, and so
// do four Orcas.
TEST_F(OmcHelloRelease, AFriendRoomsLaunchVersionStaysOutOfHelloAndAKitJoins)
{
  for (const int kit_seat : {-1, 0, 1, 3})
  {
    SCOPED_TRACE(fmt::format("kit on seat {}", kit_seat));
    std::array<HelloSeat, 4> seats{};
    if (kit_seat >= 0)
      seats[kit_seat].kit = true;
    ASSERT_NO_FATAL_FAILURE(MeetInFriendRoom(seats));
    for (const auto& seat : seats)
    {
      EXPECT_TRUE(seat.connected);
      EXPECT_FALSE(seat.ended.has_value());
    }
  }
}

// Only a game that sends no release is let in: one that does, the launch's own version included
// (Orca 0.9.92 and older send it), is refused both ways.
TEST_F(OmcHelloRelease, AFriendRoomRefusesAPeerThatSendsAVersion)
{
  for (const char* release : {LAUNCH_RELEASE, POOL_RELEASE})
  {
    for (const u8 sender : {0, 1})
    {
      SCOPED_TRACE(fmt::format("{} sent by seat {}", release, sender));
      std::array<HelloSeat, 4> seats{};
      seats[sender] = {true, release};
      ASSERT_NO_FATAL_FAILURE(MeetInFriendRoom(seats));
      ExpectRefused(seats);
    }
  }
}

// What HELLO no longer compares in a friend's room, the offer does: one for another version or
// another commit is refused before this seat votes, and again when the room commits it.
TEST_F(OmcHelloRelease, AFriendRoomRefusesAnOfferForAnotherOrca)
{
  const std::pair<const char*, std::string> cases[] = {
      {"", ""}, {"version", "1.2.4"}, {"version", ""}, {"commit", std::string(40, 'b')}};
  for (const auto& [field, value] : cases)
  {
    SCOPED_TRACE(fmt::format("{} '{}'", *field ? field : "same build", value));
    ASSERT_NO_FATAL_FAILURE(Doubles());
    // The pool stays this seat's launch. The room signs its offer from `decl`.
    if (*field)
    {
      auto& build = decl.get<picojson::object>()["orca_build"].get<picojson::object>();
      build[field] = Json(value);
    }
    clock = std::time(nullptr);
    const bool admitted = Check("0123", "") != nullptr;
    EXPECT_EQ(admitted, !*field);
    EXPECT_EQ(refusal, *field ? "grant: the accepted offer is not this room's" : "");
    DoublesRoster live;
    live.ids = {"0", "1", "2", "3"};
    ASSERT_EQ(signed_roster.size(), live.roster.size());
    std::ranges::copy(signed_roster, live.roster.begin());
    const auto fields = Parse(offer);
    std::string why;
    EXPECT_EQ(live.Matches(fields, *pool, mint_payload, fields.get("compatibility").to_str(),
                           clock, &why),
              !*field);
    EXPECT_EQ(why, *field ? "offer: rules or launch differ from the pinned declaration" : "");
  }
}

// A private launch's release is its orca_build's version: none when the build states none, and
// its grant then opens with no release, so the session sends no field 10.
TEST_F(OmcHelloRelease, APrivateLaunchWithoutAVersionDeclaresNone)
{
  Private("", std::string(40, 'a'));
  EXPECT_EQ(pool->release, "");
  const auto grant = Check("0123", "");
  ASSERT_TRUE(grant);
  ASSERT_NE(grant->Config().engine_release, nullptr);
  EXPECT_STREQ(grant->Config().engine_release, "");
}

namespace
{
// MakeAdmittedGroup: four signed admissions ("0123"), each attempt on an in-memory link to the
// others. Open all sessions except the one the test hands off to Live.
class Admitted final : public OmcSignedMesh, public Omc::Test::MeshGroup
{
public:
  void TestBody() override {}

  bool Open(const std::string& release, u32 frame_us, u8 prediction, bool settles, u8 local)
  {
    m_local = local;
    SetUp();
    if (HasFatalFailure())
      return false;
    decl.get<picojson::object>()["release"] = Json(release);
    pool = MeshPool::Read(decl, "omc-1:pplus");
    if (!pool)
      return false;
    clock = std::time(nullptr);
    for (u8 i = 0; i < 4; ++i)
    {
      const auto grant = Check("0123", "", i, true);
      if (!grant)
        return false;
      auto& match = m_matches[i] = std::make_shared<MeshMatch>(grant, settles);
      m_links[i] = {this, i};
      auto& link = match->callbacks;
      link.struct_size = sizeof link;
      link.ctx = &m_links[i];
      link.send = [](void* ctx, u8 to, const void* packet, size_t len) {
        const auto& from = *static_cast<const Link*>(ctx);
        const auto* p = static_cast<const u8*>(packet);
        if (to < 4)
          from.group->m_inboxes[to].emplace_back(p, p + len);
      };
      link.read = [](void* ctx, u8* from, u8* path, void* data, size_t cap) -> size_t {
        const auto& to = *static_cast<const Link*>(ctx);
        auto& inbox = to.group->m_inboxes[to.id];
        // A guest blocks in Live's setup wait. Let the other sessions process its final
        // pick and the host send SETUP while that guest polls its in-memory link.
        if (to.id == to.group->m_local && to.id != 0 && inbox.empty())
          to.group->Pump(omc0_now_us());
        if (inbox.empty() || inbox.front().size() > cap)
          return 0;
        const auto packet = std::move(inbox.front());
        inbox.pop_front();
        *from = packet[24];
        *path = OMC_PATH_DIRECT;
        std::memcpy(data, packet.data(), packet.size());
        return packet.size();
      };
      if (i == m_local)
        continue;
      m_sessions[i] = match->Open(Omc::LiveResults(grant->Lineup(), "abcdef", 7,
                                                   [](Omc::ResultBytes) {}, [](std::string_view) {}),
                                  {}, clock, frame_us, prediction, 1);
      if (!m_sessions[i])
        return false;
    }
    return true;
  }

  std::shared_ptr<MeshMatch> Handoff() override { return m_matches[m_local]; }

  bool Pump(u64 now) override
  {
    bool connected = true;
    for (u8 i = 0; i < 4; ++i)
    {
      if (i == m_local)
        continue;
      for (const auto& e : m_sessions[i]->Update(now))
        m_connected[i] = m_connected[i] || e.type == OMC_CONNECTED;
      connected &= m_connected[i];
    }
    return connected;
  }

  void ProposePicks() override
  {
    for (u8 i = 0; i < 4; ++i)
      if (i != m_local)
        ASSERT_TRUE(m_sessions[i]->Propose(Omc::Test::Proposal(m_sessions[i]->Lineup(), i)));
  }

  void Leave(u8 peer, u64 now) override { m_sessions[peer]->Leave(now); }

private:
  struct Link
  {
    Admitted* group = nullptr;
    u8 id = 0;
  };
  u8 m_local = 0;
  std::array<Link, 4> m_links;
  std::array<std::deque<std::vector<u8>>, 4> m_inboxes;
  std::array<std::shared_ptr<MeshMatch>, 4> m_matches;
  std::array<std::unique_ptr<Omc::MeshSession>, 4> m_sessions;
  std::array<bool, 4> m_connected{};
};
}  // namespace
}  // namespace OmcMeshTests

std::unique_ptr<Omc::Test::MeshGroup> Omc::Test::MakeAdmittedGroup(const std::string& release,
                                                                    u32 frame_us, u8 prediction,
                                                                    bool settles, u8 local)
{
  auto group = std::make_unique<OmcMeshTests::Admitted>();
  if (!group->Open(release, frame_us, prediction, settles, local))
    return nullptr;
  return group;
}
