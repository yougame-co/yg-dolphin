// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// HELLO compatibility between Orca's OMC0 fork (Core/Omc/OMC0/session.c) and the omc kit as vendored here
// (Externals/omc/src/session.c, the code the native P+ clients on prod were built from). The kit reads HELLO
// field 10 as its engine release and leaves a peer whose field 10 differs ("engine-release"). Orca 0.9.66
// sent field 10 = 00 00 00 01 (suggestions offered) and played the kits; 0.9.67/0.9.68 sent 00 00 00 03 with
// time sync v2 and were refused. Orca now keeps field 10 as 0.9.66 sent it and offers its feature mask in
// HELLO field 19 (omc docs/WIRE.md, OMC #151), where each side skips the bits it does not know.

#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/Omc/OMC0/session.h"
#include "omc/hash.h"
#include "omc/session.h"

namespace
{
constexpr u8 SECRET[16] = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6};
constexpr u8 FP[32] = {7};
constexpr u8 T_HELLO = 1;
constexpr int HEAD = 24, MAC = 8;

enum class HelloMode
{
  Current,
  Legacy0966,   // No field 19.
  Duplicate19,
  Short19,
  Field19Only,  // Model a feature-aware kit that neither sends nor reads field 10 as an offer.
};

struct Seat
{
  bool kit = false;
  omc0_session* orca = nullptr;
  omc_session* omc = nullptr;
  Seat* peer = nullptr;
  std::deque<std::vector<u8>> inbox;
  std::vector<u8> hello;  // the first HELLO this seat sent
  bool connected = false;
  bool setup = false;   // an Orca seat that got the host's SETUP
  std::string refused;  // REJECTED's or LEFT's text
  HelloMode mode = HelloMode::Current;
  std::optional<std::vector<u8>> field10;
};

// Replace or omit a field in a test HELLO, then sign the packet again.
std::vector<u8> RewriteField(std::vector<u8> hello, u8 field_id,
                             const std::optional<std::vector<u8>>& bytes = std::nullopt,
                             int copies = 1)
{
  size_t at = HEAD + 4;
  const size_t end = hello.size() - MAC;
  bool found = false;
  while (at + 5 <= end && hello[at])
  {
    const u32 len = static_cast<u32>(hello[at + 1]) << 24 | static_cast<u32>(hello[at + 2]) << 16 |
                    static_cast<u32>(hello[at + 3]) << 8 | hello[at + 4];
    if (at + 5 + len > end)
      break;
    if (hello[at] == field_id)
    {
      found = true;
      auto pos = hello.erase(hello.begin() + at, hello.begin() + at + 5 + len);
      if (bytes)
      {
        const u32 n = static_cast<u32>(bytes->size());
        std::vector<u8> field{field_id, static_cast<u8>(n >> 24), static_cast<u8>(n >> 16),
                              static_cast<u8>(n >> 8), static_cast<u8>(n)};
        field.insert(field.end(), bytes->begin(), bytes->end());
        for (int i = 0; i < copies; ++i)
          pos = hello.insert(pos, field.begin(), field.end());
      }
      break;
    }
    at += 5 + len;
  }
  if (bytes && !found)
    ADD_FAILURE() << "missing HELLO field " << static_cast<int>(field_id);
  hello.resize(hello.size() - MAC);
  u8 key[32], mac[32];
  omc_hmac_sha256(SECRET, sizeof SECRET, "omc key", 7, key);
  omc_hmac_sha256(key, sizeof key, hello.data(), hello.size(), mac);
  hello.insert(hello.end(), mac, mac + MAC);
  return hello;
}

void Send(void* ctx, const void* p, size_t n)
{
  Seat* const from = static_cast<Seat*>(ctx);
  const u8* const b = static_cast<const u8*>(p);
  std::vector<u8> packet(b, b + n);
  if (n > HEAD + MAC && b[5] == T_HELLO)
  {
    if (from->mode == HelloMode::Legacy0966)
      packet = RewriteField(std::move(packet), OMC0_HELLO_FEATURES);
    if (from->mode == HelloMode::Duplicate19)
      packet = RewriteField(std::move(packet), OMC0_HELLO_FEATURES, std::vector<u8>{0, 0, 0, 7}, 2);
    if (from->mode == HelloMode::Short19)
      packet = RewriteField(std::move(packet), OMC0_HELLO_FEATURES, std::vector<u8>{7});
    if (from->field10)
      packet = RewriteField(std::move(packet), 10, from->field10);
    if (from->mode == HelloMode::Field19Only)
      packet = RewriteField(std::move(packet), 10);
    if (from->hello.empty())
      from->hello = packet;
    // Keep the actual transmitted bytes above, but deny the kit reader Orca's field 10 fallback.
    if (from->peer->mode == HelloMode::Field19Only)
      packet = RewriteField(std::move(packet), 10);
  }
  from->peer->inbox.push_back(std::move(packet));
}

struct Options
{
  bool suggest = true;
  bool timesync2 = true;
  HelloMode mode = HelloMode::Current;
  bool no_pause = false;
};

Options Legacy0966(bool suggest = true)
{
  return {suggest, false, HelloMode::Legacy0966};
}

void OpenOrca(Seat& s, bool host, const Options& o)
{
  s.mode = o.mode;
  omc0_config c{};
  c.host = host;
  c.secret = SECRET, c.secret_len = sizeof SECRET;
  c.profile = "test@0", c.build = "orca", c.name = "orca";
  c.input_bytes = 4, c.first_frame = 100, c.hash_every = 10, c.frame_us = 16683;
  c.delay = 1, c.max_prediction = 8;
  c.send = Send, c.ctx = &s;
  c.suggest = o.suggest;
  c.timesync2 = o.timesync2;
  c.no_pause = o.no_pause;
  s.orca = omc0_session_new(&c);
  ASSERT_NE(s.orca, nullptr);
  ASSERT_EQ(omc0_offer_mode(s.orca, "m", FP), 0);
}

// `release`: the kit's engine release ("" = unknown, as an unset OMC_ENGINE_RELEASE).
void OpenKit(Seat& s, bool host, const char* release, bool no_pause = false)
{
  omc_config c{};
  c.struct_size = static_cast<u32>(omc_sizeof_config_v3());
  c.host = host;
  c.secret = SECRET, c.secret_len = sizeof SECRET;
  c.profile = "test@0", c.build = "kit", c.name = "kit";
  c.input_bytes = 4, c.first_frame = 100, c.hash_every = 10, c.frame_us = 16683;
  c.delay = 1, c.max_prediction = 8;
  c.send = Send, c.ctx = &s;
  c.equiv = "";
  c.engine_release = release;
  s.kit = true;
  s.omc = omc_session_new(&c);
  ASSERT_NE(s.omc, nullptr);
  ASSERT_EQ(omc_offer_mode(s.omc, "m", FP), 0);
  if (no_pause)
    ASSERT_EQ(omc_offer_no_pause(s.omc), 0);
}

void Pump(Seat& s, u64 now)
{
  while (!s.inbox.empty())
  {
    const auto& p = s.inbox.front();
    if (s.kit)
      omc_receive(s.omc, p.data(), p.size(), now);
    else
      omc0_receive(s.orca, p.data(), p.size(), now);
    s.inbox.pop_front();
  }
  int n = 0;
  if (s.kit)
  {
    for (const omc_event* e = omc_update(s.omc, now, &n); n--; ++e)
    {
      if (e->type == OMC_CONNECTED)
        s.connected = true;
      if (e->type == OMC_REJECTED || e->type == OMC_LEFT)
        s.refused = e->text ? e->text : "?";
    }
  }
  else
  {
    for (const omc0_event* e = omc0_update(s.orca, now, &n); n--; ++e)
    {
      if (e->type == OMC0_CONNECTED)
        s.connected = true;
      if (e->type == OMC0_SETUP)
        s.setup = true;
      if (e->type == OMC0_REJECTED || e->type == OMC0_LEFT)
        s.refused = e->text ? e->text : "?";
    }
  }
}

// Plays the two seats' HELLOs to each other until both connected, or one refused.
void Meet(Seat& a, Seat& b)
{
  a.peer = &b, b.peer = &a;
  for (int tick = 0; tick < 200 && !(a.connected && b.connected) && a.refused.empty() && b.refused.empty();
       ++tick)
  {
    const u64 now = 1000000 + static_cast<u64>(tick) * 16683;
    Pump(a, now);
    Pump(b, now);
  }
}

void Close(Seat& s)
{
  if (s.orca)
    omc0_session_free(s.orca);
  if (s.omc)
    omc_session_free(s.omc);
  s.orca = nullptr, s.omc = nullptr;
}

// HELLO's fields (after the control message's 4-byte sequence number): key -> value, in order.
std::vector<std::pair<int, std::vector<u8>>> Fields(const std::vector<u8>& packet)
{
  std::vector<std::pair<int, std::vector<u8>>> out;
  if (packet.size() < HEAD + 4 + MAC)
    return out;
  size_t at = HEAD + 4;
  const size_t end = packet.size() - MAC;
  while (at + 5 <= end && packet[at])
  {
    const u32 len = static_cast<u32>(packet[at + 1]) << 24 | static_cast<u32>(packet[at + 2]) << 16 |
                    static_cast<u32>(packet[at + 3]) << 8 | packet[at + 4];
    if (at + 5 + len > end)
      break;
    out.emplace_back(packet[at], std::vector<u8>(packet.begin() + at + 5, packet.begin() + at + 5 + len));
    at += 5 + len;
  }
  return out;
}
// Field 10's bytes, or "absent".
std::string Field10(const std::vector<u8>& hello)
{
  for (const auto& [k, v] : Fields(hello))
  {
    if (k != 10)
      continue;
    std::string out;
    for (u8 x : v)
      out += (out.empty() ? "" : " ") + std::to_string(x);
    return out;
  }
  return "absent";
}

struct Verdict
{
  bool orca_connected = false, kit_connected = false;
  std::string orca_refused, kit_refused;
  std::string field10;
  std::vector<std::pair<int, std::vector<u8>>> fields;
  bool operator==(const Verdict& o) const
  {
    return orca_connected == o.orca_connected && kit_connected == o.kit_connected &&
           orca_refused == o.orca_refused && kit_refused == o.kit_refused;
  }
};

Verdict OrcaMeetsKit(const char* release, bool host_orca, const Options& o)
{
  Seat orca, kit;
  OpenOrca(orca, host_orca, o);
  OpenKit(kit, !host_orca, release);
  Meet(orca, kit);
  Verdict v{orca.connected, kit.connected, orca.refused, kit.refused, Field10(orca.hello), Fields(orca.hello)};
  Close(orca), Close(kit);
  return v;
}

std::string Describe(const char* release, bool host_orca, const Options& o)
{
  return std::string("kit release '") + release + "', Orca " + (host_orca ? "host" : "guest") +
         ", suggest " + (o.suggest ? "on" : "off") + ", v2 " + (o.timesync2 ? "on" : "off");
}
}  // namespace

// What the vendored kit's check (on_hello, HELLO field 10: the exact bytes of its engine release, a visible ASCII
// string) makes of Orca. Any field 10 Orca sends is four binary bytes, 00 00 00 0x: never a kit's release. A kit
// whose own release is unknown reads it as Orca's old feature offer and admits Orca (omc 3c84bba; 8c7818c refused
// it). A kit with a release set refuses Orca, with field 10 or without.
TEST(OmcHelloCompat, VendoredKitAdmitsOrcaOnlyWithoutAReleaseOfItsOwn)
{
  for (const bool host_orca : {true, false})
  {
    const Options with10 = Legacy0966(), without10 = Legacy0966(false);
    const Verdict offered = OrcaMeetsKit("", host_orca, with10);
    EXPECT_EQ(offered.field10, "0 0 0 1");
    EXPECT_TRUE(offered.kit_connected && offered.orca_connected) << Describe("", host_orca, with10);
    const Verdict refused = OrcaMeetsKit("1", host_orca, with10);
    EXPECT_FALSE(refused.kit_connected) << Describe("1", host_orca, with10);
    EXPECT_EQ(refused.kit_refused, OMC_ENGINE_MISMATCH) << Describe("1", host_orca, with10);
    const Verdict unknown = OrcaMeetsKit("", host_orca, without10);
    EXPECT_EQ(unknown.field10, "absent");
    EXPECT_TRUE(unknown.kit_connected && unknown.orca_connected) << Describe("", host_orca, without10);
    const Verdict known = OrcaMeetsKit("1", host_orca, without10);
    EXPECT_EQ(known.kit_refused, OMC_ENGINE_MISMATCH) << Describe("1", host_orca, without10);
  }
}

// The vendored kit must see the same field 10 and make the same admission decision as for
// 0.9.66 in both directions. Field 19, which carries the entire feature mask, does not change it.
TEST(OmcHelloCompat, KitDecidesAsFor0966)
{
  for (const char* release : {"", "1"})
    for (const bool suggest : {false, true})
      for (const bool host_orca : {true, false})
      {
        const Options old66 = Legacy0966(suggest), v2{suggest, true};
        const Verdict a = OrcaMeetsKit(release, host_orca, old66), b = OrcaMeetsKit(release, host_orca, v2);
        EXPECT_EQ(b.field10, suggest ? "0 0 0 1" : "absent") << Describe(release, host_orca, v2);
        EXPECT_EQ(a.field10, b.field10) << Describe(release, host_orca, v2);
        EXPECT_TRUE(a == b) << Describe(release, host_orca, v2) << ": kit '" << b.kit_refused << "' vs 0.9.66 '"
                            << a.kit_refused << "'";
        // Field 19 is last, four bytes, the whole mask. 0.9.66's HELLO had none.
        ASSERT_FALSE(b.fields.empty());
        EXPECT_EQ(b.fields.back().first, OMC0_HELLO_FEATURES);
        EXPECT_EQ(b.fields.back().second,
                  (std::vector<u8>{0, 0, 0, static_cast<u8>(OMC0_FEAT_TIMESYNC2 | (suggest ? OMC0_FEAT_SUGGEST : 0))}));
        for (const auto& [k, value] : a.fields)
          EXPECT_NE(k, OMC0_HELLO_FEATURES);
      }
}

// The case that matters for the kits on prod: a kit without a release admits Orca with suggestions off, v2 on or
// off, Orca host or guest, and no side leaves for "engine-release". Today's code (field 10 00 00 00 02) fails it.
TEST(OmcHelloCompat, AKitWithoutAReleaseAdmitsOrca)
{
  for (const bool v2 : {false, true})
    for (const bool host_orca : {true, false})
    {
      const Options o{false, v2};
      const Verdict v = OrcaMeetsKit("", host_orca, o);
      EXPECT_TRUE(v.kit_connected && v.orca_connected) << Describe("", host_orca, o);
      EXPECT_EQ(v.kit_refused, "") << Describe("", host_orca, o);
      EXPECT_EQ(v.orca_refused, "") << Describe("", host_orca, o);
    }
}

namespace
{
struct OrcaPair
{
  omc0_timesync2 a{}, b{};
  bool connected = false;
};

OrcaPair MeetOrca(const Options& host, const Options& guest)
{
  Seat a, b;
  OpenOrca(a, true, host);
  OpenOrca(b, false, guest);
  Meet(a, b);
  OrcaPair p;
  p.connected = a.connected && b.connected && a.refused.empty() && b.refused.empty();
  omc0_get_timesync2(a.orca, &p.a);
  omc0_get_timesync2(b.orca, &p.b);
  Close(a), Close(b);
  return p;
}
}  // namespace

// Orca and Orca, both offering v2 (field 19): v2 on, both sides.
TEST(OmcHelloCompat, OrcaPairStillNegotiatesV2)
{
  for (const bool suggest : {false, true})
  {
    const OrcaPair p = MeetOrca({suggest, true}, {suggest, true});
    EXPECT_TRUE(p.connected);
    EXPECT_TRUE(p.a.negotiated && p.b.negotiated) << suggest;
  }
}

// A 0.9.66 peer (field 10 = 1, no field 19) connects without v2, either side hosting.
TEST(OmcHelloCompat, A0966PeerIsAdmittedWithoutV2)
{
  for (const bool host_new : {true, false})
  {
    const Options now{true, true}, old66 = Legacy0966();
    const OrcaPair p = host_new ? MeetOrca(now, old66) : MeetOrca(old66, now);
    EXPECT_TRUE(p.connected) << host_new;
    EXPECT_FALSE(p.a.negotiated || p.b.negotiated) << host_new;
  }
}

// The rule (omc0_features_agreed): with their field 19, the intersection of the two masks, and their field 10
// never counts; without it, their field 10 may offer suggestions only, as 0.9.66 read it. 0.9.67/0.9.68 sent
// v2's bit in field 10 and no field 19: never v2.
TEST(OmcHelloCompat, FeaturesAgreed)
{
  constexpr u32 S = OMC0_FEAT_SUGGEST, V = OMC0_FEAT_TIMESYNC2;
  EXPECT_EQ(omc0_features_agreed(S | V, 1, S | V, S), S | V);  // a new Orca
  EXPECT_EQ(omc0_features_agreed(S | V, 1, V, S), V);          // its field 10 doesn't count
  EXPECT_EQ(omc0_features_agreed(S | V, 1, 0, S | V), 0u);
  EXPECT_EQ(omc0_features_agreed(S, 1, S | V, 0), S);         // we don't offer v2
  EXPECT_EQ(omc0_features_agreed(S | V, 0, 0, S), S);         // 0.9.66
  EXPECT_EQ(omc0_features_agreed(S | V, 0, 0, S | V), S);     // 0.9.67/0.9.68: never v2 without 19
  EXPECT_EQ(omc0_features_agreed(V, 0, 0, S | V), 0u);
  EXPECT_EQ(omc0_features_agreed(S | V, 0, 0, 0), 0u);        // a kit without field 10
  EXPECT_EQ(omc0_features_agreed(0, 1, S | V, S | V), 0u);    // we offer nothing
}

namespace
{
std::vector<u8> Text(const char* s)
{
  return std::vector<u8>(s, s + std::strlen(s));
}

std::string Hex(const std::vector<u8>& bytes)
{
  std::string out;
  for (u8 x : bytes)
    out += (out.empty() ? "" : " ") + std::to_string(x);
  return "field 10 [" + out + "]";
}

void SetUpMatch(Seat& host, Seat& guest)
{
  static const u8 setup[8] = {0, 0, 0, 7, 0, 0, 0, 99};
  EXPECT_EQ(omc0_setup(host.orca, setup, sizeof setup, 1, 2), 0);
  for (int tick = 0; tick < 30 && !guest.setup; ++tick)
  {
    const u64 now = 5000000 + static_cast<u64>(tick) * 16683;
    Pump(host, now);
    Pump(guest, now);
  }
  EXPECT_TRUE(guest.setup);  // both sides set the match up, so both decided
}

bool Suggests(const Seat& seat)
{
  omc0_suggest_stats st{};
  omc0_get_suggest(seat.orca, &st);
  return st.negotiated != 0;
}

// A new Orca reads field 10 from a 0.9.66 HELLO, optionally with a different field 10 value.
bool ReaderSuggests(const std::optional<std::vector<u8>>& theirs10, bool reader_hosts)
{
  Seat reader, peer;
  OpenOrca(reader, reader_hosts, {true, true});
  OpenOrca(peer, !reader_hosts, Legacy0966());
  peer.field10 = theirs10;
  Meet(reader, peer);
  // OMC0 doesn't enforce engine releases: whatever field 10 holds, the peer is admitted.
  EXPECT_TRUE(reader.connected && peer.connected);
  EXPECT_EQ(reader.refused, "");
  for (const auto& [key, value] : Fields(peer.hello))
    EXPECT_NE(key, OMC0_HELLO_FEATURES);
  if (!theirs10)
  {
    EXPECT_EQ(Field10(peer.hello), "0 0 0 1");
  }
  SetUpMatch(reader_hosts ? reader : peer, reader_hosts ? peer : reader);
  const bool agreed = Suggests(reader);
  Close(reader), Close(peer);
  return agreed;
}
}  // namespace

TEST(OmcHelloCompat, SuggestionsAloneAgreeWithAField19OnlyKit)
{
  for (const bool orca_hosts : {true, false})
  {
    SCOPED_TRACE(orca_hosts ? "Orca hosts" : "kit hosts");
    Seat orca, kit;
    OpenOrca(orca, orca_hosts, {true, false});
    OpenOrca(kit, !orca_hosts, {true, false, HelloMode::Field19Only});
    Meet(orca, kit);
    EXPECT_TRUE(orca.connected && kit.connected);
    EXPECT_EQ(Field10(orca.hello), "0 0 0 1");
    EXPECT_EQ(Field10(kit.hello), "absent");
    const auto fields = Fields(orca.hello);
    ASSERT_FALSE(fields.empty());
    EXPECT_EQ(fields.back().first, OMC0_HELLO_FEATURES);
    EXPECT_EQ(fields.back().second, (std::vector<u8>{0, 0, 0, OMC0_FEAT_SUGGEST}));
    SetUpMatch(orca_hosts ? orca : kit, orca_hosts ? kit : orca);
    EXPECT_TRUE(Suggests(orca));
    EXPECT_TRUE(Suggests(kit));
    Close(orca), Close(kit);
  }
}

TEST(OmcHelloCompat, NoFeaturesOmitsField19)
{
  for (const bool orca_hosts : {true, false})
  {
    const Verdict v = OrcaMeetsKit("", orca_hosts, {false, false});
    EXPECT_TRUE(v.orca_connected && v.kit_connected);
    EXPECT_EQ(v.field10, "absent");
    for (const auto& [key, value] : v.fields)
      EXPECT_NE(key, OMC0_HELLO_FEATURES);
  }
}

TEST(OmcHelloCompat, A0966HelloOffersSuggestionsThroughField10)
{
  for (const bool reader_hosts : {true, false})
    EXPECT_TRUE(ReaderSuggests(std::nullopt, reader_hosts)) << reader_hosts;
}

// libomc #150: a peer's HELLO field 10 is a feature mask only as Orca sends it, exactly 4 bytes whose first is NUL.
// 0.9.66's 00 00 00 01 and 0.9.67/0.9.68's 00 00 00 03 offer suggestions; v2's bit alone offers nothing.
TEST(OmcHelloCompat, AFourByteMaskWithANulFirstIsRead)
{
  for (const bool reader_hosts : {true, false})
  {
    SCOPED_TRACE(reader_hosts ? "reader hosts" : "reader is the guest");
    EXPECT_TRUE(ReaderSuggests(std::vector<u8>{0, 0, 0, 1}, reader_hosts));
    EXPECT_TRUE(ReaderSuggests(std::vector<u8>{0, 0, 0, 3}, reader_hosts));
    EXPECT_FALSE(ReaderSuggests(std::vector<u8>{0, 0, 0, 2}, reader_hosts));
  }
}

// Anything else in field 10 is a peer's text engine release (the kits'). OMC0 doesn't enforce releases, so it is
// ignored: the peer is admitted and never offers suggestions. Field 10 used to be read as a big-endian number of
// any length, so a release ending in an odd byte ("2025", "0.9.67", "1") turned suggestions on.
TEST(OmcHelloCompat, ATextReleaseInField10IsIgnored)
{
  for (const bool reader_hosts : {true, false})
  {
    SCOPED_TRACE(reader_hosts ? "reader hosts" : "reader is the guest");
    for (const char* release : {"2026", "0.9.68", "2025", "0.9.67", "1"})
      EXPECT_FALSE(ReaderSuggests(Text(release), reader_hosts)) << "release '" << release << "'";
    // Not 4 bytes, or a first byte that isn't NUL: not a mask either.
    for (const std::vector<u8>& other : {std::vector<u8>{0, 0, 1}, std::vector<u8>{0, 0, 0, 0, 1},
                                         std::vector<u8>{1, 0, 0, 1}, std::vector<u8>{}})
      EXPECT_FALSE(ReaderSuggests(other, reader_hosts)) << Hex(other);
  }
}

// The shared-queue no-pause offer, against the vendored library's own reading of it.
TEST(OmcHelloCompat, NoPauseTakesTwoOffers)
{
  for (const bool orca_hosts : {true, false})
    for (const bool orca_offers : {true, false})
      for (const bool kit_offers : {true, false})
      {
        SCOPED_TRACE(orca_hosts);
        SCOPED_TRACE(orca_offers);
        SCOPED_TRACE(kit_offers);
        Seat orca, kit;
        OpenOrca(orca, orca_hosts, {true, true, HelloMode::Current, orca_offers});
        OpenKit(kit, !orca_hosts, "", kit_offers);
        Meet(orca, kit);
        ASSERT_TRUE(orca.connected && kit.connected);
        EXPECT_EQ(Field10(orca.hello), "0 0 0 1");
        const auto fields = Fields(orca.hello);
        ASSERT_FALSE(fields.empty());
        EXPECT_EQ(fields.back().first, OMC0_HELLO_FEATURES);
        EXPECT_EQ(fields.back().second,
                  (std::vector<u8>{0, 0, 0, static_cast<u8>(orca_offers ? 7 : 3)}));
        omc0_peer_info info{};
        ASSERT_EQ(omc0_peer(orca.orca, &info), 0);
        EXPECT_EQ(info.no_pause != 0, orca_offers && kit_offers);
        EXPECT_EQ(omc_no_pause(kit.omc) != 0, orca_offers && kit_offers);
        Close(orca), Close(kit);
      }
}

TEST(OmcHelloCompat, LayoutsRequireTwoField19OffersInEitherDirection)
{
  for (const bool host : {false, true})
    for (const bool remote : {false, true})
    {
      Seat current, peer;
      OpenOrca(current, host, {});
      OpenOrca(peer, !host, {});
      ASSERT_EQ(omc0_offer_pad_layouts(current.orca), 0);
      if (remote)
        ASSERT_EQ(omc0_offer_pad_layouts(peer.orca), 0);
      EXPECT_FALSE(omc0_pad_layouts(current.orca));
      Meet(current, peer);
      ASSERT_TRUE(current.connected && peer.connected);
      EXPECT_EQ(omc0_pad_layouts(current.orca) != 0, remote);
      EXPECT_EQ(omc0_pad_layouts(peer.orca) != 0, remote);
      EXPECT_EQ(Field10(current.hello), "0 0 0 1");
      EXPECT_NE(omc0_offer_pad_layouts(current.orca), 0);
      Close(current), Close(peer);
    }
  EXPECT_EQ(omc0_features_agreed(64, 0, 0, 64), 0u);
  EXPECT_EQ(omc0_features_agreed(64, 1, 64, 0), 64u);
}

TEST(OmcHelloCompat, StartMemoryNeedsTwoField19OffersBeforeLoading)
{
  for (const bool host : {false, true})
    for (const bool ours : {false, true})
      for (const bool theirs : {false, true})
      {
        Seat orca, kit;
        OpenOrca(orca, host, {true, true, HelloMode::Current, true});
        OpenKit(kit, !host, "", true);
        if (ours)
          ASSERT_EQ(omc0_offer_start_memory(orca.orca), 0);
        if (theirs)
          ASSERT_EQ(omc_offer_start_memory(kit.omc), 0);
        EXPECT_FALSE(omc0_start_memory(orca.orca));
        Meet(orca, kit);
        ASSERT_TRUE(orca.connected && kit.connected);
        EXPECT_EQ(Field10(orca.hello), "0 0 0 1");
        const auto fields = Fields(orca.hello);
        ASSERT_FALSE(fields.empty());
        EXPECT_EQ(fields.back().first, OMC0_HELLO_FEATURES);
        EXPECT_EQ(fields.back().second,
                  (std::vector<u8>{0, 0, 0, static_cast<u8>(ours ? 135 : 7)}));
        EXPECT_EQ(omc0_start_memory(orca.orca) != 0, ours && theirs);
        EXPECT_EQ(omc_start_memory(kit.omc) != 0, ours && theirs);
        EXPECT_NE(omc0_offer_start_memory(orca.orca), 0);
        Close(orca), Close(kit);
      }
  EXPECT_EQ(omc0_features_agreed(128, 0, 0, 128), 0u);
  EXPECT_EQ(omc0_features_agreed(128, 1, 32, 128), 0u);
  EXPECT_EQ(omc0_features_agreed(127, 1, 128, 0), 0u);
}

TEST(OmcHelloCompat, FountainNeedsTwoOffersAndNeitherSkipBit)
{
  for (const bool host : {false, true})
    for (const bool ours : {false, true})
      for (const bool theirs : {false, true})
      {
        Seat orca, kit;
        OpenOrca(orca, host, {true, true, HelloMode::Current, true});
        OpenKit(kit, !host, "", true);
        if (ours)
          ASSERT_EQ(omc0_offer_stage_hazards(orca.orca), 0);
        if (theirs)
          ASSERT_EQ(omc_offer_stage_hazards(kit.omc), 0);
        EXPECT_FALSE(omc0_stage_hazards(orca.orca));
        Meet(orca, kit);
        ASSERT_TRUE(orca.connected && kit.connected);
        EXPECT_EQ(Field10(orca.hello), "0 0 0 1");
        const auto fields = Fields(orca.hello);
        ASSERT_FALSE(fields.empty());
        EXPECT_EQ(fields.back().first, OMC0_HELLO_FEATURES);
        EXPECT_EQ(fields.back().second,
                  (std::vector<u8>{0, 0, 0, static_cast<u8>(ours ? 23 : 7)}));
        EXPECT_EQ(omc0_stage_hazards(orca.orca) != 0, ours && theirs);
        EXPECT_EQ(omc_stage_hazards(kit.omc) != 0, ours && theirs);
        EXPECT_NE(omc0_offer_stage_hazards(orca.orca), 0);
        Close(orca), Close(kit);
      }
  EXPECT_EQ(omc0_features_agreed(23, 1, 8 | 32, 0), 0u);
  EXPECT_EQ(omc0_features_agreed(23, 1, 8 | 16 | 32, 0), 16u);
  EXPECT_EQ(omc0_features_agreed(23, 0, 0, 16), 0u);
}

TEST(OmcHelloCompat, FountainStaysOffWithAnOlderOrca)
{
  for (const auto mode : {HelloMode::Current, HelloMode::Legacy0966})
  {
    Seat reader, older;
    OpenOrca(reader, false, {});
    OpenOrca(older, true, {true, false, mode});
    ASSERT_EQ(omc0_offer_stage_hazards(reader.orca), 0);
    Meet(reader, older);
    EXPECT_TRUE(reader.connected && older.connected);
    EXPECT_FALSE(omc0_stage_hazards(reader.orca));
    EXPECT_FALSE(omc0_stage_hazards(older.orca));
    Close(reader), Close(older);
  }
}

// A field 19 that is missing, sent twice or not four bytes offers nothing.
TEST(OmcHelloCompat, NoPauseNeedsOneWellFormedMask)
{
  for (const auto mode : {HelloMode::Current, HelloMode::Legacy0966, HelloMode::Duplicate19, HelloMode::Short19})
  {
    SCOPED_TRACE(static_cast<int>(mode));
    Seat reader, peer;
    OpenOrca(reader, true, {true, true, HelloMode::Current, true});
    OpenOrca(peer, false, {true, true, mode, true});
    Meet(reader, peer);
    EXPECT_TRUE(reader.connected && peer.connected);
    omc0_peer_info info{};
    ASSERT_EQ(omc0_peer(reader.orca, &info), 0);
    EXPECT_EQ(info.no_pause != 0, mode == HelloMode::Current);
    omc0_timesync2 v2{};
    omc0_get_timesync2(reader.orca, &v2);
    EXPECT_EQ(v2.negotiated != 0, mode == HelloMode::Current);
    Close(reader), Close(peer);
  }
}
