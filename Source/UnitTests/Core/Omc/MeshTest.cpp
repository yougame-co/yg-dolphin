// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <deque>

#include "Core/Omc/KitCaps.h"
#include "MeshFixture.h"

namespace OmcMeshTests
{
TEST(OmcMesh, AdvertiseOnlyWithMeshRuntime)
{
  constexpr auto off = KitCaps::ForRuntime(false);
  constexpr auto on = KitCaps::ForRuntime(true);
  EXPECT_EQ(std::string_view(off.finder), R"(yg {"caps":["join","pads","controls","match"]})");
  EXPECT_EQ(std::string_view(off.bridge),
            R"(yg {"caps":["join","match","online","stable-pads"]})");
  EXPECT_EQ(std::string_view(off.embed), R"(yg {"caps":["view","fullscreen","pads","controls"]})");
  EXPECT_EQ(std::string_view(on.finder), R"(yg {"caps":["join","pads","controls","match","omc1:0"]})");
  EXPECT_EQ(std::string_view(on.bridge),
            R"(yg {"caps":["join","match","online","omc1:0","stable-pads"]})");
  EXPECT_EQ(std::string_view(on.embed), R"(yg {"caps":["view","fullscreen","pads","controls","omc1:0"]})");
  static_assert(Omc::kMeshRuntime);
  constexpr auto selected = on;
  EXPECT_STREQ(KitCaps::Finder, selected.finder);
  EXPECT_STREQ(KitCaps::Bridge, selected.bridge);
  EXPECT_STREQ(KitCaps::Embed, selected.embed);
}

TEST(OmcMesh, ExplicitCapabilityAndTicket)
{
  auto decl = Parse(R"({"pool":"omc-1:pplus","mode":"teams","k":4,"min":3,"maxLocal":2,
     "localPlayers":1,"teams":[0,1,0,1],"release":"r1","engine":"dolphin-99",
     "issuerName":"test","keyId":"0102030405060708"})");
  decl.get<picojson::object>()["issuer"] = Json(std::string(64, '1'));
  EXPECT_FALSE(MeshPool::Read(decl, "omc-1:pplus"));
  decl.get<picojson::object>()["caps"] = Parse(R"(["omc1:0"])");
  const auto pool = MeshPool::Read(decl, "omc-1:pplus");
  ASSERT_TRUE(pool);
  EXPECT_FALSE(MeshPool::Read(decl, "omc-0:pplus"));
  picojson::object request;
  pool->Request(request);
  const Json req(request);
  EXPECT_EQ(req.get("players").to_str(), "4");
  EXPECT_EQ(req.get("lobby").get("maxLocalPlayers").to_str(), "2");
  EXPECT_EQ(req.get("lobby").get("minPlayers").to_str(), "3");
  EXPECT_EQ(req.get("mode").to_str(), "teams");
  EXPECT_EQ(req.get("lobby").get("omc1"), req.get("omc1"));
  for (auto caps : {R"(["omc1:00"])", R"(["omc1:0","omc1:0"])", R"(["dolphin-99"])"})
  {
    decl.get<picojson::object>()["caps"] = Parse(caps);
    EXPECT_FALSE(MeshPool::Read(decl, "omc-1:pplus"));
  }
}

TEST_F(OmcSignedMesh, PinAuthorityIndependentlyOfSignedTicket)
{
  for (const auto field : {"issuerName", "keyId"})
  {
    auto missing = decl;
    missing.get<picojson::object>().erase(field);
    EXPECT_FALSE(MeshPool::Read(missing, "omc-1:pplus"));
    EXPECT_FALSE(Check("0123", field));  // Valid signature by the same key, wrong identity.
    EXPECT_EQ(refusal, "grant: ticket issuer or keyId is not the pinned authority") << field;
  }
  const auto admission = Check("0123", "");
  ASSERT_TRUE(admission);
  Omc::Digest agreement{}, commit{};
  agreement[0] = 7;
  omc_sha256(offer.data(), offer.size(), commit.data());
  pool->authority = {};
  const auto trust = admission->TrustForReceipt(agreement);
  EXPECT_EQ(trust.issuer, "test");
  EXPECT_EQ(Hex(trust.key_id), "0102030405060708");
  EXPECT_TRUE(std::ranges::equal(trust.key, issuer.id));
  EXPECT_EQ(trust.commit, commit);
  EXPECT_EQ(trust.agreement, agreement);
  // The site signs account vouchers with the same pinned key: the only voucher key.
  ASSERT_EQ(trust.voucher_keys.size(), 1u);
  EXPECT_EQ(trust.voucher_keys[0].issuer, "test");
  EXPECT_EQ(Hex(trust.voucher_keys[0].key_id), "0102030405060708");
  EXPECT_TRUE(std::ranges::equal(trust.voucher_keys[0].key, issuer.id));
  EXPECT_EQ(admission->VoucherKeys().size(), 1u);
}

TEST_F(OmcSignedMesh, SignedEvidenceBeforeSetup)
{
  const auto good = Check("0123", "");
  ASSERT_TRUE(good);
  EXPECT_EQ(good->Lineup().PeerCount(), 4);
  EXPECT_EQ(good->Config().n_pairs, 3u);
  EXPECT_EQ(good->Rules().max_local, 2);
  auto udp = Check("0123", "udp");
  ASSERT_TRUE(udp);
  omc_callbacks_v4 transport{};
  transport.struct_size = sizeof(transport);
  ASSERT_TRUE(udp->OpenUdp(&transport));
  transport.done(transport.ctx);
  EXPECT_EQ(refusal, "");
  EXPECT_FALSE(Check("0123", "duplicate"));
  EXPECT_EQ(refusal, "grant: repeated pair");
  EXPECT_FALSE(Check("0123", "missing"));
  EXPECT_EQ(refusal, "grant: seat or pair count");
  EXPECT_TRUE(Check("0112", ""));
  EXPECT_FALSE(Check("0111", ""));  // 3+1 exceeds the signed local cap on a remote.
  EXPECT_EQ(refusal, "grant: ticket seats are not the roster's");
  // Each refusal names the check that refused it, not merely some check.
  const std::pair<const char*, std::string_view> refusals[]{
      {"mode", "grant: the accepted offer is not this room's"},
      {"k", "grant: the accepted offer is not this room's"},
      {"min", "grant: the accepted offer is not this room's"},
      {"maxLocal", "grant: the accepted offer is not this room's"},
      {"teams", "grant: the accepted offer is not this room's"},
      {"release", "grant: the accepted offer is not this room's"},
      {"pool", "grant: the accepted offer is not this room's"},
      {"room", "grant: the accepted offer is not this room's"},
      {"rosterDigest", "grant: offer has no roster digest"},
      {"rev", "grant: offer revision"},
      {"signature", "grant: ticket signature"},
      {"binding", "grant: ticket doesn't bind the accepted offer"},
      {"expired", "grant: ticket deadline already past by this PC's clock"},
      {"ids", "grant: the accepted offer is not this room's"},
  };
  for (const auto& [field, reason] : refusals)
  {
    EXPECT_FALSE(Check("0123", field)) << field;
    EXPECT_EQ(refusal, reason) << field;
  }
}

// A hosted 2v2 ticket's deadline is the room's offer time + OFFER_LIFETIME. Admission::Verify
// still refuses one already past at commit time, whatever skew the offer check allows, and that
// check (not another) is what refuses it. The offer check's own window ends at exactly
// now + OFFER_LIFETIME + CLOCK_SKEW.
TEST_F(OmcSignedMesh, HostedDeadlineEdges)
{
  ASSERT_NO_FATAL_FAILURE(Doubles());
  clock = std::time(nullptr);
  deadline = clock;  // Last second of the ticket: still admitted.
  EXPECT_TRUE(Check("0123", "")) << refusal;
  EXPECT_EQ(refusal, "");
  deadline = clock - 1;  // Just past by this PC's clock when the commit arrives.
  EXPECT_FALSE(Check("0123", ""));
  EXPECT_EQ(refusal, "grant: ticket deadline already past by this PC's clock");
  deadline = clock + OFFER_LIFETIME;
  EXPECT_FALSE(Check("0123", "expired"));
  EXPECT_EQ(refusal, "grant: ticket deadline already past by this PC's clock");

  // The room's offer, as this seat checks it before voting.
  DoublesRoster live;
  live.ids = {"0", "1", "2", "3"};
  ASSERT_EQ(signed_roster.size(), live.roster.size());
  std::ranges::copy(signed_roster, live.roster.begin());
  const auto compatibility = Parse(offer).get("compatibility").to_str();
  const auto matches = [&](uint64_t at) {
    deadline = at;
    Check("0123", "");  // The offer the room signs; Verify refuses a past one, Matches below too.
    return live.Matches(Parse(offer), *pool, mint_payload, compatibility, clock, &refusal);
  };
  EXPECT_EQ(OFFER_LIFETIME + CLOCK_SKEW, 22500u);
  EXPECT_TRUE(matches(clock + 22500)) << refusal;
  EXPECT_FALSE(matches(clock + 22501));
  EXPECT_EQ(refusal, "offer: deadline +22501 s from this PC's clock, outside 0 to 22500 s");
  EXPECT_TRUE(matches(clock)) << refusal;
  EXPECT_FALSE(matches(clock - 1));
  EXPECT_EQ(refusal, "offer: deadline -1 s from this PC's clock, outside 0 to 22500 s");
}

struct Pipe
{
  std::deque<Bytes> packets;
  Pipe* other = nullptr;
  omc_link Link()
  {
    return {this, [](void* ctx, const void* b, size_t n) {
              auto p = static_cast<const uint8_t*>(b);
              static_cast<Pipe*>(ctx)->other->packets.emplace_back(p, p + n);
            },
            [](void* ctx, uint8_t* out, uint32_t) -> size_t {
              auto& q = static_cast<Pipe*>(ctx)->packets;
              if (q.empty())
                return 0;
              auto n = q.front().size();
              std::copy(q.front().begin(), q.front().end(), out);
              q.pop_front();
              return n;
            }, nullptr};
  }
};

// L1-A stand-in. Use a separate authenticated stream on every edge. Only an
// accepted packet can refresh that source's clock or acknowledge its traffic.
struct Session
{
  struct Stream
  {
    uint8_t sent = 0, received = 0, ack = 0;
    MeshRoom::Time last{};
  };
  Stream peers[4];

  static void Tag(uint8_t* packet, uint8_t* out)
  {
    uint8_t secret[32]{}, context[27]{}, key[32];
    const uint8_t a = packet[24], b = packet[25];
    secret[0] = std::min(a, b);
    secret[1] = std::max(a, b);
    std::memcpy(context, "omc1 link", 9);
    context[25] = a;
    context[26] = b;
    omc_hmac_sha256(secret, 32, context, sizeof(context), key);
    omc_hmac_sha256(key, 32, packet, 26, out);
  }

  void Send(omc_callbacks_v4& cb, uint8_t from, uint8_t to, uint8_t type = 32)
  {
    uint8_t packet[34] = {'O', 'M', 'C', '1'};
    packet[5] = type;
    packet[19] = ++peers[to].sent;
    packet[23] = peers[to].received;
    packet[24] = from;
    packet[25] = to;
    uint8_t tag[32];
    Tag(packet, tag);
    std::copy_n(tag, 8, packet + 26);
    cb.send(cb.ctx, to, packet, sizeof(packet));
  }

  bool Receive(uint8_t from, uint8_t* packet, MeshRoom::Time now)
  {
    uint8_t tag[32];
    Tag(packet, tag);
    auto& peer = peers[from];
    if (std::memcmp(tag, packet + 26, 8) || packet[19] <= peer.received ||
        packet[23] < peer.ack || packet[23] > peer.sent)
      return false;
    peer.received = packet[19];
    peer.ack = packet[23];
    peer.last = now;
    return true;
  }

  void Update(MeshRoom& room, uint8_t local, uint8_t count, MeshRoom::Time now)
  {
    for (uint8_t i = 0; i < count; ++i)
      if (local != i && now - peers[i].last >= 7s)
        room.Lost(i);
  }
};

struct Node
{
  Session session;
  std::unique_ptr<MeshRoom> room;
  std::deque<Json> sent;
  Pipe direct[4];
  omc_callbacks_v4 cb{};
  ~Node()
  {
    if (cb.done)
      cb.done(cb.ctx);
  }
};

void RunLoopback(bool quit)
{
  for (uint8_t n : {3, 4})
  {
    for (int relays : {0, 1, 3})
    {
      if (quit && relays != 3)
        continue;
      SCOPED_TRACE(n * 10 + relays);
      Node nodes[4];
      MeshRoom::Time now{};
      std::vector<std::string> ids;
      picojson::array players;
      for (uint8_t i = 0; i < n; ++i)
      {
        ids.push_back(std::to_string(i));
        players.emplace_back(picojson::object{{"id", Json(ids.back())}});
      }
      for (uint8_t i = 0; i < n; ++i)
      {
        auto& node = nodes[i];
        node.room = std::make_unique<MeshRoom>(ids, i, now, [&node](std::string_view text) {
          node.sent.push_back(Parse(std::string(text)));
          return 0;
        });
        // Legacy capability without a rate: keep the original 150/s saturation checks.
        auto frame = Parse(R"({"t":"welcome","room":{"omc":{"chars":2048}}})");
        frame.get<picojson::object>()["players"] = Json(players);
        frame.get<picojson::object>()["me"] = Json(ids[i]);
        node.room->Frame(frame, now);
        for (uint8_t j = 0; j < n; ++j)
        {
          if (j == i)
            continue;
          node.direct[j].other = &nodes[j].direct[i];
          const bool up = relays == 0 || (relays == 1 && !(i == 0 && j == 1));
          node.room->Answer(j, up ? node.direct[j].Link() : omc_link{});
        }
      }
      int count[4]{};
      auto flush = [&] {
        for (uint8_t i = 0; i < n; ++i)
        {
          nodes[i].room->Tick(now);
          auto& q = nodes[i].sent;
          while (!q.empty())
          {
            Json f = std::move(q.front());
            q.pop_front();
            f.get<picojson::object>()["from"] = Json(ids[i]);
            if (f.get("t").to_str() == "omc")
              ++count[i];
            for (uint8_t j = 0; j < n; ++j)
              if (i != j && (!f.contains("to") || f.get("to").to_str() == ids[j]))
                nodes[j].room->Frame(f, now);
          }
        }
      };
      flush();
      for (uint8_t i = 0; i < n; ++i)
        ASSERT_TRUE(nodes[i].room->Start(&nodes[i].cb));
      for (int tick = 0; tick < 60; ++tick)
      {
        now += 16ms;
        for (uint8_t i = 0; i < n; ++i)
          for (uint8_t j = 0; j < n; ++j)
          {
            if (i == j)
              continue;
            nodes[i].session.Send(nodes[i].cb, i, j);
          }
        flush();
        for (uint8_t i = 0; i < n; ++i)
        {
          int seen = 0;
          uint8_t packet[1200], src, path;
          auto& cb = nodes[i].cb;
          while (cb.read(cb.ctx, &src, &path, packet, sizeof packet))
          {
            ASSERT_LT(src, n);
            EXPECT_TRUE(nodes[i].session.Receive(src, packet, now));
            EXPECT_FALSE(nodes[i].session.Receive(src, packet, now));  // duplicate
            ++packet[19];
            EXPECT_FALSE(nodes[i].session.Receive(src, packet, now));  // bad tag
            EXPECT_EQ(packet[24], src);
            EXPECT_EQ(packet[25], i);
            EXPECT_EQ(path, relays == 3 || (relays == 1 && src + i == 1) ? OMC_PATH_RELAY :
                                                                             OMC_PATH_DIRECT);
            seen |= 1 << src;
          }
          if (!tick)
            EXPECT_EQ(seen, ((1 << n) - 1) ^ (1 << i));
        }
      }
      for (int sent : count)
        EXPECT_LE(sent, 150);
      if (n == 4 && relays == 3)
        EXPECT_GE(count[0], 135);
      for (uint8_t i = 0; i < n; ++i)
        for (uint8_t j = 0; j < n; ++j)
          if (i != j)
            EXPECT_GT(nodes[i].session.peers[j].ack, 0);
      if (quit)
      {
        // Fill the entire one-second budget on every edge, then quit in the last tick.
        // All three LEAVEs hit the same pacing limit. No CPU send follows them.
        now += 2s;
        const auto start = now;
        const int cap = 150 / (n - 1);
        const auto step = std::chrono::microseconds(1000000 / cap);
        count[0] = 0;
        for (int tick = 0; tick < cap; ++tick)
        {
          now = start + step * tick;
          for (uint8_t j = 1; j < n; ++j)
            nodes[0].session.Send(nodes[0].cb, 0, j);
          flush();
          for (uint8_t j = 1; j < n; ++j)
          {
            auto& cb = nodes[j].cb;
            uint8_t packet[1200], src, path;
            ASSERT_TRUE(cb.read(cb.ctx, &src, &path, packet, sizeof(packet)));
            ASSERT_EQ(packet[5], 32);
          }
        }
        ASSERT_EQ(count[0], 150);
        for (int copy = 0; copy < 3; ++copy)
          for (uint8_t j = 1; j < n; ++j)
            nodes[0].session.Send(nodes[0].cb, 0, j, 34);
        flush();
        EXPECT_FALSE(nodes[0].room->SendsDrained());
        now = start + 1s - 1us;
        flush();
        EXPECT_FALSE(nodes[0].room->SendsDrained());
        EXPECT_EQ(count[0], 150);
        now += 1us;
        flush();
        EXPECT_TRUE(nodes[0].room->SendsDrained());
        EXPECT_EQ(count[0], 150 + n - 1);
        for (uint8_t j = 1; j < n; ++j)
        {
          auto& cb = nodes[j].cb;
          uint8_t packet[1200], src, path;
          ASSERT_TRUE(cb.read(cb.ctx, &src, &path, packet, sizeof(packet)));
          EXPECT_EQ(packet[5], 34);
          EXPECT_TRUE(nodes[j].session.Receive(src, packet, now));
          EXPECT_FALSE(cb.read(cb.ctx, &src, &path, packet, sizeof(packet)));
        }
        continue;
      }
      // Only 1 <-> 2 goes silent. Other streams continue to deliver valid
      // packets and ACKs for seven virtual seconds.
      for (int second = 0; second < 7; ++second)
      {
        now += 1s;
        for (uint8_t i = 0; i < n; ++i)
          for (uint8_t j = 0; j < n; ++j)
            if (i != j && !((i == 1 && j == 2) || (i == 2 && j == 1)))
              nodes[i].session.Send(nodes[i].cb, i, j);
        flush();
        for (uint8_t i = 0; i < n; ++i)
        {
          auto& cb = nodes[i].cb;
          uint8_t packet[1200], src, path;
          while (cb.read(cb.ctx, &src, &path, packet, sizeof(packet)))
            EXPECT_TRUE(nodes[i].session.Receive(src, packet, now));
          nodes[i].session.Update(*nodes[i].room, i, n, now);
        }
      }
      EXPECT_FALSE(nodes[0].room->Voided());
      flush();
      for (uint8_t i = 0; i < n; ++i)
        EXPECT_TRUE(nodes[i].room->Voided());
    }
  }
}

// Use the actual relay pump, including its JSON envelope and base64 overhead.
void OpenPacedRoom(Node& node, int relays, const Json& limits)
{
  node.room = std::make_unique<MeshRoom>(
      std::vector<std::string>{"0", "1", "2", "3"}, 0, MeshRoom::Time{},
      [&node](std::string_view text) {
        auto frame = Parse(std::string(text));
        if (frame.get("t") == Json("omc"))
          node.sent.emplace_back(std::move(frame));
        return 0;
      });
  auto welcome = Parse(R"({"t":"welcome","me":"0","room":{},)"
                       R"("players":[{"id":"0"},{"id":"1"},{"id":"2"},{"id":"3"}]})");
  welcome.get("room").get<picojson::object>()["omc"] = limits;
  node.room->Frame(welcome, {});
  for (uint8_t i = 1; i <= 3; ++i)
  {
    const bool direct = i > relays;
    node.room->Answer(i, direct ? node.direct[i].Link() : omc_link{});
    auto msg = Parse(R"({"t":"msg","d":{"to":"0","k":"relay","v":"1"}})");
    msg.get<picojson::object>()["from"] = Json(std::to_string(i));
    node.room->Frame(msg, {});
    auto& d = msg.get("d").get<picojson::object>();
    d["k"] = Json("link");
    d["v"] = Json(direct ? "yes" : "no");
    node.room->Frame(msg, {});
  }
  ASSERT_TRUE(node.room->Start(&node.cb));
}

TEST(OmcMesh, AnnouncedBudgetIsSharedOnlyByRelayLinks)
{
  const auto check = [](const Json& limits, int relays, int budget) {
    SCOPED_TRACE(limits.serialize());
    SCOPED_TRACE(relays);
    Node node;
    ASSERT_NO_FATAL_FAILURE(OpenPacedRoom(node, relays, limits));
    const int per_link = budget / relays;
    const auto step = std::chrono::microseconds(1000000 / per_link);
    for (int tick = 0; tick < per_link; ++tick)
    {
      for (uint8_t i = 1; i <= relays; ++i)
        node.session.Send(node.cb, 0, i);
      node.room->Tick(MeshRoom::Time{} + tick * step);
    }
    const auto expected = size_t(relays * per_link);
    ASSERT_EQ(node.sent.size(), expected);
    for (uint8_t i = 1; i <= relays; ++i)
      node.session.Send(node.cb, 0, i);
    node.room->Tick(MeshRoom::Time{} + 1s - 1us);
    EXPECT_EQ(node.sent.size(), expected);
    node.room->Tick(MeshRoom::Time{} + 1s);
    EXPECT_EQ(node.sent.size(), expected + relays);
  };
  for (int relays : {1, 2, 3})
    check(Parse(R"({"fps":450,"bps":983040})"), relays, 405);
  check(Parse(R"({"fps":150})"), 3, 135);
  check(Parse(R"({"chars":2048})"), 3, 150);
  check(Parse(R"({"fps":-1,"bps":"invalid"})"), 3, 150);
}

TEST(OmcMesh, ByteBudgetKeepsOnlyTheNewestInputUpdate)
{
  Node node;
  // One complete 47-byte packet fits in 108 bytes on the wire. Two don't.
  ASSERT_NO_FATAL_FAILURE(OpenPacedRoom(node, 1, Parse(R"({"fps":450,"bps":120})")));
  const auto input = [&node](uint8_t number) {
    Bytes packet(47);
    std::memcpy(packet.data(), "OMC1", 4);
    packet[5] = 32;
    packet[19] = packet[29] = number;
    packet[25] = packet[38] = 1;
    node.cb.send(node.cb.ctx, 1, packet.data(), packet.size());
    return Json(Base64(packet));
  };
  const auto first = input(1);
  node.room->Tick({});
  input(2);
  node.room->Tick(MeshRoom::Time{} + 10ms);
  input(3);
  const auto newest = input(4);
  node.room->Tick(MeshRoom::Time{} + 20ms);
  ASSERT_EQ(node.sent.size(), 1u);
  EXPECT_EQ(node.sent.front().get("d"), first);
  node.room->Tick(MeshRoom::Time{} + 1s);
  ASSERT_EQ(node.sent.size(), 2u);
  EXPECT_EQ(node.sent.back().get("d"), newest);
  node.room->Tick(MeshRoom::Time{} + 2s);
  EXPECT_EQ(node.sent.size(), 2u);
}

TEST(OmcMesh, Loopback)
{
  RunLoopback(false);
}

TEST(OmcMesh, QuitAfterSaturatedTick)
{
  RunLoopback(true);
}

TEST(OmcMesh, WrongConnectionAndTargetCannotCompleteHandshake)
{
  MeshRoom::Time now{};
  MeshRoom room({"a", "b", "c"}, 0, now, [](std::string_view) { return 0; });
  room.Frame(Parse(R"({"t":"welcome","me":"a","room":{"omc":{"fps":150}},
                     "players":[{"id":"a"},{"id":"b"},{"id":"c"}]})"), now);
  room.Answer(1, {});
  room.Answer(2, {});
  room.Frame(Parse(R"({"t":"msg","from":"x","d":{"to":"a","k":"link","v":"no"}})"), now);
  room.Frame(Parse(R"({"t":"msg","from":"b","d":{"to":"c","k":"link","v":"no"}})"), now);
  room.Frame(Parse(R"({"t":"msg","from":"c","d":{"to":"a","k":"link","v":"no"}})"), now);
  room.Frame(Parse(R"({"t":"msg","from":"b","d":{"to":"a","k":"relay","v":"1"}})"), now);
  room.Frame(Parse(R"({"t":"msg","from":"c","d":{"to":"a","k":"relay","v":"1"}})"), now);
  EXPECT_FALSE(room.Ready());
  room.Frame(Parse(R"({"t":"msg","from":"b","d":{"to":"a","k":"link","v":"no"}})"), now);
  EXPECT_TRUE(room.Ready());
  room.Frame(Parse(R"({"t":"leave","players":[{"id":"a"},{"id":"c"}]})"), now);
  EXPECT_TRUE(room.Voided());
}

TEST(OmcMesh, ClosedDirectCandidateCannotBecomeAWorkingLink)
{
  MeshRoom::Time now{};
  MeshRoom room({"a", "b", "c"}, 0, now, [](std::string_view) { return 0; });
  room.Frame(Parse(R"({"t":"welcome","me":"a","players":[{"id":"b"},{"id":"c"}]})"), now);
  Pipe pipe;
  room.Answer(1, pipe.Link());
  room.Closed(1);
  EXPECT_FALSE(room.Voided());
  room.Frame(Parse(R"({"t":"msg","from":"b","d":{"to":"a","k":"link","v":"yes"}})"), now);
  EXPECT_TRUE(room.Voided());
}

TEST(OmcMesh, MissingPeerHasOwnDeadline)
{
  MeshRoom::Time now{};
  MeshRoom room({"a", "b", "c"}, 0, now, [](std::string_view) { return 0; });
  room.Frame(Parse(R"({"t":"welcome","me":"a","players":[{"id":"a"},{"id":"b"}]})"), now);
  Pipe pipe;
  room.Answer(1, pipe.Link());
  room.Frame(Parse(R"({"t":"msg","from":"b","d":{"to":"a","k":"link","v":"yes"}})"), now);
  room.Tick(now + 59s);
  EXPECT_FALSE(room.Voided());
  room.Tick(now + 61s);
  EXPECT_TRUE(room.Voided());
}
}  // namespace OmcMeshTests
