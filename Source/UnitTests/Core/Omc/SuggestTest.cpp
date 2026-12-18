// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Input suggestions (gap analysis §6, 12-16): the pad sampler's change filter, and libomc's optional
// SUGGEST message between two sessions over a link slower than the input delay.

#include <array>
#include <cstring>
#include <deque>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/Omc/PadSampler.h"
#include "omc/record.h"
#include "Core/Omc/OMC0/session.h"

namespace
{
constexpr u32 FIRST = 100, EVERY = 10, LAST = 400;
constexpr int LINK = 2;   // ticks a packet takes: one more than the input delay, so each change arrives late
constexpr int CHANGE = 7;  // ticks between input changes
// A suggestion leaves as the pad changes, mid-frame, so it gets there sooner than the next frame's input packet.
constexpr int SUGGEST_LINK = 1;

int g_tick = 0;

struct Side
{
  omc0_session* s = nullptr;
  Side* peer = nullptr;
  int port = 0;
  bool over = false, desync = false;
  u64 state = 0;
  std::array<u64, 64> saved{};
  std::deque<std::pair<int, std::vector<u8>>> box;  // (arrival tick, packet)
  int lie = 0;  // added to the suggestions this side sends (a peer whose suggestions are wrong)
  bool stood = false;  // stood still last tick (the lead only updates when a frame runs)
};

void SendTo(void* ctx, const void* p, size_t n)
{
  Side* const to = static_cast<Side*>(ctx)->peer;
  to->box.emplace_back(g_tick + LINK,
                       std::vector<u8>(static_cast<const u8*>(p), static_cast<const u8*>(p) + n));
}

u8 InputAt(int port, int tick)
{
  return static_cast<u8>(1 + port * 10 + (tick / CHANGE) % 5);
}

void Frame(Side* d, u64 now)
{
  static const u8 setup[8] = {0, 0, 0, 7, 0, 0, 0, 99};
  while (!d->box.empty() && d->box.front().first <= g_tick)
  {
    const auto& packet = d->box.front().second;
    const int theirs = omc0_receive(d->s, packet.data(), packet.size(), now);
    // A SUGGEST (type 36) only feeds predictions: it never says "this address is theirs", so a
    // captured one replayed from elsewhere can't move the peer's address (review of c436f54a43).
    if (packet.size() > 5 && packet[5] == 36)
    {
      EXPECT_EQ(theirs, 0);
      EXPECT_EQ(omc0_receive(d->s, packet.data(), packet.size(), now), 0);  // and a replay of it
    }
    d->box.pop_front();
  }
  const u8 input[4] = {InputAt(d->port, g_tick), 0, 0, 0};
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
      omc0_ready(d->s, 7);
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
        omc0_add_hash(d->s, e->frame, d->state);
      if (e->frame == LAST)
      {
        omc_result r{};
        r.final_frame = LAST;
        r.final_l1 = d->state;
        r.n_ports = 2;
        r.ports[0].placement = 1;
        r.ports[1].port = 1;
        r.ports[1].placement = 2;
        omc0_finish(d->s, &r);
      }
      break;
    case OMC0_DESYNC:
      d->desync = true;
      [[fallthrough]];
    case OMC0_RESULT:
    case OMC0_LEFT:
      d->over = true;
      break;
    default:
      break;
    }
  }
}

// Between frames: the pad changed, so a side that suggests sends what its next frame read will give.
void BetweenFrames(Side* d)
{
  // A liar suggests every frame, always wrong; an honest side only when its pad changes.
  if (d->over || (!d->lie && InputAt(d->port, g_tick + 1) == InputAt(d->port, g_tick)))
    return;
  const u8 next[4] = {static_cast<u8>(InputAt(d->port, g_tick + 1) + d->lie), 0, 0, 0};
  std::array<u8, 1200> packet;
  const std::size_t n = omc0_suggest_packet(d->s, d->port, next, packet.data(), packet.size());
  if (n)
  {
    auto& box = d->peer->box;
    auto at = box.begin();
    while (at != box.end() && at->first <= g_tick + SUGGEST_LINK)
      ++at;
    box.emplace(at, g_tick + SUGGEST_LINK,
                std::vector<u8>(packet.begin(), packet.begin() + static_cast<long>(n)));
  }
}

struct Outcome
{
  u64 state[2];
  u64 input_hash[2];
  bool desync = false, done = false;
  omc0_stats stats[2];
  omc0_suggest_stats sug[2];
  std::size_t first_packet[2];  // a SUGGEST packet's size, when one could be made (0 if not)
};

Outcome Play(int host_suggests, int guest_suggests, int guest_lies = 0)
{
  static const u8 fp[32] = {1, 2, 3};
  Side h, g;
  g.port = 1, g.lie = guest_lies;
  h.peer = &g, g.peer = &h;
  for (int i = 0; i < 2; ++i)
  {
    Side* const d = i ? &g : &h;
    omc0_config c{};
    c.host = i == 0;
    c.secret = "suggest test";
    c.secret_len = 12;
    c.profile = "test@0";
    c.build = "test";
    c.input_bytes = 4;
    c.first_frame = FIRST;
    c.hash_every = EVERY;
    c.frame_us = 16683;
    c.delay = 1;
    c.max_prediction = 7;
    c.send = SendTo;
    c.ctx = d;
    c.suggest = i ? guest_suggests : host_suggests;
    d->s = omc0_session_new(&c);
    EXPECT_NE(d->s, nullptr);
    omc0_offer_mode(d->s, "1v1", fp);
  }
  Outcome o{};
  u64 now = 0;
  for (g_tick = 0; g_tick < 2000 && !(h.over && g.over); ++g_tick, now += 16683)
  {
    // Live trims its pace from frames_ahead; here a side more than 3/4 of a frame ahead stands still a tick, so
    // both play in phase as they do in a match.
    for (Side* d : {&h, &g})
    {
      omc0_stats st{};
      omc0_get_stats(d->s, &st);
      d->stood = !d->stood && !d->over && st.frames_ahead > 0.75f;
      if (!d->stood)
        Frame(d, now);
    }
    BetweenFrames(&h);
    BetweenFrames(&g);
  }
  o.done = h.over && g.over;
  o.desync = h.desync || g.desync;
  for (int i = 0; i < 2; ++i)
  {
    Side* const d = i ? &g : &h;
    o.state[i] = d->state;
    o.input_hash[i] = omc_record_input_hash(omc0_session_record(d->s), LAST);
    omc0_get_stats(d->s, &o.stats[i]);
    omc0_get_suggest(d->s, &o.sug[i]);
    omc0_session_free(d->s);
  }
  return o;
}
}  // namespace

TEST(OmcSuggest, ChangeFilterPassesOnlyChanges)
{
  Omc::ChangeFilter f;
  const std::array<u8, 4> a{1, 2, 3, 4}, b{1, 2, 3, 5};
  EXPECT_TRUE(f.Feed(a));   // the first reading
  EXPECT_FALSE(f.Feed(a));  // the same again
  EXPECT_TRUE(f.Feed(b));
  EXPECT_FALSE(f.Feed(b));
  f.Reset();
  EXPECT_TRUE(f.Feed(b));  // a new match: passes again
}

TEST(OmcSuggest, ChangeFilterFollowsTheGamesMap)
{
  // A game that only cares about byte 0 and about byte 1 in zones of 64.
  Omc::ChangeFilter f([](std::span<const u8> before, std::span<const u8> after) {
    return before[0] != after[0] || before[1] / 64 != after[1] / 64;
  });
  EXPECT_TRUE(f.Feed(std::array<u8, 2>{0, 10}));
  EXPECT_FALSE(f.Feed(std::array<u8, 2>{0, 40}));  // same zone
  EXPECT_TRUE(f.Feed(std::array<u8, 2>{0, 70}));
  EXPECT_TRUE(f.Feed(std::array<u8, 2>{1, 70}));
}

// An older build offers nothing (no HELLO field 10): suggestions stay off on both sides, none is ever made,
// and the match plays as before.
TEST(OmcSuggest, OffWhenTheOtherSideDoesNotOfferThem)
{
  const Outcome o = Play(1, 0);
  ASSERT_TRUE(o.done);
  EXPECT_FALSE(o.desync);
  for (int i = 0; i < 2; ++i)
  {
    EXPECT_EQ(o.sug[i].negotiated, 0);
    EXPECT_EQ(o.sug[i].sent, 0u);
    EXPECT_EQ(o.sug[i].received, 0u);
    EXPECT_EQ(o.sug[i].used, 0u);
  }
}

// Over a link one frame slower than the delay, every input change rolls back without suggestions. With them the
// guess is right in time: fewer rollbacks, and the same match to the last bit (states and recorded inputs).
TEST(OmcSuggest, FewerRollbacksSameMatch)
{
  const Outcome off = Play(0, 0), on = Play(1, 1);
  ASSERT_TRUE(off.done && on.done);
  EXPECT_FALSE(off.desync || on.desync);
  EXPECT_GT(off.stats[0].rollbacks + off.stats[1].rollbacks, 0u);  // the link is slow enough to need them
  for (int i = 0; i < 2; ++i)
  {
    EXPECT_EQ(on.sug[i].negotiated, 1);
    EXPECT_GT(on.sug[i].sent, 0u);
    EXPECT_EQ(on.sug[i].hurt, 0u);
    EXPECT_LE(on.stats[i].rollbacks, off.stats[i].rollbacks) << "side " << i;
    if (off.stats[i].rollbacks > 0)  // the side that ran ahead and guessed
    {
      EXPECT_GT(on.sug[i].helped, 0u) << "side " << i;
      EXPECT_LT(on.stats[i].rollbacks, off.stats[i].rollbacks) << "side " << i;
    }
    // Confirmed inputs never change: the same states and the same recorded inputs.
    EXPECT_EQ(on.state[i], off.state[i]);
    EXPECT_EQ(on.input_hash[i], off.input_hash[i]);
  }
  EXPECT_EQ(on.state[0], on.state[1]);
}

// A peer whose suggestions are wrong: the judge stops following them, and the match is still the same.
TEST(OmcSuggest, JudgeSetsAsideWrongSuggestions)
{
  const Outcome off = Play(0, 0), lied = Play(1, 1, 3);
  ASSERT_TRUE(lied.done);
  EXPECT_FALSE(lied.desync);
  EXPECT_GT(lied.sug[0].hurt, 0u);       // the host followed the guest's wrong suggestions at first
  EXPECT_GT(lied.sug[0].judge_off, 0u);  // then set them aside
  EXPECT_EQ(lied.state[0], off.state[0]);
  EXPECT_EQ(lied.input_hash[0], off.input_hash[0]);
}
