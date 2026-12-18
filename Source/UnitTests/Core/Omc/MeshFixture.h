// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Core/Omc/Mesh.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <ctime>
#include <string>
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
                                         bool queue = false)
  {
    auto me = std::make_shared<omc_identity>();
    EXPECT_EQ(omc_identity_new(me.get(), nullptr), 0);
    const uint64_t now = pool->launch.empty() ? 100 : std::time(nullptr);
    omc_ticket t{};
    std::strcpy(t.profile, OMC_BPP0_PROFILE);
    std::strcpy(t.matchmaker, change == "issuerName" ? "other" : "test");
    for (uint8_t i = 0; i < sizeof(t.key_id); ++i)
      t.key_id[i] = i + 1;
    if (change == "keyId")
      t.key_id[0] ^= 1;
    std::copy(pool->mode.begin(), pool->mode.end(), t.mode);
    t.n_seats = 4;
    t.not_after = queue || !pool->launch.empty() ? 4102444800ULL : 200;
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
                                            {"secret", Json(std::string(64, '1' + i + local))}});
    }
    for (uint8_t i = 0; i < 4; ++i)
    {
      const uint8_t peer = owners[i] - '0';
      auto& s = t.seats[i];
      s.machine = peer;
      s.seat = seats[peer]++;
      s.team = i % 2;
      std::copy_n(players[i].id, 32, s.player);
      if (peer == local)
        EXPECT_EQ(omc_seat_sign(&me->seats[s.seat], &players[i], OMC_BPP0_PROFILE,
                                me->session.id, s.seat, now + 3600), 0);
      roster[2 + peer] |= 1 << i;
      roster.insert(roster.end(), {i, peer, s.seat, s.team});
    }
    me->n_seats = seats[local];
    auto expected = *pool;
    expected.local_players = seats[local];
    uint8_t digest[32];
    omc_sha256(roster.data(), roster.size(), digest);
    auto fields = decl.get<picojson::object>();
    fields["room"] = Json("abcdef");
    fields["ids"] = Json(ids);
    if (expected.launch.empty())
      fields["rev"] = Json(7.);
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
      mint_payload["omc_session"] = Json(Hex(me->session.id));
      mint_payload["omc_fingerprint"] = Json(Hex(t.fingerprint));
    }
    fields["rosterDigest"] = Json(Hex(digest));
    if (!change.empty() && change != "signature" && change != "expired" && change != "binding" &&
        change != "issuerName" && change != "keyId")
      fields[change] = Json("wrong");
    offer = Json(fields).serialize();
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
    if (change == "udp")
    {
      wire_grant.get<picojson::object>()["port"] = Json(0.);
      for (auto& pair : wire_grant.get("pairs").get<picojson::array>())
        pair.get<picojson::object>()["direct"] = Parse(R"(["127.0.0.1:12345"])");
    }
    return Admission::Verify(expected, wire_grant, offer + (change == "binding" ? " " : ""), "abcdef",
                             !queue, Hex(t.fingerprint), me, change == "expired" ? 201 : now, &mint_payload);
  }

  int private_revision = 7;
  Json decl, wire_grant;
  picojson::object mint_payload;
  std::string offer;
  omc_key issuer{}, players[4]{};
  std::optional<MeshPool> pool;
};
}  // namespace OmcMeshTests
