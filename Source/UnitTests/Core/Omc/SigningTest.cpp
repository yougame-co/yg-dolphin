// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "Common/StringUtil.h"
#include "Core/Omc/Signing.h"
#include "Core/Omc/Mesh.h"
#include "omc/brawl_pplus0.h"
#include "omc/hash.h"
#include "Core/Omc/OMC0/session.h"

namespace
{
namespace fs = std::filesystem;
using namespace Omc;

constexpr const char* PROFILE = "toy@0";
constexpr u32 FIRST = 120, EVERY = 30, LAST = FIRST + 99;

std::string Hex(const void* p, size_t n)
{
  return Common::BytesToHexString({static_cast<const u8*>(p), n});
}

u64 Now()
{
  return static_cast<u64>(std::time(nullptr));
}

// A folder of its own for each test.
fs::path Scratch(const char* name)
{
  const fs::path dir = fs::temp_directory_path() / "omc-signing-test" / name;
  fs::remove_all(dir);
  fs::create_directories(dir);
  return dir;
}

// What YouGame's online library answers to playerSeat: the player key signs for the session key.
std::string PlayerSeatAnswer(const omc_key& player, const omc_key& session, u64 not_after,
                             const std::vector<u8>& voucher, u8 index = 0)
{
  omc_seat seat{};
  EXPECT_EQ(omc_seat_sign(&seat, &player, PROFILE, session.id, index, not_after), 0);
  std::string answer = "{\"player\":\"" + Hex(player.id, 32) + "\",\"notAfter\":" +
                       std::to_string(not_after) + ",\"delegation\":\"" +
                       Hex(seat.delegation, 64) + "\"";
  if (!voucher.empty())
    answer += ",\"voucher\":\"" + Hex(voucher.data(), voucher.size()) + "\"";
  return answer + "}";
}

std::vector<u8> Voucher(const omc_key& player)
{
  omc_key issuer{};
  EXPECT_EQ(omc_key_new(&issuer), 0);
  omc_voucher v{};
  std::snprintf(v.issuer, sizeof v.issuer, "%s", "staging.yougame.co");
  std::memcpy(v.player, player.id, 32);
  std::snprintf(v.subject, sizeof v.subject, "%s", "player-1");
  std::snprintf(v.profile, sizeof v.profile, "%s", PROFILE);
  v.not_before = Now() - 60;
  v.not_after = Now() + 7 * OMC_DAY;
  std::vector<u8> out(1024);
  out.resize(omc_voucher_write(&v, &issuer, out.data(), out.size()));
  EXPECT_FALSE(out.empty());
  return out;
}

// ---- a tiny match between two sessions, each with its identity ----

struct Side
{
  omc0_session* s = nullptr;
  Side* peer = nullptr;
  int port = 0;
  bool over = false;
  u64 state = 0;
  std::array<u64, 64> saved{};
  std::vector<std::vector<u8>> box;
  std::vector<u8> receipt;
};

void SendTo(void* ctx, const void* p, size_t n)
{
  Side* const to = static_cast<Side*>(ctx)->peer;
  to->box.emplace_back(static_cast<const u8*>(p), static_cast<const u8*>(p) + n);
}

u64 L1(u64 state)
{
  return omc_xxh3(&state, sizeof state);
}

void Frame(Side* d, u64 now)
{
  static const u8 setup[8] = {0, 0, 0, 7, 0, 0, 0, 99};
  for (const auto& packet : d->box)
    omc0_receive(d->s, packet.data(), packet.size(), now);
  d->box.clear();
  const u8 input[4] = {static_cast<u8>(d->port + 1), 0, 0, 0};
  if (!d->over)
    omc0_add_input(d->s, d->port, input);
  int n = 0;
  for (const omc0_event* e = omc0_update(d->s, now, &n); n--; ++e)
  {
    switch (e->type)
    {
    case OMC0_CONNECTED:
      if (d->port == 0)
        omc0_setup(d->s, setup, sizeof setup, 1, 2);
      break;
    case OMC0_SETUP:
      if (d->port != 0)
        break;
      omc0_barrier(d->s, e->data, e->len);
      [[fallthrough]];
    case OMC0_BARRIER:
      d->state = 7;
      omc0_ready(d->s, L1(d->state));
      break;
    case OMC0_SAVE:
      d->saved[e->frame % 64] = d->state;
      break;
    case OMC0_LOAD:
      d->state = d->saved[e->frame % 64];
      break;
    case OMC0_ADVANCE:
      d->state = d->state * 31 + e->inputs[0] + e->inputs[4] * 7;
      if (e->frame % EVERY == 0)
        omc0_add_hash(d->s, e->frame, L1(d->state));
      if (e->frame == LAST)
      {
        omc_result r{};
        r.final_frame = LAST;
        r.final_l1 = L1(d->state);
        r.n_ports = 2;
        r.ports[0].placement = 1;
        r.ports[1].port = 1;
        r.ports[1].placement = 2;
        omc0_finish(d->s, &r);
      }
      break;
    case OMC0_RESULT:
    case OMC0_DESYNC:
    case OMC0_LEFT:
    {
      size_t len = 0;
      if (const void* p = omc0_session_receipt(d->s, &len))
        d->receipt.assign(static_cast<const u8*>(p), static_cast<const u8*>(p) + len);
      d->over = true;
      break;
    }
    default:
      break;
    }
  }
}

// Plays a match and gives back both sides' receipts.
std::array<std::vector<u8>, 2> Play(const omc_identity* host, const omc_identity* guest)
{
  static const u8 fp[32] = {1, 2, 3};
  Side h, g;
  g.port = 1;
  h.peer = &g;
  g.peer = &h;
  for (int i = 0; i < 2; ++i)
  {
    Side* const d = i ? &g : &h;
    omc0_config c{};
    c.host = i == 0;
    c.secret = "signing test";
    c.secret_len = 12;
    c.profile = PROFILE;
    c.build = "test";
    c.input_bytes = 4;
    c.first_frame = FIRST;
    c.hash_every = EVERY;
    c.frame_us = 16683;
    c.delay = 1;
    c.max_prediction = 7;
    c.send = SendTo;
    c.ctx = d;
    c.me = i ? guest : host;
    c.unix_time = Now();
    d->s = omc0_session_new(&c);
    EXPECT_NE(d->s, nullptr);
    omc0_offer_mode(d->s, "1v1", fp);
  }
  u64 now = 0;
  for (int i = 0; i < 400 && !(h.over && g.over); ++i, now += 16683)
  {
    Frame(&h, now);
    Frame(&g, now);
  }
  EXPECT_TRUE(h.over && g.over);
  omc0_session_free(h.s);
  omc0_session_free(g.s);
  return {h.receipt, g.receipt};
}

omc_receipt Read(const std::vector<u8>& bytes)
{
  omc_receipt r{};
  EXPECT_FALSE(bytes.empty());
  EXPECT_EQ(omc_receipt_read(&r, bytes.data(), bytes.size()), 0);
  return r;
}
}  // namespace

// Signed in: the seat comes from YouGame's library, with its voucher.
TEST(OmcSigning, SeatFromTheLibrarySignsTheMatch)
{
  omc_key player{}, session{};
  ASSERT_EQ(omc_key_new(&player), 0);
  ASSERT_EQ(omc_key_new(&session), 0);
  const std::vector<u8> voucher = Voucher(player);
  const u64 not_after = Now() + Signing::SEAT_SECONDS;
  const auto host =
      Signing::FromPlayerSeat(PlayerSeatAnswer(player, session, not_after, voucher), session);
  ASSERT_NE(host, nullptr);
  ASSERT_EQ(host->n_seats, 1);
  EXPECT_EQ(std::memcmp(host->session.id, session.id, 32), 0);
  EXPECT_EQ(host->seats[0].not_after, not_after);
  EXPECT_EQ(omc_seat_check(&host->seats[0], PROFILE, session.id, 0, Now()), 0);
  ASSERT_EQ(host->seats[0].n_vouchers, 1);
  EXPECT_EQ(std::vector<u8>(static_cast<const u8*>(host->seats[0].voucher[0]),
                            static_cast<const u8*>(host->seats[0].voucher[0]) +
                                host->seats[0].voucher_len[0]),
            voucher);

  // The other side is a guest, as a copy without the library is.
  const fs::path dir = Scratch("library");
  const auto key = Signing::GuestKey(PathToString(dir / "guest.key"));
  ASSERT_TRUE(key.has_value());
  const auto guest = Signing::Guest(*key, PROFILE, Now());
  ASSERT_NE(guest, nullptr);

  const auto receipts = Play(host.get(), guest.get());
  const omc_receipt h = Read(receipts[0]), g = Read(receipts[1]);
  EXPECT_EQ(h.kind, OMC_COMPLETE);
  EXPECT_EQ(g.kind, OMC_COMPLETE);
  EXPECT_EQ(std::memcmp(h.id, g.id, 32), 0);
  EXPECT_TRUE(h.in_time);
  ASSERT_EQ(h.n_ports, 2);
  EXPECT_EQ(std::memcmp(h.ports[0].player, player.id, 32), 0);
  EXPECT_EQ(std::memcmp(h.ports[1].player, key->id, 32), 0);
  int port = -1;
  size_t len = 0;
  const void* sent = omc_receipt_voucher(receipts[0].data(), receipts[0].size(), 0, &port, &len);
  ASSERT_NE(sent, nullptr);
  EXPECT_EQ(port, 0);
  EXPECT_EQ(len, voucher.size());
  EXPECT_EQ(omc_receipt_voucher(receipts[0].data(), receipts[0].size(), 1, &port, &len), nullptr);
}

TEST(OmcSigning, LocalPartnerRenewsOnlyInThisRoomAndVotesWithTheAccount)
{
  const u64 now = Now();
  omc_key player{};
  ASSERT_EQ(omc_key_new(&player), 0);
  auto first = Signing::Guest(player, OMC_BPP0_PROFILE, now);
  ASSERT_TRUE(first);
  Signing::LocalPartner partner;
  auto both = partner.Join(*first, OMC_BPP0_PROFILE, now);
  ASSERT_TRUE(both);
  ASSERT_EQ(both->n_seats, 2);
  ASSERT_EQ(both->seats[1].n_vouchers, 0);
  EXPECT_EQ(omc_seat_check(&both->seats[1], OMC_BPP0_PROFILE, first->session.id, 1, now), 0);
  EXPECT_EQ(both->seats[1].not_after, now + Signing::SEAT_SECONDS);
  EXPECT_FALSE(partner.Join(*both, OMC_BPP0_PROFILE, now));
  const auto again = partner.Join(*first, OMC_BPP0_PROFILE, now + 30);
  ASSERT_TRUE(again);
  EXPECT_TRUE(std::memcmp(again->seats[1].player, both->seats[1].player, 32) == 0);
  EXPECT_EQ(Signing::FirstExpiry(*again), first->seats[0].not_after);
  EXPECT_EQ(again->seats[1].not_after, now + 30 + Signing::SEAT_SECONDS);

  const auto vote = [&](const omc_identity& me, int seats, u64 at) {
    return YouGame::DoublesIdentity(me, std::string(32, 'a'), std::string(64, 'b'), at, nullptr,
                                    "2v2", seats);
  };
  EXPECT_TRUE(vote(*first, 2, now).is<picojson::null>());
  EXPECT_TRUE(vote(*both, 1, now).is<picojson::null>());
  EXPECT_TRUE(vote(*again, 2, Signing::FirstExpiry(*again) + 1).is<picojson::null>());
  const auto ready = vote(*again, 2, now + 30);
  ASSERT_TRUE(ready.is<picojson::object>());
  ASSERT_EQ(ready.get("seats").get<picojson::array>().size(), 2u);
  for (int i = 0; i < 2; ++i)
    EXPECT_TRUE(ready.get("seats").get(i).get("player").to_str() ==
                YouGame::Base64(again->seats[i].player));
  partner.Clear();
  const auto next = partner.Join(*first, OMC_BPP0_PROFILE, now + 60);
  ASSERT_TRUE(next);
  EXPECT_TRUE(std::memcmp(next->seats[1].player, both->seats[1].player, 32) != 0);
}

TEST(OmcSigning, OrderedLocalDelegations)
{
  omc_key first{}, second{}, session{};
  ASSERT_EQ(omc_key_new(&first), 0);
  ASSERT_EQ(omc_key_new(&second), 0);
  ASSERT_EQ(omc_key_new(&session), 0);
  const u64 expiry = Now() + Signing::SEAT_SECONDS;
  const auto a = PlayerSeatAnswer(first, session, expiry, {});
  const auto b = PlayerSeatAnswer(second, session, expiry, {1, 2, 3}, 1);
  const auto answer = "{\"seats\":[" + a + "," + b + "]}";
  EXPECT_FALSE(Signing::FromPlayerSeats(a, session, 2));
  EXPECT_FALSE(Signing::FromPlayerSeats(answer, session, 1));
  EXPECT_FALSE(Signing::FromPlayerSeats(answer, session, 3));
  ASSERT_TRUE(Signing::FromPlayerSeats(a, session, 1));
  const auto me = Signing::FromPlayerSeats(answer, session, 2);
  ASSERT_TRUE(me);
  ASSERT_EQ(me->n_seats, 2);
  for (u8 i = 0; i < 2; ++i)
    EXPECT_EQ(omc_seat_check(&me->seats[i], PROFILE, session.id, i, Now()), 0);
  ASSERT_EQ(me->seats[1].n_vouchers, 1);
  ASSERT_EQ(me->seats[1].voucher_len[0], 3u);
  EXPECT_EQ(static_cast<const u8*>(me->seats[1].voucher[0])[2], 3);
}

TEST(OmcSigning, PlayerSeatAnswerWithoutASeat)
{
  omc_key session{};
  ASSERT_EQ(omc_key_new(&session), 0);
  EXPECT_EQ(Signing::FromPlayerSeat("", session), nullptr);
  EXPECT_EQ(Signing::FromPlayerSeat("{\"ok\":false}", session), nullptr);
  EXPECT_EQ(Signing::FromPlayerSeat("{\"player\":\"12\",\"delegation\":\"34\"}", session), nullptr);
}

// No library, or not signed in, or YouGame out of reach: both sides sign as guests, with no voucher.
TEST(OmcSigning, GuestsSignTheMatch)
{
  const fs::path dir = Scratch("guests");
  const auto a = Signing::GuestKey(PathToString(dir / "a" / "guest.key"));
  const auto b = Signing::GuestKey(PathToString(dir / "b" / "guest.key"));
  ASSERT_TRUE(a.has_value() && b.has_value());
  const auto host = Signing::Guest(*a, PROFILE, Now());
  const auto guest = Signing::Guest(*b, PROFILE, Now());
  ASSERT_NE(host, nullptr);
  ASSERT_NE(guest, nullptr);
  EXPECT_EQ(host->seats[0].n_vouchers, 0);
  EXPECT_EQ(omc_seat_check(&host->seats[0], PROFILE, host->session.id, 0, Now()), 0);

  const auto receipts = Play(host.get(), guest.get());
  const omc_receipt h = Read(receipts[0]), g = Read(receipts[1]);
  EXPECT_EQ(h.kind, OMC_COMPLETE);
  EXPECT_EQ(std::memcmp(h.id, g.id, 32), 0);
  EXPECT_TRUE(h.in_time);
  EXPECT_EQ(h.signed_by, 3);
  EXPECT_EQ(std::memcmp(h.ports[0].player, a->id, 32), 0);
  EXPECT_EQ(std::memcmp(h.ports[1].player, b->id, 32), 0);
  int port = -1;
  size_t len = 0;
  EXPECT_EQ(omc_receipt_voucher(receipts[0].data(), receipts[0].size(), 0, &port, &len), nullptr);
}

TEST(OmcSigning, GuestKeyIsKept)
{
  const fs::path dir = Scratch("kept");
  const std::string file = PathToString(dir / "Omc" / "guest.key");
  const auto first = Signing::GuestKey(file);
  const auto again = Signing::GuestKey(file);
  ASSERT_TRUE(first.has_value() && again.has_value());
  EXPECT_EQ(std::memcmp(first->id, again->id, 32), 0);
  // A key that can't be read is made again.
  std::ofstream(StringToPath(file), std::ios::trunc) << "not a key";
  const auto fresh = Signing::GuestKey(file);
  ASSERT_TRUE(fresh.has_value());
  EXPECT_NE(std::memcmp(fresh->id, first->id, 32), 0);
  EXPECT_EQ(std::memcmp(Signing::GuestKey(file)->id, fresh->id, 32), 0);
}

TEST(OmcSigning, RenewKeepsTheSeat)
{
  const auto key = Signing::GuestKey(PathToString(Scratch("renew") / "guest.key"));
  ASSERT_TRUE(key.has_value());
  const auto one = Signing::Guest(*key, PROFILE, Now());
  ASSERT_NE(one, nullptr);
  const auto two = Signing::Renew(*one);
  ASSERT_NE(two, nullptr);
  EXPECT_EQ(std::memcmp(one->session.id, two->session.id, 32), 0);
  EXPECT_EQ(std::memcmp(one->session.secret, two->session.secret, 32), 0);
  EXPECT_NE(std::memcmp(one->nonce, two->nonce, 16), 0);
  EXPECT_EQ(std::memcmp(&one->seats[0], &two->seats[0], sizeof(omc_seat)), 0);
}

TEST(OmcSigning, TheirSeatsAreChecked)
{
  const auto key = Signing::GuestKey(PathToString(Scratch("check") / "guest.key"));
  ASSERT_TRUE(key.has_value());
  const auto them = Signing::Guest(*key, PROFILE, Now());
  ASSERT_NE(them, nullptr);
  EXPECT_EQ(Signing::Check(them.get(), PROFILE, Now()), Signing::Seats::Good);
  EXPECT_EQ(Signing::Check(nullptr, PROFILE, Now()), Signing::Seats::None);
  omc_identity bare = *them;
  bare.n_seats = 0;
  EXPECT_EQ(Signing::Check(&bare, PROFILE, Now()), Signing::Seats::None);
  // Another game's profile, another session key, or a seat past its time: none of them count.
  EXPECT_EQ(Signing::Check(them.get(), "other@0", Now()), Signing::Seats::Wrong);
  omc_identity moved = *them;
  moved.session.id[0] ^= 1;
  EXPECT_EQ(Signing::Check(&moved, PROFILE, Now()), Signing::Seats::Wrong);
  EXPECT_EQ(Signing::Check(them.get(), PROFILE, Now() + Signing::SEAT_SECONDS + 1),
            Signing::Seats::Wrong);
}
