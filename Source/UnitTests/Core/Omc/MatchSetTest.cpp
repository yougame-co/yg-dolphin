// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <mbedtls/base64.h>

#include "Core/Omc/MatchSet.h"
#include "Core/Omc/OMC0/session.h"
#include "Core/Omc/Signing.h"

namespace
{
using namespace Omc;
constexpr char GRANT[] = R"({"id":"00112233445566778899aabbccddeeff","winsRequired":2,"bestOf":3,"expires":5400000})";
constexpr char REPLY[] = R"({"t":"set-result","id":"00112233445566778899aabbccddeeff","status":)";
constexpr char PROFILE[] = "toy@0";
constexpr u32 LAST = 165;
constexpr u64 FRAME = 16683;

struct Seat
{
  std::unique_ptr<omc0_session, decltype(&omc0_session_free)> session{nullptr, omc0_session_free};
  std::shared_ptr<const omc_identity> me;
  std::vector<std::vector<u8>> packets;
  MatchSet set;
  unsigned starts = 0, results = 0;
  bool connected = false, left = false;
};

class MatchSetPair : public testing::Test
{
protected:
  std::array<Seat, 2> seats;
  u64 now = 0;
  int winner = -1;
  bool drop = false;

  void SetUp() override
  {
    for (int slot = 0; slot < 2; ++slot)
    {
      Seat& s = seats[slot];
      omc_key player{};
      ASSERT_EQ(omc_key_new(&player), 0);
      s.me = Signing::Guest(player, PROFILE, 100);
      ASSERT_TRUE(s.me);
      omc0_config c{};
      c.host = slot == 0;
      c.profile = PROFILE;
      c.build = "set test";
      c.secret = "loopback only";
      c.secret_len = 13;
      c.input_bytes = 4;
      c.first_frame = 120;
      c.hash_every = 30;
      c.frame_us = FRAME;
      c.delay = 1;
      c.max_prediction = 7;
      c.me = s.me.get();
      c.unix_time = 100;
      c.ctx = &seats[1 - slot];
      c.send = [](void* ctx, const void* p, size_t n) {
        const auto* data = static_cast<const u8*>(p);
        static_cast<Seat*>(ctx)->packets.emplace_back(data, data + n);
      };
      s.session.reset(omc0_session_new(&c));
      ASSERT_TRUE(s.session);
      const u8 fp[32] = {1, 2, 3};
      ASSERT_EQ(omc0_offer_mode(s.session.get(), "1v1", fp), 0);
      ASSERT_TRUE(s.set.Begin(OnlineMode::Ranked, slot, GRANT, now));
    }
    Until([&] { return seats[0].connected && seats[1].connected; });
  }

  template <typename F>
  void Until(F done)
  {
    for (int tick = 0; !done() && tick < 1200 && !HasFatalFailure(); ++tick)
    {
      now += FRAME;
      for (int slot = 0; slot < 2; ++slot)
        Update(slot);
    }
    ASSERT_TRUE(done());
  }

  void Update(int slot)
  {
    Seat& s = seats[slot];
    auto* session = s.session.get();
    if (!drop)
      for (const auto& packet : s.packets)
        omc0_receive(session, packet.data(), packet.size(), now);
    s.packets.clear();
    const u8 input[4]{};
    omc0_add_input(session, slot, input);
    int n = 0;
    for (auto* e = omc0_update(session, now, &n); n--; ++e)
    {
      switch (e->type)
      {
      case OMC0_CONNECTED:
        s.connected = true;
        break;
      case OMC0_SETUP:
        if (slot)
          break;
        ASSERT_EQ(omc0_barrier(session, e->data, e->len), 0);
        [[fallthrough]];
      case OMC0_BARRIER:
        ASSERT_EQ(omc0_ready(session, 7), 0);
        break;
      case OMC0_START:
        ++s.starts;
        break;
      case OMC0_ADVANCE:
        if (e->frame % 30 == 0)
          omc0_add_hash(session, e->frame, e->frame);
        if (e->frame == LAST)
        {
          omc_result r{};
          r.final_frame = LAST;
          r.final_l1 = 7;
          r.n_ports = 2;
          r.ports[0].placement = winner == 1 ? 2 : 1;
          r.ports[1].port = 1;
          r.ports[1].placement = winner == 0 ? 2 : 1;
          ASSERT_EQ(omc0_finish(session, &r), 0);
        }
        break;
      case OMC0_RESULT:
      {
        size_t len = 0;
        const void* data = omc0_session_receipt(session, &len);
        ASSERT_NE(data, nullptr);
        omc_receipt receipt{};
        ASSERT_EQ(omc_receipt_read(&receipt, data, len), 0);
        EXPECT_EQ(receipt.count, ++s.results);
        auto partial = receipt;
        partial.kind = OMC_ONE_SIDED;
        partial.signed_by = 1;
        EXPECT_FALSE(s.set.Game(partial, 1));
        EXPECT_TRUE(s.set.Game(receipt, 1));
        EXPECT_FALSE(s.set.Game(receipt, 1));
        break;
      }
      case OMC0_LEFT:
        s.left = true;
        s.set.Disconnect(true);
        break;
      case OMC0_DESYNC:
        FAIL() << "unplanned desync";
      default:
        break;
      }
    }
  }

  void Start(int slot)
  {
    winner = slot;
    ASSERT_FALSE(seats[0].set.Ended());
    ASSERT_EQ(omc0_setup(seats[0].session.get(), "test", 4, 1, 2), 0);
  }

  void Play(int slot)
  {
    const auto game = seats[0].results + 1;
    Start(slot);
    Until([&] { return seats[0].results == game && seats[1].results == game; });
    EXPECT_EQ(seats[0].set.Games(), seats[1].set.Games());
    EXPECT_EQ(seats[0].set.Wins(), seats[1].set.Wins());
  }
};

TEST_F(MatchSetPair, SweepAndNewOpponent)
{
  Play(1);
  Play(1);
  for (auto& seat : seats)
  {
    EXPECT_EQ(seat.set.State(), MatchSet::Status::Pending);
    EXPECT_EQ(seat.set.Games(), (std::vector<u8>{1, 1}));
    EXPECT_FALSE(seat.set.Report(seat.me.get(), now).empty());
    seat.set.Reply(std::string(REPLY) + R"("confirmed","games":[1,1],"winner":1})", now);
    EXPECT_EQ(seat.set.State(), MatchSet::Status::Confirmed);
    EXPECT_TRUE(seat.set.Abort().empty());
    EXPECT_TRUE(seat.set.Begin(OnlineMode::Ranked, 0, GRANT, 0));
    EXPECT_EQ(seat.set.Wins(), (std::array<u32, 2>{}));
    EXPECT_TRUE(seat.set.Games().empty());
    EXPECT_EQ(seat.set.steps.Turn().game, 1u);
    EXPECT_FALSE(seat.set.Ended());
  }
}

TEST_F(MatchSetPair, QuitInSecondGame)
{
  Play(0);
  Start(1);
  Until([&] { return seats[0].starts == 2 && seats[1].starts == 2; });
  omc0_leave(seats[1].session.get(), "quit");
  seats[1].set.Disconnect(false);
  Until([&] { return seats[0].left; });
  EXPECT_TRUE(seats[0].set.Disconnected());
  for (auto& seat : seats)
  {
    EXPECT_EQ(seat.set.Games(), (std::vector<u8>{0}));
    EXPECT_NE(seat.set.Abort().find("set-abort"), std::string::npos);
    EXPECT_TRUE(seat.set.Report(seat.me.get(), now).empty());
  }
}

TEST_F(MatchSetPair, PeerLostBetweenGames)
{
  Play(1);
  drop = true;
  Until([&] { return seats[0].left && seats[1].left; });
  for (auto& seat : seats)
  {
    EXPECT_EQ(seat.set.State(), MatchSet::Status::Void);
    EXPECT_TRUE(seat.set.Disconnected());
    EXPECT_FALSE(seat.set.Abort().empty());
  }
}

TEST_F(MatchSetPair, DirectAndRoomKeepThePair)
{
  ASSERT_TRUE(seats[0].set.Begin(OnlineMode::Direct, 0, {}, 0));
  ASSERT_TRUE(seats[1].set.Begin(OnlineMode::Room, 1, {}, 0));
  for (int slot : {1, 1, 1, 0})
    Play(slot);
  for (auto& s : seats)
  {
    EXPECT_FALSE(s.set.Ended());
    EXPECT_EQ(s.set.Wins()[1], 3u);
    EXPECT_TRUE(s.set.Report(s.me.get(), now).empty());
  }
}

// Public examples from yougame rooms/test/omc-search-vectors.json at ab14a08a86.
// The server supplies verification data only. Also verify each generated report separately.
struct Vector
{
  std::array<u8, 32> player;
  const char* text;
  const char* signature;
};
constexpr Vector VECTORS[] = {
    {{0xd2, 0xfc, 0x2f, 0xf8, 0x7b, 0x6d, 0x98, 0x66, 0xd3, 0xa7, 0xc7, 0xd9, 0x6e, 0x34, 0xc6, 0xc2, 0x59, 0x39, 0xb0, 0xd7, 0xef, 0xba, 0xa1, 0x04, 0x9a, 0x97, 0x0a, 0x17, 0x07, 0xd2, 0xb4, 0x71},
     R"(["omc set1","00112233445566778899aabbccddeeff",[0,1,0]])",
     "hi85zsppKjXfm7ybxrBrUVQhjv+/NxJRmzsO7MsjhMMGaXUbWUpfdDETzHezyPQvyc3bgTnqHN8YIHGodfOiDg=="},
    {{0xf8, 0x6e, 0x00, 0x6d, 0x53, 0x9f, 0xd0, 0x38, 0x28, 0x02, 0xd5, 0x16, 0xdc, 0xd3, 0x4f, 0x58, 0x5d, 0x2a, 0x13, 0x11, 0x6a, 0xae, 0x21, 0x78, 0x77, 0x2a, 0x90, 0xd2, 0xfc, 0x3a, 0x01, 0xd6},
     R"(["omc set1","00112233445566778899aabbccddeeff",[1,0,1]])",
     "dYgxAH6TpHuBZfYgvMiV0gcn8fBND8ytSAh1fac6cg23oHtiEyukagD6GtiCVmBUDxpgzXM3KDSYwKlFyyzmAg=="},
};

void Verify(const u8* pub, const std::string& text, const std::string& signature)
{
  std::array<u8, 64> sig{};
  size_t len = 0;
  ASSERT_EQ(signature.size(), 88u);
  ASSERT_EQ(mbedtls_base64_decode(sig.data(), sig.size(), &len,
                                  reinterpret_cast<const u8*>(signature.data()), signature.size()), 0);
  ASSERT_EQ(len, sig.size());
  EXPECT_EQ(omc_verify(pub, "", text.data(), text.size(), sig.data()), 0);
}

TEST_F(MatchSetPair, DrawThenTwoOne)
{
  Play(-1);
  EXPECT_TRUE(seats[0].set.Games().empty());
  EXPECT_TRUE(seats[0].set.KeepFighters());
  EXPECT_EQ(seats[0].set.steps.Turn().game, 2u);
  Play(0);
  Play(1);
  Play(0);
  for (auto& s : seats)
  {
    EXPECT_EQ(s.set.SigningText(), VECTORS[0].text);
    Verify(VECTORS[0].player.data(), s.set.SigningText(), VECTORS[0].signature);
    const auto frame = s.set.Report(s.me.get(), now);
    const auto sig = frame.find("\"sig\":\"");
    ASSERT_NE(sig, frame.npos);
    Verify(s.me->session.id, s.set.SigningText(), frame.substr(sig + 7, 88));
    EXPECT_TRUE(s.set.Report(s.me.get(), now).empty());
    s.set.Reply(std::string(REPLY) + R"("pending"})", now + 15'000'000);
    EXPECT_EQ(s.set.State(), MatchSet::Status::Pending);
    s.set.Reply({}, now + 20'000'000);
    EXPECT_EQ(s.set.State(), MatchSet::Status::NoAnswer);
  }
}

TEST_F(MatchSetPair, DifferentReportVoidsSet)
{
  Play(1);
  Play(0);
  Play(1);
  auto& s = seats[0];
  EXPECT_EQ(s.set.SigningText(), VECTORS[1].text);
  Verify(VECTORS[1].player.data(), s.set.SigningText(), VECTORS[1].signature);
  EXPECT_FALSE(s.set.Report(s.me.get(), now).empty());
  s.set.Reply(std::string(REPLY) + R"("confirmed","games":[0,1,0],"winner":0})", now);
  EXPECT_EQ(s.set.State(), MatchSet::Status::Void);
}

TEST(MatchSet, InvalidGrantAndThreeDesyncs)
{
  MatchSet set;
  std::string bad = GRANT;
  bad[bad.find("0011")] = 'A';
  EXPECT_FALSE(set.Begin(OnlineMode::Ranked, 0, bad, 0));
  EXPECT_FALSE(set.Begin(OnlineMode::Ranked, 0, GRANT, 5400000));
  ASSERT_TRUE(set.Begin(OnlineMode::Ranked, 0, GRANT, 1));
  for (u32 game : {2u, 3u})
  {
    set.Desync(33);
    EXPECT_EQ(set.steps.Turn().game, game);
    EXPECT_TRUE(set.KeepFighters());
    EXPECT_FALSE(set.Ended());
  }
  set.Desync(33);
  EXPECT_EQ(set.State(), MatchSet::Status::Void);
  EXPECT_EQ(set.Score(), "Game cancelled");
  EXPECT_TRUE(set.Games().empty());
}
}  // namespace
