// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <bit>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <mbedtls/base64.h>

#include "Core/Omc/MatchSet.h"
#include "Core/Omc/OMC0/session.h"
#include "Core/Omc/QueueRules.h"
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
        s.set.Disconnect(true, !e->text || std::string_view(e->text) != "quit");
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

constexpr char CUP_FIVE[] = R"({"id":"00112233445566778899aabbccddeeff","winsRequired":3,"bestOf":5,"expires":9000000})";

TEST_F(MatchSetPair, CupResumesWithPriorWinnersButFreshReceiptCounts)
{
  for (int slot = 0; slot < 2; ++slot)
  {
    auto& set = seats[slot].set;
    ASSERT_TRUE(set.Begin(OnlineMode::Cup, slot, CUP_FIVE, now, R"({"games":[1,0,0]})"));
    EXPECT_EQ(set.LastWinner(), 0);
    EXPECT_EQ(set.Wins(), (std::array<u32, 2>{2, 1}));
    EXPECT_TRUE(set.HasSet());
    EXPECT_FALSE(set.Ranked());
  }
  Play(1);
  EXPECT_EQ(seats[0].set.ResultsHint(), "Set  2 - 2   START for game 5");
  Play(0);
  for (auto& seat : seats)
  {
    EXPECT_EQ(seat.results, 2u);
    EXPECT_EQ(seat.set.State(), MatchSet::Status::Pending);
    EXPECT_NE(seat.set.Report(seat.me.get(), now).find("[1,0,0,1,0]"), std::string::npos);
    seat.set.Reply(std::string(REPLY) + R"("confirmed","games":[1,0,0,1,0],"winner":0})", now);
    EXPECT_EQ(seat.set.State(), MatchSet::Status::Confirmed);
  }
}

// A player leaves a tournament set on purpose with two games won. The next start brings those games
// back, on a new link whose receipts count from one again, and the set ends with one more.
TEST_F(MatchSetPair, CupKeepsItsScoreWhenAPlayerLeavesAndBothComeBack)
{
  for (int slot = 0; slot < 2; ++slot)
    ASSERT_TRUE(seats[slot].set.Begin(OnlineMode::Cup, slot, CUP_FIVE, now, R"({"games":[]})"));
  Play(0);
  Play(0);
  EXPECT_FALSE(seats[0].set.Ended());
  // Leaving says so once. It never sends a final report for a set that isn't over.
  EXPECT_NE(seats[0].set.Abort().find("set-abort"), std::string::npos);
  EXPECT_TRUE(seats[0].set.Abort().empty());
  EXPECT_TRUE(seats[0].set.Report(seats[0].me.get(), now).empty());

  // Both games start over, with only what the next start tells them.
  seats = {};
  now = 0;
  ASSERT_NO_FATAL_FAILURE(SetUp());
  for (int slot = 0; slot < 2; ++slot)
  {
    auto& set = seats[slot].set;
    ASSERT_TRUE(set.Begin(OnlineMode::Cup, slot, CUP_FIVE, now, R"({"games":[0,0]})"));
    EXPECT_EQ(set.Wins(), (std::array<u32, 2>{2, 0}));
    EXPECT_FALSE(set.Ended());
  }
  Play(1);
  EXPECT_EQ(seats[0].set.Wins(), (std::array<u32, 2>{2, 1}));
  Play(0);
  for (auto& seat : seats)
  {
    EXPECT_EQ(seat.results, 2u);
    EXPECT_NE(seat.set.Report(seat.me.get(), now).find("[0,0,1,0]"), std::string::npos);
  }
}

TEST_F(MatchSetPair, CupBestOfThreeCountsOnlyDecisiveGames)
{
  for (int slot = 0; slot < 2; ++slot)
    ASSERT_TRUE(seats[slot].set.Begin(OnlineMode::Cup, slot, GRANT, now, R"({"games":[]})"));
  Play(1);
  Play(-1);
  EXPECT_EQ(seats[0].set.LastWinner(), 1);
  Play(1);
  EXPECT_EQ(seats[0].set.Games(), (std::vector<u8>{1, 1}));
  EXPECT_EQ(seats[0].set.State(), MatchSet::Status::Pending);
}

// The organizer's word can come first. A finished match still says once how it ended, and nothing
// that comes later changes what the player reads.
TEST_F(MatchSetPair, CupReportStillGoesOnceAfterTheOrganizersWord)
{
  for (int slot = 0; slot < 2; ++slot)
    ASSERT_TRUE(seats[slot].set.Begin(OnlineMode::Cup, slot, GRANT, now, R"({"games":[]})"));
  Play(1);
  auto unfinished = seats[0].set;
  unfinished.Reply(std::string(REPLY) + R"("organizer","why":"left"})", now);
  EXPECT_EQ(unfinished.State(), MatchSet::Status::Organizer);
  EXPECT_TRUE(unfinished.Report(seats[0].me.get(), now).empty());
  EXPECT_TRUE(unfinished.Abort().empty());
  Play(1);
  for (auto& seat : seats)
  {
    auto late = seat.set;
    seat.set.Reply(std::string(REPLY) + R"("organizer","why":"left"})", now);
    EXPECT_EQ(seat.set.State(), MatchSet::Status::Organizer);
    EXPECT_TRUE(seat.set.Abort().empty());
    auto unsigned_set = seat.set;
    EXPECT_TRUE(unsigned_set.Report(nullptr, now).empty());
    EXPECT_EQ(unsigned_set.State(), MatchSet::Status::Organizer);
    EXPECT_NE(seat.set.Report(seat.me.get(), now).find("\"games\":[1,1]"), std::string::npos);
    EXPECT_TRUE(seat.set.Report(seat.me.get(), now).empty());
    seat.set.Reply(std::string(REPLY) + R"("confirmed","games":[1,1],"winner":1})", now);
    EXPECT_EQ(seat.set.State(), MatchSet::Status::Organizer);
    EXPECT_EQ(seat.set.Score(), "The organizer will decide this match.");
    // Already reported: nothing more to send.
    EXPECT_FALSE(late.Report(seat.me.get(), now).empty());
    late.Reply(std::string(REPLY) + R"("organizer","why":"differ"})", now);
    EXPECT_TRUE(late.Report(seat.me.get(), now).empty());
  }
}

TEST(MatchSet, CupRejectsImpossibleReturnsAndAcceptsAnOrganizerDecision)
{
  MatchSet set;
  for (const auto* cup : {"{}", R"({"games":[2]})", R"({"games":[false]})",
                          R"({"games":[1,1]})", R"({"games":[0,1,0]})"})
    EXPECT_FALSE(set.Begin(OnlineMode::Cup, 0, GRANT, 0, cup));
  EXPECT_FALSE(set.Begin(OnlineMode::Ranked, 0, CUP_FIVE, 0));
  std::string wrong = CUP_FIVE;
  wrong[wrong.find(":3") + 1] = '2';
  EXPECT_FALSE(set.Begin(OnlineMode::Cup, 0, wrong, 0, R"({"games":[]})"));
  ASSERT_TRUE(set.Begin(OnlineMode::Cup, 0, GRANT, 0,
                        R"({"games":[0,1],"names":["First","Second"]})"));
  EXPECT_EQ(set.CupName(0), "First");
  EXPECT_EQ(set.CupName(1), "Second");
  set.Reply(std::string(REPLY) + R"("organizer","why":"differ"})", 0);
  EXPECT_EQ(set.State(), MatchSet::Status::Organizer);
  EXPECT_EQ(set.Score(), "The organizer will decide this match.");
  EXPECT_TRUE(set.Abort().empty());
}

constexpr char NOTE_ID[] = "00112233445566778899aabbccddeeff";
constexpr char NOTE[] = R"({"t":"set-note","id":"00112233445566778899aabbccddeeff",)";

TEST_F(MatchSetPair, RankedNoteExplainsOnlyTheFinalResult)
{
  Play(1);
  Play(1);
  auto& seat = seats[0];
  auto& set = seat.set;
  ASSERT_FALSE(set.Report(seat.me.get(), now).empty());
  RankedSetNote played{NOTE_ID, true};
  played.Read(std::string(NOTE) + R"("rated":true,"reason":"played"})");
  EXPECT_EQ(played.reason, RankedSetNote::Reason::Played);
  played.Read(std::string(NOTE) + R"("rated":false,"reason":"other"})");
  EXPECT_TRUE(set.ResultNote(played, false).empty());
  set.Reply(std::string(REPLY) + R"("confirmed","games":[1,1],"winner":1})", now);
  ASSERT_EQ(set.State(), MatchSet::Status::Confirmed);
  EXPECT_TRUE(set.ResultNote(played, false).empty());
  EXPECT_TRUE(set.ResultNote({}, false).empty());
  EXPECT_EQ(set.Score(), "You lost the set  0 - 2");

  auto& voided = seats[1].set;
  voided.Reply(std::string(REPLY) + R"("void"})", now);
  ASSERT_EQ(voided.State(), MatchSet::Status::Void);
  EXPECT_TRUE(voided.ResultNote({}, false).empty());
  EXPECT_EQ(voided.Score(), "Set didn't count. Results didn't agree or were missing.");
  for (const MatchSet* result : {&set, &voided})
  {
    const bool confirmed = result == &set;
    const auto check = [&](const char* word, const char* expected) {
      RankedSetNote note{NOTE_ID, confirmed};
      note.Read(std::string(NOTE) + R"("rated":false,"reason":")" + word + R"("})");
      EXPECT_EQ(result->ResultNote(note, false), expected);
      EXPECT_TRUE(result->ResultNote(note, true).empty());  // Back won the race.
      EXPECT_TRUE((confirmed ? voided : set).ResultNote(note, false).empty());
    };
    check("account", "This set wasn't rated. Both players need a YouGame account.");
    check("files", "This set wasn't rated. It only counts with the standard game files.");
    check("other", "This set wasn't rated.");
    check("unfinished", confirmed ? "" : "This set wasn't rated. It didn't finish.");
    EXPECT_EQ(result->Games(), (std::vector<u8>{1, 1}));
  }
}

TEST(MatchSet, RankedNoteUsesGoSlotsAndIgnoresOtherModes)
{
  for (int slot : {0, 1})
  {
    MatchSet set;
    ASSERT_TRUE(set.Begin(OnlineMode::Ranked, QueueRules::QueuePlayer(slot), GRANT));
    set.Reply(std::string(REPLY) + R"("void"})", 1);
    for (int left : {0, 1})
    {
      RankedSetNote note{NOTE_ID, false};
      const auto frame = std::string(NOTE) + R"("rated":true,"reason":"left","left":)" +
                         std::to_string(left) + "}";
      note.Read(frame);
      note.Read(frame);
      const auto expected = left == slot ? "You left, so this set counts as a loss." :
                                           "You won. Your opponent left.";
      EXPECT_EQ(set.ResultNote(note, false), expected);
      EXPECT_TRUE(set.ResultNote(note, true).empty());
      EXPECT_EQ(set.State(), MatchSet::Status::Void);
      EXPECT_TRUE(set.Games().empty());
      note.id = "ffffffffffffffffffffffffffffffff";
      EXPECT_TRUE(set.ResultNote(note, false).empty());
    }
  }
  RankedSetNote note{NOTE_ID, false};
  note.Read(std::string(NOTE) + R"("rated":false,"reason":"other"})");
  for (auto mode : {OnlineMode::Unranked, OnlineMode::Room, OnlineMode::Direct, OnlineMode::Cup})
  {
    MatchSet set;
    ASSERT_TRUE(set.Begin(mode, 1, GRANT, 0, R"({"games":[]})"));
    set.Disconnect(true);
    EXPECT_TRUE(set.ResultNote(note, false).empty());
  }
}

TEST(MatchSet, RankedNoteRejectsBadFrames)
{
  for (const auto* tail : {
           R"("rated":false,"reason":"future"})", R"("reason":"other"})",
           R"("rated":false})", R"("rated":false,"reason":null})",
           R"("rated":0,"reason":"other"})", R"("rated":"false","reason":"other"})",
           R"("rated":null,"reason":"other"})", R"("rated":true,"reason":"account"})",
           R"("rated":false,"reason":"played"})", R"("rated":true,"reason":"played"})",
           R"("rated":false,"reason":"left","left":0})", R"("rated":true,"reason":"left"})",
           R"("rated":false,"reason":"files","left":1})", R"("rated":false,"reason":"other","x":1})",
           R"("rated":false,"reason":"other","rated":false})", R"("rated":false,"reason":"other"}{})",
           R"("rated":true,"reason":"left","left":true})", R"("rated":true,"reason":"left","left":"1"})",
           R"("rated":true,"reason":"left","left":-1})", R"("rated":true,"reason":"left","left":2})",
           R"("rated":true,"reason":"left","left":1.0000000000000001})",
           R"("rated":true,"reason":"left","left":0,"x":0})"})
  {
    RankedSetNote note{NOTE_ID, false};
    note.Read(std::string(NOTE) + tail);
    EXPECT_EQ(note.reason, RankedSetNote::Reason::None) << tail;
  }
  RankedSetNote note{NOTE_ID, true};
  note.Read(R"({"t":"set-note","id":"ffffffffffffffffffffffffffffffff","rated":false,"reason":"other"})");
  note.Read(R"({"type":"set-note","id":"00112233445566778899aabbccddeeff","rated":false,"reason":"other"})");
  note.Read(R"({"t":"set-note","rated":false,"reason":"other"})");
  note.Read(R"({"t":"set-note","id":42,"rated":false,"reason":"other"})");
  note.Read(std::string(NOTE) + R"("rated":true,"reason":"left","left":1})");
  note.Read(std::string(NOTE) + R"("rated":false,"reason":"unfinished"})");
  EXPECT_EQ(note.reason, RankedSetNote::Reason::None);
}

TEST_F(MatchSetPair, SigningFailureDoesNotClaimAPlayerQuit)
{
  Play(0);
  Play(0);
  auto& set = seats[0].set;
  ASSERT_EQ(set.State(), MatchSet::Status::Pending);
  EXPECT_TRUE(set.Report(nullptr, now).empty());
  EXPECT_EQ(set.State(), MatchSet::Status::Void);
  EXPECT_TRUE(set.Abort().empty());
}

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
  EXPECT_NE(seats[1].set.Abort().find("set-abort"), std::string::npos);
  Until([&] { return seats[0].left; });
  EXPECT_TRUE(seats[0].set.Disconnected());
  for (auto& seat : seats)
  {
    EXPECT_EQ(seat.set.Games(), (std::vector<u8>{0}));
    EXPECT_TRUE(seat.set.Abort().empty());  // No mirror from the peer or repeat by the quitter.
    EXPECT_TRUE(seat.set.Report(seat.me.get(), now).empty());
  }
  RankedSetNote note{NOTE_ID, false};
  note.Read(std::string(NOTE) + R"("rated":true,"reason":"left","left":1})");
  EXPECT_EQ(seats[0].set.ResultNote(note, false), "You won. Your opponent left.");
  EXPECT_EQ(seats[0].set.Score(), "DISCONNECTED");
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
    EXPECT_TRUE(seat.set.LinkLost());
    EXPECT_TRUE(seat.set.Abort().empty());
    EXPECT_TRUE(seat.set.Report(seat.me.get(), now).empty());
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

TEST_F(MatchSetPair, ResultsShowTheNextGameOnlyBetweenGames)
{
  EXPECT_TRUE(seats[0].set.ResultsHint().empty());
  Play(-1);
  for (const auto& seat : seats)
  {
    EXPECT_EQ(seat.set.ResultsHint(), "Same fighters   START to replay");
    // The words of the game's own results screen, which the corner stands beside.
    EXPECT_EQ(seat.set.Score(), "No contest  0 - 0");
  }
  Play(1);
  EXPECT_EQ(seats[0].set.ResultsHint(), "Set  0 - 1   START for game 2");
  EXPECT_EQ(seats[1].set.ResultsHint(), "Set  1 - 0   START for game 2");
  Play(0);
  for (const auto& seat : seats)
    EXPECT_EQ(seat.set.ResultsHint(), "Set  1 - 1   START for game 3");
  Play(1);
  for (const auto& seat : seats)
    EXPECT_TRUE(seat.set.ResultsHint().empty());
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
    EXPECT_LE(frame.size(), 512u);
    EXPECT_TRUE(frame.starts_with(R"({"t":"set-report","id":"00112233445566778899aabbccddeeff","games":[0,1,0],"sig":")"));
    EXPECT_TRUE(frame.ends_with("\"}"));
    const auto sig = frame.find("\"sig\":\"");
    ASSERT_NE(sig, frame.npos);
    Verify(s.me->session.id, s.set.SigningText(), frame.substr(sig + 7, 88));
    EXPECT_TRUE(s.set.Report(s.me.get(), now).empty());
    s.set.Reply(std::string(REPLY) + R"("pending"})", now + 15'000'000);
    EXPECT_EQ(s.set.State(), MatchSet::Status::Pending);
    s.set.Reply({}, now + 1'800'000'000);  // a 30-minute room outage
    EXPECT_EQ(s.set.State(), MatchSet::Status::Pending);
    EXPECT_TRUE(s.set.Abort().empty());  // a stored report survives a departure
    if (&s == &seats[0])
    {
      s.set.Reply(std::string(REPLY) + R"("confirmed","games":[0,1,0],"winner":0})",
                  now + 1'800'000'001);
      EXPECT_EQ(s.set.State(), MatchSet::Status::Confirmed);
    }
    else
    {
      s.set.Reply({}, QueueRules::SET_WAIT_MS * 1000);
      EXPECT_EQ(s.set.State(), MatchSet::Status::NoAnswer);
      EXPECT_TRUE(s.set.Abort().empty());
    }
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

TEST(MatchSet, OnlyTheTimeSinceGoEndsTheWaitForTheServer)
{
  // Longer than the server's longest set. The grant's own `expires` is long past on every PC.
  static_assert(QueueRules::SET_WAIT_MS > 150 * 60'000);
  MatchSet set;
  ASSERT_TRUE(set.Begin(OnlineMode::Ranked, 0, GRANT, 123));
  EXPECT_FALSE(set.Expire(QueueRules::SET_WAIT_MS * 1000 + 122));
  EXPECT_TRUE(set.Expire(QueueRules::SET_WAIT_MS * 1000 + 123));
  EXPECT_EQ(set.State(), MatchSet::Status::NoAnswer);
  EXPECT_TRUE(set.Abort().empty());
}

TEST(MatchSet, InvalidGrantAndThreeDesyncs)
{
  MatchSet set;
  std::string bad = GRANT;
  bad[bad.find("0011")] = 'A';
  EXPECT_FALSE(set.Begin(OnlineMode::Ranked, 0, bad, 0));
  for (const auto* expires : {"0", "-5400000", "5400000.5", "9007199254740992", "\"5400000\"", "null"})
  {
    std::string wrong = GRANT;
    wrong.replace(wrong.find("5400000"), 7, expires);
    EXPECT_FALSE(set.Begin(OnlineMode::Ranked, 0, wrong)) << expires;
  }
  ASSERT_TRUE(set.Begin(OnlineMode::Ranked, 0, GRANT));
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

TEST(MatchSetSteps, BlindLocksAndFinalEcho)
{
  SetSteps host, guest;
  host.Begin(0, 1, -1, {});
  guest.Begin(1, 1, -1, {});
  host.Measure(34);
  guest.Measure(35);
  EXPECT_EQ(host.Packet(), (std::vector<u8>{0x42, 0x53, 1, 1, 0, 255, 0, 255, 0, 34, 0, 255, 0}));
  ASSERT_TRUE(host.Receive(guest.Packet()));
  ASSERT_TRUE(guest.Receive(host.Packet()));
  ASSERT_TRUE(host.Lock(2));
  EXPECT_FALSE(host.Lock(9));  // B after reaching stage select cannot change the lock.
  ASSERT_TRUE(guest.Receive(host.Packet()));
  EXPECT_EQ(guest.Turn().opponent, 255);
  ASSERT_TRUE(guest.Lock(4));
  ASSERT_TRUE(host.Receive(guest.Packet()));
  EXPECT_EQ(host.Turn().opponent, 4);
  EXPECT_FALSE(guest.Choose(1));
  EXPECT_FALSE(host.Choose(31));
  ASSERT_TRUE(host.Choose(1));
  ASSERT_TRUE(guest.Receive(host.Packet()));
  ASSERT_TRUE(guest.Choose(4));
  ASSERT_TRUE(guest.Choose(9));
  ASSERT_TRUE(host.Receive(guest.Packet()));
  EXPECT_EQ(host.Tick(0), SetSteps::Outcome::Waiting);
  EXPECT_EQ(host.Turn().seconds, 10);
  ASSERT_TRUE(host.Choose(33));
  EXPECT_EQ(host.Turn().stage, 46);
  host.Menu({});
  EXPECT_NE(CurrentSetTurn().kind, SetTurn::Kind::Done);
  EXPECT_FALSE(host.Ready());
  ASSERT_TRUE(guest.Receive(host.Packet()));
  EXPECT_TRUE(guest.Ready());
  ASSERT_TRUE(host.Receive(guest.Packet()));
  host.Menu({});
  EXPECT_EQ(CurrentSetTurn().kind, SetTurn::Kind::Done);
  EXPECT_TRUE(host.Matches(2, 4, 46));
  EXPECT_FALSE(host.Matches(2, 4, 33));
  EXPECT_FALSE(host.Matches(4, 2, 46));
  ClearSetTurn();
}

TEST(MatchSetSteps, WinnerThenLoserAndLastWinRestriction)
{
  SetSteps host, guest;
  host.Begin(0, 3, 1, {31, 9});
  guest.Begin(1, 3, 1, {31, 9});
  ASSERT_TRUE(host.Receive(guest.Packet()));
  ASSERT_TRUE(guest.Receive(host.Packet()));
  EXPECT_FALSE(host.Lock(2));
  ASSERT_TRUE(guest.Lock(3));
  ASSERT_TRUE(host.Receive(guest.Packet()));
  EXPECT_EQ(host.Turn().opponent, 3);
  ASSERT_TRUE(host.Lock(2));
  ASSERT_TRUE(guest.Receive(host.Packet()));
  EXPECT_EQ(guest.Turn().kind, SetTurn::Kind::Ban);
  ASSERT_TRUE(guest.Choose(1));
  ASSERT_TRUE(guest.Choose(4));
  ASSERT_TRUE(host.Receive(guest.Packet()));
  EXPECT_FALSE(host.Choose(31));
  ASSERT_TRUE(host.Choose(9));
  EXPECT_FALSE(host.Proposal(3, 33));
  EXPECT_TRUE(host.Proposal(3, 9));
  EXPECT_TRUE(host.Matches(2, 3, 9));
}

TEST(MatchSetSteps, RejectsStaleWrongAndRegressingSnapshots)
{
  SetSteps steps;
  steps.Begin(1, 2, 0, {1, 4});
  std::vector<u8> b{0x42, 0x53, 1, 2, 0, 2, 0, 255, 255, 255, 0, 255, 0};
  ASSERT_TRUE(steps.Receive(b));
  ASSERT_TRUE(steps.Lock(4));
  const auto before = b;
  auto withdrawn = b;
  withdrawn[5] = 0xff;
  EXPECT_FALSE(steps.Receive(withdrawn));
  EXPECT_EQ(steps.Turn().opponent, 2);
  b[12] = 1;
  b.push_back(9);
  ASSERT_TRUE(steps.Receive(b));
  EXPECT_FALSE(steps.Receive(before));
  for (int i : {0, 2, 3, 4, 5, 12, 13})
  {
    auto bad = b;
    --bad[i];
    EXPECT_FALSE(steps.Receive(bad)) << i;
  }
  b.push_back(1);
  EXPECT_FALSE(steps.Receive(b));
  EXPECT_EQ(steps.Turn().struck, 4);
  b[12] = 2;
  ASSERT_TRUE(steps.Receive(b));
  EXPECT_TRUE(steps.Turn().mine);
}

TEST(MatchSetSteps, PingCancellationNamesOnlyThePlayerWhoDeclined)
{
  for (const int cancel : {-1, 0, 1})
  {
    SetSteps players[2];
    for (u8 port : {u8{0}, u8{1}})
    {
      players[port].Begin(port, 1, -1, {});
      players[port].Measure(185);
    }
    ASSERT_TRUE(players[0].Receive(players[1].Packet()));
    ASSERT_TRUE(players[1].Receive(players[0].Packet()));
    for (auto& player : players)
      ASSERT_EQ(player.Tick(0), SetSteps::Outcome::Waiting);
    if (cancel >= 0)
    {
      ASSERT_TRUE(players[cancel].Answer(false));
      ASSERT_TRUE(players[1 - cancel].Receive(players[cancel].Packet()));
    }
    for (int port : {0, 1})
    {
      EXPECT_EQ(players[port].Tick(15'000'000), SetSteps::Outcome::Declined);
      EXPECT_EQ(players[port].DeclinedHere(), port == cancel);
      EXPECT_EQ(players[port].DeclinedThere(), 1 - port == cancel);
      EXPECT_EQ(players[port].DeclineText("Rival"), cancel < 0 ? "Connection check timed out" :
                port == cancel ? "You cancelled the match" : "Rival chose not to play at 185 ms");
    }
  }
}

TEST(MatchSetSteps, LatePingAndTimeouts)
{
  SetSteps host, guest;
  host.Begin(0, 1, -1, {});
  guest.Begin(1, 1, -1, {});
  host.Measure(180);
  guest.Measure(10);
  EXPECT_EQ(host.Tick(0), SetSteps::Outcome::Waiting);
  EXPECT_EQ(host.Tick(14'999'999), SetSteps::Outcome::Waiting);
  ASSERT_TRUE(host.Receive(guest.Packet()));
  ASSERT_TRUE(guest.Receive(host.Packet()));
  EXPECT_EQ(host.Tick(15'000'000), SetSteps::Outcome::Waiting);
  EXPECT_EQ(host.Turn().seconds, 15);
  EXPECT_TRUE(host.Answer(true));
  EXPECT_TRUE(guest.Answer(true));
  ASSERT_TRUE(host.Receive(guest.Packet()));
  EXPECT_EQ(host.Tick(16'000'000), SetSteps::Outcome::Waiting);
  EXPECT_EQ(host.Tick(64'000'000), SetSteps::Outcome::Waiting);
  EXPECT_TRUE(host.Turn().auto_lock);
  EXPECT_EQ(host.Tick(79'000'000), SetSteps::Outcome::Gone);
  guest.Begin(1, 2, 0, {});
  EXPECT_EQ(guest.Tick(0), SetSteps::Outcome::Waiting);
  EXPECT_EQ(guest.Tick(15'000'000), SetSteps::Outcome::Gone);
}

TEST(MatchSetSteps, DrawRestrikesAndDesyncKeepsStage)
{
  for (bool draw : {true, false})
  {
    SetSteps host, guest;
    host.Begin(0, 2, 1, {}, draw, draw ? 255 : 31);
    guest.Begin(1, 2, 1, {}, draw, draw ? 255 : 31);
    ASSERT_TRUE(host.Receive(guest.Packet()));
    ASSERT_TRUE(guest.Receive(host.Packet()));
    EXPECT_EQ(guest.Turn().auto_lock, draw);
    ASSERT_TRUE(host.Lock(1));
    ASSERT_TRUE(guest.Lock(4));
    ASSERT_TRUE(host.Receive(guest.Packet()));
    if (draw)
    {
      EXPECT_EQ(host.Turn().kind, SetTurn::Kind::Strike);
      EXPECT_EQ(host.Turn().allowed, 31);
      host.Tick(0);
      host.Tick(33'000'000);
      EXPECT_EQ(std::popcount(host.Turn().struck), 1);
    }
    else
    {
      EXPECT_EQ(host.Turn().stage, 31);
      EXPECT_FALSE(host.Ready());
      ASSERT_TRUE(guest.Receive(host.Packet()));
      ASSERT_TRUE(host.Receive(guest.Packet()));
      EXPECT_TRUE(host.Ready());
    }
  }
}

TEST(MatchSetSteps, EveryRankedStageReplacesCursorInBothProposalsAndSetup)
{
  for (const u8 stage : SetTurn{}.stages)
  {
    SCOPED_TRACE(static_cast<int>(stage));
    SetSteps host, guest;
    host.Begin(0, 2, 0, {1, 255});
    guest.Begin(1, 2, 0, {1, 255});
    ASSERT_TRUE(host.Receive(guest.Packet()));
    ASSERT_TRUE(guest.Receive(host.Packet()));
    ASSERT_TRUE(host.Lock(2));
    ASSERT_TRUE(guest.Receive(host.Packet()));
    ASSERT_TRUE(guest.Lock(4));
    ASSERT_TRUE(host.Receive(guest.Packet()));
    ASSERT_TRUE(host.Choose(stage == 1 ? 9 : 1));
    ASSERT_TRUE(host.Choose(stage == 4 ? 9 : 4));
    ASSERT_TRUE(guest.Receive(host.Packet()));
    ASSERT_TRUE(guest.Choose(stage));
    ASSERT_EQ(guest.Packet()[11], stage);
    ASSERT_TRUE(host.Receive(guest.Packet()));
    ASSERT_TRUE(guest.Receive(host.Packet()));
    std::array<Picks, 2> picks;
    for (u8 slot : {0, 1})
    {
      auto& pick = picks[slot];
      pick.character = slot ? 4 : 2;
      pick.stage = 2;  // the game's stage cursor
      ASSERT_TRUE((slot ? guest : host).FinalPick(&pick));
      const auto bytes = EncodePicks(pick, slot);
      ASSERT_EQ(bytes.size(), 21u);
      EXPECT_EQ(DecodePicks(bytes).stage, stage);
    }
    const auto wire = BuildSetup(picks, ChooseStage(picks[0].stage, picks[1].stage));
    ASSERT_EQ(omc_bpp0_check("1v1", wire.data(), wire.size(), nullptr, 0, 3), 0);
    auto setup = std::make_unique<omc_bpp0_setup>();
    ASSERT_EQ(omc_bpp0_setup_decode(setup.get(), wire.data(), wire.size()), 0);
    EXPECT_EQ(setup->init_block[0x12], 0);
    EXPECT_EQ(setup->init_block[0x13], stage);
  }
}
}  // namespace
