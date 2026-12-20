// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/MeshMatch.h"

#include <deque>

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
      auto session = match.Open(live(), "r1", {}, 100, 16683, 7, 1);
      ASSERT_TRUE(session);
      EXPECT_FALSE(match.Open(live(), "r1", {}, 100, 16683, 7, 1));
      EXPECT_EQ(session->Lineup().LocalPeer(), local);
      EXPECT_TRUE(std::ranges::equal(session->Status().roster_hash, grant->RosterDigest()));
      EXPECT_EQ(match.callbacks.ctx, nullptr);
      EXPECT_EQ(released, 0);
      session.reset();
      EXPECT_EQ(released, 1);
    }
  }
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
        [&](auto lines) { signals.emplace_back(lines); }), "r1", {}, 100, 16683, 7, 1));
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
      }), "r1", {}, 100, 16683, 7, 1);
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
        [&](auto lines) { signals.emplace_back(lines); }), "r1", {}, 100, 16683, 7, 1);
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

namespace
{
// MakeAdmittedGroup: four signed admissions ("0123"), each attempt on an in-memory link to the
// others. Peers 1 to 3 open their sessions here; peer zero's attempt is the test's to hand off.
class Admitted final : public OmcSignedMesh, public Omc::Test::MeshGroup
{
public:
  void TestBody() override {}

  bool Open(const std::string& release, u32 frame_us, u8 prediction, bool settles)
  {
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
        if (inbox.empty() || inbox.front().size() > cap)
          return 0;
        const auto packet = std::move(inbox.front());
        inbox.pop_front();
        *from = packet[24];
        *path = OMC_PATH_DIRECT;
        std::memcpy(data, packet.data(), packet.size());
        return packet.size();
      };
      if (!i)
        continue;
      m_sessions[i] = match->Open(Omc::LiveResults(grant->Lineup(), "abcdef", 7,
                                                   [](Omc::ResultBytes) {}, [](std::string_view) {}),
                                  release.c_str(), {}, clock, frame_us, prediction, 1);
      if (!m_sessions[i])
        return false;
    }
    return true;
  }

  std::shared_ptr<MeshMatch> Handoff() override { return m_matches[0]; }

  bool Pump(u64 now) override
  {
    for (u8 i = 1; i < 4; ++i)
    {
      for (const auto& e : m_sessions[i]->Update(now))
        m_connected[i] = m_connected[i] || e.type == OMC_CONNECTED;
    }
    return m_connected[1] && m_connected[2] && m_connected[3];
  }

  void Leave(u8 peer, u64 now) override { m_sessions[peer]->Leave(now); }

private:
  struct Link
  {
    Admitted* group = nullptr;
    u8 id = 0;
  };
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
                                                                    bool settles)
{
  auto group = std::make_unique<OmcMeshTests::Admitted>();
  if (!group->Open(release, frame_us, prediction, settles))
    return nullptr;
  return group;
}
