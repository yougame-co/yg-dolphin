// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Core/Omc/Mesh.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "omc/brawl_pplus0.h"
#include "omc/hash.h"

namespace OmcMeshTests
{
using namespace Omc::YouGame;
using namespace std::chrono_literals;
using Json = picojson::value;
using Bytes = std::vector<uint8_t>;

inline Json Parse(const std::string& text)
{
  Json out;
  EXPECT_TRUE(picojson::parse(out, text).empty());
  return out;
}

inline std::string Hex(std::span<const uint8_t> data)
{
  constexpr char digits[] = "0123456789abcdef";
  std::string s;
  for (auto b : data)
  {
    s += digits[b >> 4];
    s += digits[b & 15];
  }
  return s;
}

inline void Field(Bytes& list, uint8_t key, std::span<const uint8_t> data)
{
  ASSERT_LT(data.size(), 256u);
  list.insert(list.end(), {key, 0, 0, 0, static_cast<uint8_t>(data.size())});
  list.insert(list.end(), data.begin(), data.end());
}

// Mint a real T with throwaway keys, including deliberately inconsistent signed offers.
class OmcSignedMesh : public testing::Test
{
protected:
  void SetUp() override
  {
    ASSERT_EQ(omc_key_new(&issuer), 0);
    for (auto& key : players)
      ASSERT_EQ(omc_key_new(&key), 0);

    decl = Parse(R"({"caps":["omc1:0"],"pool":"omc-1:pplus","mode":"teams","k":4,"min":3,
        "maxLocal":2,"localPlayers":1,"teams":[0,1,0,1],"release":"r1",
        "issuerName":"test","keyId":"0102030405060708"})");
    decl.get<picojson::object>()["issuer"] = Json(Hex(issuer.id));
    pool = MeshPool::Read(decl, "omc-1:pplus");
    ASSERT_TRUE(pool);
  }

  void Private(std::string version, std::string commit, int seats = 1, int max_local = 1)
  {
    auto launch = Parse(R"({"slug":"pplus","queue":"private","room":"abcdef","mode":"teams",
        "players":4,"local_players":1,"lobby":{"version":1,"minPlayers":4,
        "maxLocalPlayers":1,"compatibility":"omc-1:pplus"},"orca_branch":"stable"})");
    auto& v = launch.get<picojson::object>();
    for (auto key : {"caps", "issuer", "issuerName", "keyId", "teams"})
      v[key] = decl.get(key);
    v["local_players"] = Json(double(seats));
    v["lobby"].get<picojson::object>()["maxLocalPlayers"] = Json(double(max_local));
    v["orca_build"] = Json(picojson::object{{"version", Json(version)}, {"commit", Json(commit)}});
    decl = launch;
    pool = MeshPool::Read(decl, "omc-1:pplus");
    ASSERT_TRUE(pool);
  }

  std::shared_ptr<const Admission> Check(std::string owners, std::string change, uint8_t local = 0,
                                         bool queue = false, const DoublesRoster* live = nullptr)
  {
    auto me = std::make_shared<omc_identity>();
    const bool hosted = (pool->mode == "2v2" || pool->mode == "ffa") && !pool->launch.empty();
    EXPECT_EQ(omc_identity_new(me.get(), hosted ? &sessions[local] : nullptr), 0);
    const uint64_t now = clock ? clock : pool->launch.empty() ? 100 : std::time(nullptr);
    refusal.clear();
    omc_ticket t{};
    std::strcpy(t.profile, OMC_BPP0_PROFILE);
    std::strcpy(t.matchmaker, change == "issuerName" ? "other" : "test");
    for (uint8_t i = 0; i < sizeof(t.key_id); ++i)
      t.key_id[i] = i + 1;
    if (hosted || pool->menu_queue)
    {
      std::ranges::copy(pool->authority.key_id, t.key_id);
      t.id[0] = static_cast<uint8_t>(private_revision);
    }
    if (change == "keyId")
      t.key_id[0] ^= 1;
    std::copy(pool->mode.begin(), pool->mode.end(), t.mode);
    t.n_seats = 4;
    t.not_after = queue || !pool->launch.empty() ? 4102444800ULL : 200;
    if (hosted)
      t.not_after = deadline;
    const uint8_t n = *std::max_element(owners.begin(), owners.end()) - '0' + 1;
    Bytes roster{n, 4};
    roster.resize(2 + n);
    uint8_t seats[4]{};
    picojson::array ids, pairs;
    for (uint8_t i = 0; i < n; ++i)
    {
      ids.emplace_back(std::to_string(i));
      if (i != local)
        pairs.emplace_back(picojson::object{{"machine", Json(double(i))},
                                            {"secret", Json(std::string(64, "123456789abcdef"[std::min(i, local) * 4 + std::max(i, local)]))}});
    }
    for (uint8_t i = 0; i < 4; ++i)
    {
      const uint8_t peer = owners[i] - '0';
      auto& s = t.seats[i];
      s.machine = peer;
      s.seat = seats[peer]++;
      // A menu search has no teams until the server proposes the four ports.
      s.team = pool->menu_queue ? static_cast<u8>(decl.get("teams").get(i).get<double>()) :
                                  pool->teams[i];
      std::copy_n(players[i].id, 32, s.player);
      if (peer == local)
      {
        auto& seat = me->seats[s.seat];
        EXPECT_EQ(omc_seat_sign(&seat, &players[i], OMC_BPP0_PROFILE, me->session.id, s.seat,
                                now + 3600), 0);
        if (!vouchers[i].empty())
        {
          seat.voucher[0] = vouchers[i].data();
          seat.voucher_len[0] = vouchers[i].size();
          seat.n_vouchers = 1;
        }
      }
      roster[2 + peer] |= 1 << i;
      roster.insert(roster.end(), {i, peer, s.seat, s.team});
    }
    me->n_seats = seats[local];
    auto expected = *pool;
    expected.local_players = seats[local];
    uint8_t digest[32];
    omc_sha256(roster.data(), roster.size(), digest);
    auto fields = decl.get<picojson::object>();
    const auto room = expected.launch.empty() ? "abcdef" : expected.launch.at("room").to_str();
    fields["room"] = Json(room);
    fields["ids"] = Json(ids);
    if (expected.launch.empty())
      fields["rev"] = Json(expected.menu_queue ? 1. : 7.);
    else
    {
      fields.erase("local_players");
      fields["revision"] = Json(double(private_revision));
      fields["claim"] = Json("fixture-" + std::to_string(private_revision));
      fields["release"] = fields.at("orca_build");
      fields["pool"] = Json(expected.pool);
      fields["k"] = Json(double(expected.k));
      fields["min"] = Json(double(expected.min));
      fields["maxLocal"] = Json(double(expected.max_local));
      expected.launch["local_players"] = Json(double(expected.local_players));
      mint_payload = expected.launch;
      mint_payload["omc_player"] = Json(Hex(me->seats[0].player));
      if (expected.TwoLocal())
        mint_payload["omc_player_2"] = Json(Hex(me->seats[1].player));
      mint_payload["omc_session"] = Json(Hex(me->session.id));
      mint_payload["omc_fingerprint"] = Json(Hex(t.fingerprint));
    }
    fields["rosterDigest"] = Json(Hex(digest));
    signed_roster = roster;
    if (hosted)
    {
      auto d = Parse(R"({"id":"2v2","profile":"brawl-pplus@0","players":4,"teams":2,)"
                     R"("minPeers":4,"maxPeers":4,"major":1,"home":"test","policy":"void_all",)"
                     R"("queue":0,"friends":1,"replay":0})").get<picojson::object>();
      d["id"] = Json(pool->mode);
      if (expected.TwoLocal())
        d["minPeers"] = d["maxPeers"] = Json(2.);
      d["teams"] = Json(pool->mode == "ffa" ? 4. : 2.);
      d["portTeams"] = fields.at("teams");
      d["branch"] = fields.at("orca_branch");
      d["version"] = fields.at("orca_build").get("version");
      d["commit"] = fields.at("orca_build").get("commit");
      d["pool"] = fields.at("pool");
      for (auto key : {"orca_build", "caps", "issuerName", "keyId", "players", "lobby"})
        fields.erase(key);
      fields["declaration"] = Json(d);
      // A fresh claim for each revision: a seat refuses one it already voted on. Rev 7's is the
      // room contract's byte check; rev 8, 9, ... start 10, 11, ...
      std::string claim = "000102030405060708090a0b0c0d0e0f";
      if (private_revision != 7)
      {
        constexpr char hex[] = "0123456789abcdef";
        const int first = (private_revision + 8) & 0xff;
        claim[0] = hex[first >> 4];
        claim[1] = hex[first & 15];
      }
      fields["claim"] = Json(claim);
      fields["issuer"] = Json("test");
      fields["deadline"] = Json(double(deadline));
      fields["game"] = Json("10000000-0000-4000-8000-000000000000");
      fields.try_emplace("matchId", Json("20000000-0000-4000-8000-000000000000"));
      fields["code"] = Json(room);
      fields["compatibility"] = Json(expected.pool + ":b0123456789abcdef:t:yg");
      fields["rosterHash"] = fields.at("rosterDigest");
      picojson::array peers(n), rows;
      for (int port = 0; port < 4; ++port)
      {
        const auto peer = t.seats[port].machine;
        peers[peer] = Json(picojson::object{{"player", ids[peer]}, {"session", Json(Hex(sessions[peer].id))},
            {"playerKey", Json(Hex(players[port].id))}, {"fingerprint", Json(Hex(t.fingerprint))}});
        if (expected.TwoLocal())
        {
          auto& fields_for_peer = peers[peer].get<picojson::object>();
          fields_for_peer["playerKey"] = Json(Hex(players[2 * peer].id));
          fields_for_peer["playerKeys"] = Json(picojson::array{
              fields_for_peer["playerKey"], Json(Hex(players[2 * peer + 1].id))});
        }
        rows.emplace_back(picojson::object{{"port", Json(double(port))}, {"peer", Json(double(peer))},
            {"seat", Json(double(t.seats[port].seat))}, {"team", Json(double(t.seats[port].team))}});
      }
      if (expected.TwoLocal())
      {
        // Dev 7fc2e0219d, rooms/src/omc1.ts makeOffer and web's groupAdmission.
        // Code rooms have no build fields. Only two-local carries the room lobby.
        auto& group = fields.at("declaration").get<picojson::object>();
        group["profile"] = Json("PPLUS321");
        group["omcProfile"] = Json(OMC_BPP0_PROFILE);
        group["codeRoom"] = Json(true);
        group["home"] = fields.at("game");
        for (auto key : {"branch", "version", "commit"})
          group.erase(key);
        fields.erase("release");
        fields.erase("orca_branch");
        fields["lobby"] = Json(picojson::object{
            {"version", Json(1.)}, {"minPlayers", Json(4.)}, {"maxLocalPlayers", Json(2.)},
            {"compatibility", fields.at("compatibility")}});
      }
      fields["peers"] = Json(peers);
      fields["rows"] = Json(rows);
    }
    if (!change.empty() && change != "signature" && change != "expired" && change != "binding" &&
        change != "issuerName" && change != "keyId" && change != "remoteSeat")
      fields[change] = Json("wrong");
    offer = Json(fields).serialize();
    if (change == "remoteSeat")
      t.seats[3].player[0] ^= 1;  // Sign a different remote key without changing O.
    Bytes ticket(2048);
    const auto len = omc_ticket_write(&t, &issuer, ticket.data(), ticket.size());
    if (len < 69)
      return std::shared_ptr<const Admission>{};
    ticket.resize(len - 69);
    Field(ticket, 7, roster);
    Field(ticket, 8, Bytes{0, 0, static_cast<uint8_t>(!queue), 0});
    omc_sha256(offer.data(), offer.size(), digest);
    Field(ticket, 9, digest);
    uint8_t sig[64];
    EXPECT_EQ(omc_sign(&issuer, "omc1 ticket", ticket.data(), ticket.size(), sig), 0);
    Field(ticket, 15, sig);
    if (change == "signature")
      ticket.back() ^= 1;
    if (change == "duplicate")
      pairs.back() = pairs.front();
    if (change == "missing")
      pairs.pop_back();
    wire_grant = Json(picojson::object{{"machine", Json(double(local))}, {"ticket", Json(Hex(ticket))},
                                       {"pairs", Json(pairs)}});
    if (expected.menu_queue)
      wire_grant.get<picojson::object>()["revision"] = Json(change == "goRevision" ? 2. : 1.);
    if (hosted)
    {
      auto& grant = wire_grant.get<picojson::object>();
      grant["claim"] = fields.at("claim");
      grant["revision"] = fields.at("revision");
      grant["offer"] = Json(Base64(Bytes(offer.begin(), offer.end())));
    }
    if (change == "udp")
    {
      wire_grant.get<picojson::object>()["port"] = Json(0.);
      for (auto& pair : wire_grant.get("pairs").get<picojson::array>())
        pair.get<picojson::object>()["direct"] = Parse(R"(["127.0.0.1:12345"])");
    }
    // "expired": checked one second after the ticket's deadline (the room's offer time + 6 h).
    return Admission::Verify(expected, wire_grant, offer + (change == "binding" ? " " : ""), room,
                             !queue, Hex(t.fingerprint), me,
                             change == "expired" ? t.not_after + 1 : now, &mint_payload, live,
                             &refusal);
  }

  // Signed-in seats: what the app's playerSeat attaches. The site signs these with its RESULTS
  // key, the pinned ticket issuer, under the declaration's issuerName and keyId. `change`:
  // "forged" names that issuer and keyId but another key signs; "early" is valid only from an
  // hour after the match starts; "expired" ended a day before it; "stranger" is another site's,
  // under its own name and key, which nothing pins.
  void Vouch(std::string_view change = "")
  {
    ASSERT_EQ(omc_key_new(&forger), 0);
    const uint64_t now = std::time(nullptr);
    for (int port = 0; port < 4; ++port)
    {
      omc_voucher v{};
      std::snprintf(v.issuer, sizeof v.issuer, "%s", pool->authority.issuer.c_str());
      std::ranges::copy(pool->authority.key_id, v.key_id);
      std::copy_n(players[port].id, 32, v.player);
      std::snprintf(v.subject, sizeof v.subject, "u-player%d", port);
      std::snprintf(v.profile, sizeof v.profile, "%s", OMC_BPP0_PROFILE);
      v.not_before = change == "early"   ? now + 3600 :
                     change == "expired" ? now - 2 * OMC_DAY :
                                           now - 60;
      v.not_after = change == "expired" ? now - OMC_DAY : now + 7 * OMC_DAY;
      if (change == "stranger")
      {
        uint8_t hash[32];
        omc_sha256(forger.id, sizeof forger.id, hash);
        std::snprintf(v.issuer, sizeof v.issuer, "%s", "other.test");
        std::copy_n(hash, sizeof v.key_id, v.key_id);
      }
      const bool other_key = change == "forged" || change == "stranger";
      vouchers[port].resize(1024);
      vouchers[port].resize(omc_voucher_write(&v, other_key ? &forger : &issuer,
                                              vouchers[port].data(), vouchers[port].size()));
      ASSERT_FALSE(vouchers[port].empty());
    }
  }

  // A hosted 2v2 pool, as a launch from YouGame declares it (HostedPoolTest's hosted runs).
  void Doubles(const std::string& owners = "0123")
  {
    Private("1.2.3", std::string(40, 'a'));
    for (auto& session : sessions)
      ASSERT_EQ(omc_key_new(&session), 0);
    uint8_t hash[32];
    omc_sha256(issuer.id, sizeof(issuer.id), hash);
    auto& fields = decl.get<picojson::object>();
    fields["keyId"] = Json(Hex({hash, 8}));
    fields["orca_branch"] = Json("30000000-0000-4000-8000-000000000000");
    fields["mode"] = Json("2v2");
    if (owners == "1203")
      fields["teams"] = Parse("[0,0,1,1]");
    fields["lobby"].get<picojson::object>()["compatibility"] = Json("omc-1:pplus-2v2");
    pool = MeshPool::Read(decl, "omc-1:pplus-2v2");
    ASSERT_TRUE(pool);
  }

  omc_key sessions[4]{};
  std::array<Bytes, 4> vouchers;  // by port; Check attaches the local ones
  omc_key forger{};
  // The room's offer time + OFFER_LIFETIME, by the room's clock. A test sets it ahead of this
  // PC's clock for a room whose clock runs ahead (w5x4d).
  uint64_t deadline = std::time(nullptr) + OFFER_LIFETIME;
  int private_revision = 7;
  // Check's clock (0: the fixture's own, 100 or std::time) and the check its last refusal named.
  uint64_t clock = 0;
  std::string refusal;
  Bytes signed_roster;  // the roster r of Check's last ticket
  Json decl, wire_grant;
  picojson::object mint_payload;
  std::string offer;
  omc_key issuer{}, players[4]{};
  std::optional<MeshPool> pool;
};
}  // namespace OmcMeshTests
