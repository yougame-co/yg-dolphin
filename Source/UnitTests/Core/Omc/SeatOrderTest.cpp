// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The seat order: the player rooms list first (player 0, a queue's slot 0, a friend's room's host)
// is P1 on every client, whoever connects or says HELLO first. Player 0 hosts the OMC0 session.
// The host's SETUP puts its own player on port 0 and the guest on port 1, and each side plays the
// port that SETUP gives it. So both clients show the same P1 and P2, on the character select and
// in the match. Two players who both think they are player 0 (or 1) never meet: each side ends
// "unreachable". Neither ends up on the other's port.

#include <array>
#include <bit>
#include <deque>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/Omc/OMC0/session.h"
#include "Core/Omc/QueueRules.h"
#include "Core/Omc/SecondSeat.h"

namespace
{
using Omc::QueueRules::Hosts;
using Omc::QueueRules::QueuePlayer;
using Omc::QueueRules::RoomPlayer;

constexpr u64 TICK_US = 16683;

// One copy's OMC0 session, on a loopback to the other's.
struct Seat
{
  omc0_session* s = nullptr;
  Seat* peer = nullptr;
  std::deque<std::vector<u8>> box;
  bool connected = false;
  std::optional<std::pair<u8, u8>> setup;  // (this side's ports, the other side's), from SETUP
  std::string left;                        // OMC0_LEFT's reason
};

void SendTo(void* ctx, const void* p, size_t n)
{
  const auto* bytes = static_cast<const u8*>(p);
  static_cast<Seat*>(ctx)->peer->box.emplace_back(bytes, bytes + n);
}

void Open(Seat* seat, Seat* peer, bool host)
{
  static const u8 fp[32] = {7, 7, 7};
  seat->peer = peer;
  omc0_config c{};
  c.host = host;
  c.secret = "seat order test";
  c.secret_len = 15;
  c.profile = "test@0";
  c.build = "test";
  c.input_bytes = 4;
  c.first_frame = 100;
  c.hash_every = 10;
  c.frame_us = static_cast<u32>(TICK_US);
  c.delay = 1;
  c.max_prediction = 7;
  c.send = SendTo;
  c.ctx = seat;
  // As a YouGame match opens (Live::Open: MEET_US with a link): a peer never heard ends it.
  c.meet_us = OMC_MEET_US;
  seat->s = omc0_session_new(&c);
  ASSERT_NE(seat->s, nullptr);
  ASSERT_EQ(omc0_offer_mode(seat->s, "1v1", fp), 0);
}

// What one copy does in a frame: read what came, then update. The host sets the match up as Live's
// Pick does: its own player on port 0, the guest's on port 1.
void Step(Seat* seat, u64 now)
{
  static const u8 setup[8] = {0, 0, 0, 7, 0, 0, 0, 99};
  for (; !seat->box.empty(); seat->box.pop_front())
    omc0_receive(seat->s, seat->box.front().data(), seat->box.front().size(), now);
  int n = 0;
  for (const omc0_event* e = omc0_update(seat->s, now, &n); n--; ++e)
  {
    switch (e->type)
    {
    case OMC0_CONNECTED:
      seat->connected = true;
      // Only the host's call takes: a guest's is refused.
      omc0_setup(seat->s, setup, sizeof setup, 1 << 0, 1 << 1);
      break;
    case OMC0_SETUP:
      seat->setup = std::pair{e->ports, e->their_ports};
      break;
    case OMC0_LEFT:
      seat->left = e->text ? e->text : "";
      break;
    default:
      break;
    }
  }
}

// Rooms' two players, `player[i]` the number copy i was given, `first` the copy that starts
// `head_start` ticks before the other.
struct Pair
{
  explicit Pair(std::array<int, 2> player, int starts = 0, int ahead = 0)
      : first(starts), head_start(ahead)
  {
    Open(&seats[0], &seats[1], Hosts(player[0]));
    Open(&seats[1], &seats[0], Hosts(player[1]));
  }
  ~Pair()
  {
    for (Seat& seat : seats)
      omc0_session_free(seat.s);
  }

  // Until both have a SETUP or have left, or `ticks` ran out.
  void Run(int ticks)
  {
    for (; tick < ticks; ++tick)
    {
      const u64 now = TICK_US * static_cast<u64>(tick);
      for (int i : {first, 1 - first})
      {
        if (i == first || tick >= head_start)
          Step(&seats[i], now);
      }
      if ((seats[0].setup || !seats[0].left.empty()) && (seats[1].setup || !seats[1].left.empty()))
        return;
    }
  }

  // The port copy i plays in the match.
  int Port(int i) const { return std::countr_zero(seats[i].setup->first); }

  std::array<Seat, 2> seats;
  int first, head_start;
  int tick = 0;
};
}  // namespace

// The numbers both copies get from rooms: always one player 0 and one player 1, whatever order
// they joined or connected in.
TEST(OmcSeatOrder, RoomsNumberThePairOnceForBothCopies)
{
  EXPECT_EQ(QueuePlayer(0), 0);
  EXPECT_EQ(QueuePlayer(1), 1);
  // A friend's room: its host is player 0, even when its id sorts after the other's.
  EXPECT_EQ(RoomPlayer("zed", "zed", "amy"), 0);
  EXPECT_EQ(RoomPlayer("zed", "amy", "zed"), 1);
  // No host named: the lower id, on both copies.
  EXPECT_EQ(RoomPlayer("", "amy", "zed"), 0);
  EXPECT_EQ(RoomPlayer("", "zed", "amy"), 1);
  for (const char* host : {"", "amy", "zed"})
    EXPECT_EQ(RoomPlayer(host, "amy", "zed") + RoomPlayer(host, "zed", "amy"), 1) << host;
}

// Player 0 hosts and picks on P1's panel, player 1 is the guest on P2's: the panels each copy
// shows on the character select are the ports the match gives them.
TEST(OmcSeatOrder, TheRostersFirstSeatHostsAndPicksOnP1)
{
  EXPECT_TRUE(Hosts(0));
  EXPECT_FALSE(Hosts(1));
  for (int player : {0, 1})
  {
    const auto ports = Omc::SecondSeat::SelectPorts(Hosts(player));
    EXPECT_EQ(int{ports.own}, player) << player;
    EXPECT_EQ(int{ports.other}, 1 - player) << player;
  }
}

// P1 is player 0's on both copies, as host and as guest, whichever copy starts first and however
// long before the other.
class OmcSeatOrderStart : public testing::TestWithParam<std::pair<int, int>>
{
};

TEST_P(OmcSeatOrderStart, P1IsTheRostersFirstSeatWhoeverConnectsFirst)
{
  const auto [first, head_start] = GetParam();
  for (const auto players : {std::array{0, 1}, std::array{1, 0}})
  {
    Pair pair(players, first, head_start);
    pair.Run(head_start + 600);
    for (int i = 0; i < 2; ++i)
    {
      const Seat& seat = pair.seats[i];
      ASSERT_TRUE(seat.connected) << "copy " << i;
      ASSERT_TRUE(seat.setup.has_value()) << "copy " << i;
      EXPECT_EQ(seat.left, "") << "copy " << i;
      // Player 0 plays port 0 (P1), player 1 port 1 (P2), and each knows the other's.
      EXPECT_EQ(pair.Port(i), players[i]) << "copy " << i;
      EXPECT_EQ(int{seat.setup->second}, 1 << (1 - players[i])) << "copy " << i;
      // The panel it picked on is that port.
      EXPECT_EQ(int{Omc::SecondSeat::SelectPorts(Hosts(players[i])).own}, pair.Port(i))
          << "copy " << i;
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Omc0, OmcSeatOrderStart,
                         testing::Values(std::pair{0, 0}, std::pair{0, 30}, std::pair{1, 30},
                                         std::pair{0, 600}, std::pair{1, 600}));

// Two copies that both think they are player 0 (or both 1) never meet: each drops the other's
// packets as its own, so neither picks a port, and each ends "unreachable" once the meet window
// is up. A YouGame match gives up sooner (CONNECT_BY) and searches again. It never hangs.
TEST(OmcSeatOrder, TwoCopiesWithTheSameNumberNeverMeet)
{
  constexpr int WINDOW = static_cast<int>(OMC_MEET_US / TICK_US) + 120;
  for (const int player : {0, 1})
  {
    Pair pair({player, player});
    pair.Run(WINDOW);
    for (int i = 0; i < 2; ++i)
    {
      EXPECT_FALSE(pair.seats[i].connected) << player << ", copy " << i;
      EXPECT_FALSE(pair.seats[i].setup.has_value()) << player << ", copy " << i;
      EXPECT_EQ(pair.seats[i].left, "unreachable") << player << ", copy " << i;
    }
  }
}
