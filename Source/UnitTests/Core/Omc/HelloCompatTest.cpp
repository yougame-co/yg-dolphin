// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// HELLO compatibility between Orca's OMC0 fork (Core/Omc/OMC0/session.c) and the omc kit as vendored here
// (Externals/omc/src/session.c, the code the native P+ clients on prod were built from). The kit reads HELLO
// field 10 as its engine release and leaves a peer whose field 10 differs ("engine-release"). Orca 0.9.66
// sent field 10 = 00 00 00 01 (suggestions offered) and played the kits; 0.9.67/0.9.68 sent 00 00 00 03 with
// time sync v2 and were refused. Orca now keeps field 10 as 0.9.66 sent it and offers its feature mask in
// HELLO field 19 (omc docs/WIRE.md, OMC #151), which the kit skips.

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
  // When set, every HELLO this seat sends carries these bytes as field 10 instead, signed again: a peer that sends
  // them.
  std::optional<std::vector<u8>> field10;
};

// `hello` with field 10's value replaced by `bytes` and its MAC made again with the session key (HMAC-SHA256 of
// "omc key" under the secret), as the session itself signs a packet.
std::vector<u8> WithField10(std::vector<u8> hello, const std::vector<u8>& bytes)
{
  size_t at = HEAD + 4;
  const size_t end = hello.size() - MAC;
  bool found = false;
  while (!found && at + 5 <= end && hello[at])
  {
    const u32 len = static_cast<u32>(hello[at + 1]) << 24 | static_cast<u32>(hello[at + 2]) << 16 |
                    static_cast<u32>(hello[at + 3]) << 8 | hello[at + 4];
    if (at + 5 + len > end)
      break;
    if (hello[at] == 10)
    {
      const u32 n = static_cast<u32>(bytes.size());
      std::vector<u8> field{10, static_cast<u8>(n >> 24), static_cast<u8>(n >> 16), static_cast<u8>(n >> 8),
                            static_cast<u8>(n)};
      field.insert(field.end(), bytes.begin(), bytes.end());
      hello.erase(hello.begin() + static_cast<long>(at), hello.begin() + static_cast<long>(at + 5 + len));
      hello.insert(hello.begin() + static_cast<long>(at), field.begin(), field.end());
      found = true;
    }
    at += 5 + len;
  }
  if (!found)
    ADD_FAILURE() << "this HELLO has no field 10 to replace";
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
  if (n > HEAD + MAC && b[5] == T_HELLO && from->field10)
    packet = WithField10(std::move(packet), *from->field10);
  if (from->hello.empty() && n > HEAD + MAC && b[5] == T_HELLO)
    from->hello = packet;
  from->peer->inbox.push_back(std::move(packet));
}

struct Options
{
  bool suggest = true;
  bool timesync2 = true;
};

void OpenOrca(Seat& s, bool host, const Options& o)
{
  omc0_config c{};
  c.host = host;
  c.secret = SECRET, c.secret_len = sizeof SECRET;
  c.profile = "test@0", c.build = "orca", c.name = "orca";
  c.input_bytes = 4, c.first_frame = 100, c.hash_every = 10, c.frame_us = 16683;
  c.delay = 1, c.max_prediction = 8;
  c.send = Send, c.ctx = &s;
  c.suggest = o.suggest;
  c.timesync2 = o.timesync2;
  s.orca = omc0_session_new(&c);
  ASSERT_NE(s.orca, nullptr);
  ASSERT_EQ(omc0_offer_mode(s.orca, "m", FP), 0);
}

// `release`: the kit's engine release ("" = unknown, as an unset OMC_ENGINE_RELEASE).
void OpenKit(Seat& s, bool host, const char* release)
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
// string) makes of Orca. Any field 10 Orca sends is four binary bytes, 00 00 00 0x: never a kit's release, so the
// kit refuses it, 0.9.66's 00 00 00 01 as much as 0.9.67's 00 00 00 03. It admits Orca only when Orca sends no field
// 10 (suggestions off) and its own release is unknown; a kit with a release set refuses Orca either way.
TEST(OmcHelloCompat, VendoredKitAdmitsOnlyAHelloWithoutField10)
{
  for (const bool host_orca : {true, false})
  {
    const Options with10{true, false}, without10{false, false};  // 0.9.66 with and without suggestions
    for (const char* release : {"", "1"})
    {
      const Verdict v = OrcaMeetsKit(release, host_orca, with10);
      EXPECT_EQ(v.field10, "0 0 0 1");
      EXPECT_FALSE(v.kit_connected) << Describe(release, host_orca, with10);
      EXPECT_EQ(v.kit_refused, OMC_ENGINE_MISMATCH) << Describe(release, host_orca, with10);
    }
    const Verdict unknown = OrcaMeetsKit("", host_orca, without10);
    EXPECT_EQ(unknown.field10, "absent");
    EXPECT_TRUE(unknown.kit_connected && unknown.orca_connected) << Describe("", host_orca, without10);
    const Verdict known = OrcaMeetsKit("1", host_orca, without10);
    EXPECT_EQ(known.kit_refused, OMC_ENGINE_MISMATCH) << Describe("1", host_orca, without10);
  }
}

// The fix: whatever Orca offers, the kit sees field 10 as Orca 0.9.66 sent it (v2 off is 0.9.66's HELLO), so it
// decides exactly as it did for 0.9.66, in both directions; v2's offer is field 19, which it skips. Today's code
// failed this: v2 made field 10 00 00 00 03 (02 with suggestions off, which a kit without a release refused where it
// had admitted 0.9.66).
TEST(OmcHelloCompat, KitDecidesAsFor0966)
{
  for (const char* release : {"", "1"})
    for (const bool suggest : {false, true})
      for (const bool host_orca : {true, false})
      {
        const Options old66{suggest, false}, v2{suggest, true};
        const Verdict a = OrcaMeetsKit(release, host_orca, old66), b = OrcaMeetsKit(release, host_orca, v2);
        EXPECT_EQ(b.field10, suggest ? "0 0 0 1" : "absent") << Describe(release, host_orca, v2);
        EXPECT_EQ(a.field10, b.field10) << Describe(release, host_orca, v2);
        EXPECT_TRUE(a == b) << Describe(release, host_orca, v2) << ": kit '" << b.kit_refused << "' vs 0.9.66 '"
                            << a.kit_refused << "'";
        // Field 19 is v2's: the last field, four bytes, the whole mask. 0.9.66's HELLO had none.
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

// A 0.9.66-style peer (field 10 00 00 00 01, no field 19; here an Orca with v2 off, whose HELLO is exactly that):
// admitted, v2 off on both sides, either side hosting.
TEST(OmcHelloCompat, A0966PeerIsAdmittedWithoutV2)
{
  for (const bool host_new : {true, false})
  {
    const Options now{true, true}, old66{true, false};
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

// A reader (a new Orca, suggestions and v2 offered) meets a peer whose HELLO is 0.9.66's shape (suggestions offered,
// v2 off: field 10 and no field 19) but carries `theirs10` as field 10; the host sets a match up. Whether the reader
// turned suggestions on for that match.
bool ReaderSuggests(const std::vector<u8>& theirs10, bool reader_hosts)
{
  Seat reader, peer;
  OpenOrca(reader, reader_hosts, {true, true});
  OpenOrca(peer, !reader_hosts, {true, false});
  peer.field10 = theirs10;
  Meet(reader, peer);
  // OMC0 doesn't enforce engine releases: whatever field 10 holds, the peer is admitted.
  EXPECT_TRUE(reader.connected && peer.connected);
  EXPECT_EQ(reader.refused, "");
  Seat& host = reader_hosts ? reader : peer;
  Seat& guest = reader_hosts ? peer : reader;
  static const u8 setup[8] = {0, 0, 0, 7, 0, 0, 0, 99};
  EXPECT_EQ(omc0_setup(host.orca, setup, sizeof setup, 1, 2), 0);
  for (int tick = 0; tick < 30 && !guest.setup; ++tick)
  {
    const u64 now = 5000000 + static_cast<u64>(tick) * 16683;
    Pump(host, now);
    Pump(guest, now);
  }
  EXPECT_TRUE(guest.setup);  // both sides set the match up, so both decided
  omc0_suggest_stats st{};
  omc0_get_suggest(reader.orca, &st);
  Close(reader), Close(peer);
  return st.negotiated != 0;
}
}  // namespace

// libomc #150: a peer's HELLO field 10 is a feature mask only as Orca sends it, exactly 4 bytes whose first is NUL.
// 0.9.66's 00 00 00 01 and 0.9.67/0.9.68's 00 00 00 03 offer suggestions; v2's bit alone offers nothing.
TEST(OmcHelloCompat, AFourByteMaskWithANulFirstIsRead)
{
  for (const bool reader_hosts : {true, false})
  {
    SCOPED_TRACE(reader_hosts ? "reader hosts" : "reader is the guest");
    EXPECT_TRUE(ReaderSuggests({0, 0, 0, 1}, reader_hosts));
    EXPECT_TRUE(ReaderSuggests({0, 0, 0, 3}, reader_hosts));
    EXPECT_FALSE(ReaderSuggests({0, 0, 0, 2}, reader_hosts));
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
