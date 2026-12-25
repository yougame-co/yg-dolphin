// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Two OMC0 sessions over a line that loses packets: every message one side waits for has to come
// again until it is there, also after its sender has gone on. Each pairing plays through its
// starts: the handshake, the picks, SETUP, BARRIER, READY and GO, then a short game and its result.
// ORCA_START_LOSS_PAIRINGS=3000 for a measurement.

#include <algorithm>
#include <array>
#include <cstdlib>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <gtest/gtest.h>

#include "Core/Omc/MatchSet.h"
#include "Core/Omc/OMC0/session.h"
#include "Core/Omc/Picks.h"
#include "Core/Omc/Signing.h"
#include "RecordFolder.h"

namespace
{
using namespace Omc;
constexpr char PROFILE[] = "toy@0";
constexpr u64 MS = 1000, FRAME = 16683, HUNG = 10'000 * MS;
constexpr u32 FIRST = 120, LAST = 165;

enum class Mode
{
  Plain,   // PROPOSALs only; the loser may ask for a rematch as often as they like
  Ranked,  // the set's steps in SELECT packets, then PROPOSALs
};

struct Packet
{
  u64 at;
  std::vector<u8> data;
};

struct Pairing;
struct Side
{
  Pairing* pairing = nullptr;
  int slot = 0;
  std::unique_ptr<omc0_session, decltype(&omc0_session_free)> session{nullptr, omc0_session_free};
  std::vector<Packet> inbox;
  u64 next = 0;  // its next frame; packets that came before the first were never read
  bool connected = false, choosing = false, proposed = false, theirs = false, barrier = false;
  bool ready = false, left = false;
  u64 acts_at = 0, ready_at = 0;
  unsigned starts = 0, results = 0;
  std::string why;
  SetSteps steps;
};

const std::array<std::shared_ptr<const omc_identity>, 2>& Players()
{
  static const auto players = [] {
    std::array<std::shared_ptr<const omc_identity>, 2> made;
    for (auto& me : made)
    {
      omc_key key{};
      if (omc_key_new(&key) == 0)
        me = Signing::Guest(key, PROFILE, 100);
    }
    return made;
  }();
  return players;
}

struct Pairing
{
  Pairing(Mode mode_, unsigned games_, double loss_, u32 seed, bool close_)
      : mode(mode_), games(games_), loss(loss_), close(close_), rng(seed)
  {
    for (int slot = 0; slot < 2; ++slot)
    {
      Side& s = sides[slot];
      s.pairing = this;
      s.slot = slot;
      s.next = Up(400 * MS);
      omc0_config c{};
      c.host = slot == 0;
      c.profile = PROFILE;
      c.build = "start test";
      c.secret = "loopback only";
      c.secret_len = 13;
      c.input_bytes = 4;
      c.first_frame = FIRST;
      c.hash_every = 30;
      c.frame_us = FRAME;
      c.delay = 1;
      c.max_prediction = 7;
      c.me = Players()[slot].get();
      c.unix_time = 100;
      c.ctx = &sides[1 - slot];
      c.send = [](void* ctx, const void* p, size_t n) {
        Side& to = *static_cast<Side*>(ctx);
        Pairing& pair = *to.pairing;
        if (pair.rng() / 4294967296.0 < pair.loss)
          return;
        const auto* data = static_cast<const u8*>(p);
        // 90 to 130 ms there and back, each packet its own time: they overtake each other too.
        to.inbox.push_back({pair.now + 45 * MS + pair.Up(20 * MS), {data, data + n}});
      };
      s.session.reset(omc0_session_new(&c));
      const u8 fp[32] = {1, 2, 3};
      omc0_offer_mode(s.session.get(), "1v1", fp);
    }
  }

  u64 Up(u64 most) { return rng() % (most + 1); }

  void Moved()
  {
    slowest = std::max(slowest, now - moved_at);
    moved_at = now;
  }

  void Choose(Side& s)
  {
    s.choosing = true;
    s.proposed = s.theirs = s.barrier = s.ready = false;
    s.acts_at = now + Up(400 * MS);
    if (mode == Mode::Ranked)
    {
      // Best of three to the last game: the wins alternate, and the loser picks from there.
      const int winner = s.results ? (s.results - 1) % 2 : -1;
      s.steps.Begin(static_cast<u8>(s.slot), s.results + 1, winner, {0xff, 0xff});
    }
  }

  // What Live does each frame with the session (HoldForPicks, Pick, AtStart).
  void Act(Side& s)
  {
    auto* session = s.session.get();
    if (!s.connected || s.left || s.results == games)
      return;
    if (s.choosing)
    {
      Picks mine;
      mine.ready = true;
      mine.character = static_cast<u8>(4 + s.slot);
      mine.stage = 1;
      bool go = now >= s.acts_at;
      if (mode == Mode::Ranked)
      {
        s.steps.Measure(110);
        const auto& turn = s.steps.Turn();
        if (go && turn.mine)
        {
          bool did = false;
          if (turn.kind == SetTurn::Kind::Fighter)
            did = s.steps.Lock(mine.character);
          else if (turn.allowed)
            for (int i = 0; i < 9 && !did; ++i)
              did = (turn.allowed >> i & 1) != 0 && s.steps.Choose(turn.stages[i]);
          if (did)
            Moved();
        }
        if (const auto out = s.steps.Tick(now); out != SetSteps::Outcome::Waiting && out != SetSteps::Outcome::Ready)
          s.left = true, s.why = "steps";
        const auto packet = s.steps.Packet();
        omc0_select(session, packet.data(), packet.size());
        go = s.steps.FinalPick(&mine);
      }
      if (go && !s.proposed)
      {
        const auto bytes = EncodePicks(mine, static_cast<u8>(s.slot));
        s.proposed = omc0_propose(session, bytes.data(), bytes.size()) == 0;
        Moved();
      }
      if (s.slot == 0 && s.proposed && s.theirs && omc0_setup(session, "test", 4, 1, 2) == 0)
        s.choosing = false;
    }
    else if (!s.ready && s.starts == s.results && now >= s.acts_at)
    {
      // Loaded and held at the first frame.
      if (s.slot == 0 && !s.barrier)
        s.barrier = omc0_barrier(session, "test", 4) == 0;
      if (s.barrier && omc0_ready(session, 7) == 0)
      {
        s.ready = true;
        s.ready_at = now;
        Moved();
      }
    }
  }

  void Frame(Side& s)
  {
    auto* session = s.session.get();
    std::ranges::stable_sort(s.inbox, {}, &Packet::at);
    size_t due = 0;
    for (; due < s.inbox.size() && s.inbox[due].at <= now; ++due)
    {
      // The socket is open from the first frame on.
      if (s.inbox[due].at + FRAME > now)
        omc0_receive(session, s.inbox[due].data.data(), s.inbox[due].data.size(), s.inbox[due].at);
    }
    s.inbox.erase(s.inbox.begin(), s.inbox.begin() + due);
    Act(s);
    const u8 input[4]{};
    omc0_add_input(session, s.slot, input);
    int n = 0;
    for (auto* e = omc0_update(session, now, &n); n--; ++e)
    {
      switch (e->type)
      {
      case OMC0_CONNECTED:
        s.connected = true;
        Moved();
        Choose(s);
        break;
      case OMC0_PROPOSAL:
      {
        // Live takes a pick only while it waits for the next match, and nobody says it again.
        if (!s.choosing)
          ++unread;
        const Picks theirs = DecodePicks({e->data, e->len});
        s.theirs = s.choosing && theirs.ready &&
                   (mode == Mode::Plain || s.steps.Proposal(theirs.character, theirs.stage));
        if (!s.theirs)
          s.left = true, s.why = "pick";
        break;
      }
      case OMC0_SELECT:
        if (s.choosing)
          s.steps.Receive({e->data, e->len});
        break;
      case OMC0_SETUP:
        s.choosing = false;
        s.acts_at = now + Up(400 * MS);
        if (s.slot)
          omc0_accept(session);
        Moved();
        break;
      case OMC0_BARRIER:
        s.barrier = true;
        break;
      case OMC0_START:
        ++s.starts;
        starts += s.slot;
        // Both were ready then. The host's own is one trip after the guest's READY, the guest's two.
        waits.push_back(now - std::max(sides[0].ready_at, sides[1].ready_at));
        Moved();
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
          r.ports[0].placement = 1;
          r.ports[1].port = 1;
          r.ports[1].placement = 2;
          omc0_finish(session, &r);
          Moved();
        }
        break;
      case OMC0_RESULT:
        ++s.results;
        Moved();
        if (s.results < games)
          Choose(s);
        break;
      case OMC0_LEFT:
      case OMC0_DESYNC:
      case OMC0_REJECTED:
        s.left = true;
        s.why = e->text ? e->text : "desync";
        break;
      default:
        break;
      }
      if (s.results == games && close && !s.left)
      {
        // This side closes its game the moment it has the last result.
        omc0_leave(session, "quit");
        s.left = true;
        s.why = "own";
        return;
      }
    }
  }

  // Empty when every game started and ended on both sides, else what it hung on.
  std::string Play()
  {
    const auto done = [&](const Side& s) { return s.results == games; };
    while (!done(sides[0]) || !done(sides[1]))
    {
      Side& s = sides[0].next <= sides[1].next ? sides[0] : sides[1];
      now = s.next;
      s.next += FRAME;
      if (!s.left || !done(s))
        Frame(s);
      for (const Side& each : sides)
      {
        if (each.left && !done(each))
          return fmt::format("P{} left ({}) in game {}", each.slot + 1, each.why, each.results + 1);
      }
      if (now - moved_at > HUNG)
        break;
    }
    if (done(sides[0]) && done(sides[1]))
      return {};
    std::string at = "hung:";
    for (const Side& each : sides)
      at += fmt::format(" P{} game {} connected {} choosing {} proposed {} theirs {} barrier {} ready {} "
                        "starts {};", each.slot + 1, each.results + 1, each.connected, each.choosing,
                        each.proposed, each.theirs, each.barrier, each.ready, each.starts);
    return at;
  }

  Mode mode;
  unsigned games;
  double loss;
  bool close;
  std::mt19937 rng;
  std::array<Side, 2> sides;
  u64 now = 0, moved_at = 0, slowest = 0;
  unsigned starts = 0, unread = 0;
  std::vector<u64> waits;
};

unsigned Pairings()
{
  const char* asked = std::getenv("ORCA_START_LOSS_PAIRINGS");
  return asked ? static_cast<unsigned>(std::strtoul(asked, nullptr, 10)) : 150;
}

// 0, 15 or 50 packets lost in a thousand.
class OmcStartLoss : public testing::TestWithParam<std::tuple<Mode, int, bool>>
{
};
}  // namespace

TEST_P(OmcStartLoss, EveryGameStartsAndEndsOnBothSides)
{
  const auto [mode, loss, close] = GetParam();
  const unsigned pairings = Pairings();
  // A set to its third game, or three games and a rematch.
  const unsigned games = mode == Mode::Ranked ? 3 : 4;
  unsigned bad = 0, starts = 0, unread = 0;
  u64 slowest = 0;
  std::vector<u64> waits;
  Omc::Test::RequireOwnRecordFolder();
  ASSERT_TRUE(Players()[0] && Players()[1]);
  for (u32 seed = 0; seed < pairings; ++seed)
  {
    Pairing pair(mode, games, loss / 1000.0, seed, close);
    const std::string hung = pair.Play();
    if (!hung.empty() && ++bad <= 10)
      ADD_FAILURE() << "pairing " << seed << ": " << hung;
    starts += pair.starts;
    unread += pair.unread;
    slowest = std::max(slowest, pair.slowest);
    waits.insert(waits.end(), pair.waits.begin(), pair.waits.end());
  }
  EXPECT_EQ(bad, 0u);
  EXPECT_EQ(starts, pairings * games);
  EXPECT_EQ(unread, 0u);
  ASSERT_FALSE(waits.empty());
  std::ranges::sort(waits);
  const auto at = [&](double part) { return waits[static_cast<size_t>((waits.size() - 1) * part)] / MS; };
  fmt::print("START-LOSS {} loss {:.1f}% close {}: {} pairings, {} starts, {} bad, {} picks unread, both "
             "ready to START ms median {} p99 {} worst {}, longest step {} ms\n",
             mode == Mode::Ranked ? "ranked" : "plain", loss / 10.0, close, pairings, starts, bad, unread,
             at(0.5), at(0.99), at(1), slowest / MS);
}

INSTANTIATE_TEST_SUITE_P(Lines, OmcStartLoss,
                         testing::Combine(testing::Values(Mode::Plain, Mode::Ranked),
                                          testing::Values(0, 15, 50), testing::Bool()));
