// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Time sync v2 (Core/Omc/TimeSync2.h, timesync/DESIGN.md): on by default (ORCA_TIMESYNC_V2=0 switches it
// off), the dead band and caps of its trim, the spacing of whole frames without their wait, CatchUp's
// one-frame cap on slow repayment, and libomc's negotiation: a pair where either side doesn't offer it runs
// as before, the whole-frame wait included.

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Core/Omc/OMC0/session.h"
#include "Core/Omc/TimeSync2.h"
#include "Core/Rollback/CatchUp.h"
#include "omc/record.h"

using Omc::TimeSync2;
using Rollback::CatchUp;

namespace
{
constexpr double FRAME = 16683;
}

// From a quarter millisecond behind to 8 ms ahead: no change. A small phase only moves 3-deep rollbacks
// from one side to the other, and the side that re-ran keeps its margin for the rest of a burst.
TEST(OmcTimeSync2, LeavesASmallPhaseAlone)
{
  EXPECT_EQ(TimeSync2::PerFrameUs(0, FRAME), 0);
  EXPECT_EQ(TimeSync2::PerFrameUs(-250, FRAME), 0);
  EXPECT_EQ(TimeSync2::PerFrameUs(8000, FRAME), 0);
  EXPECT_EQ(TimeSync2::PerFrameUs(4000, FRAME), 0);
  EXPECT_LT(TimeSync2::PerFrameUs(-251, FRAME), 0);
  EXPECT_GT(TimeSync2::PerFrameUs(8001, FRAME), 0);
}

// Beyond the dead band, in proportion to the error, reaching 1% faster three frames behind and 0.5%
// slower three frames ahead, never more.
TEST(OmcTimeSync2, TrimIsProportionalAndCapped)
{
  EXPECT_NEAR(TimeSync2::PerFrameUs(-FRAME, FRAME), -0.010 * FRAME / 3, 1e-9);
  EXPECT_NEAR(TimeSync2::PerFrameUs(-3 * FRAME, FRAME), -0.010 * FRAME, 1e-9);
  EXPECT_NEAR(TimeSync2::PerFrameUs(-30 * FRAME, FRAME), -0.010 * FRAME, 1e-9);
  EXPECT_NEAR(TimeSync2::PerFrameUs(1.5 * FRAME, FRAME), 0.005 * FRAME / 2, 1e-9);
  EXPECT_NEAR(TimeSync2::PerFrameUs(3 * FRAME, FRAME), 0.005 * FRAME, 1e-9);
  EXPECT_NEAR(TimeSync2::PerFrameUs(30 * FRAME, FRAME), 0.005 * FRAME, 1e-9);
  EXPECT_EQ(TimeSync2::PerFrameUs(std::numeric_limits<double>::quiet_NaN(), FRAME), 0);
  EXPECT_EQ(TimeSync2::PerFrameUs(-FRAME, 0), 0);
}

// On unless ORCA_TIMESYNC_V2 is exactly "0": unset, "1" or anything else offers it.
TEST(OmcTimeSync2, OnByDefaultAndZeroSwitchesItOff)
{
  EXPECT_TRUE(TimeSync2::OfferedFrom(""));
  EXPECT_TRUE(TimeSync2::OfferedFrom("1"));
  EXPECT_FALSE(TimeSync2::OfferedFrom("0"));
  for (const char* other : {"2", "on", "off", "00", " 0", "0 "})
    EXPECT_TRUE(TimeSync2::OfferedFrom(other)) << other;
}

// Test runs only (ORCA_TIMESYNC_V2_AHEAD_MS): the ahead edge of the dead band moves; a value that isn't a
// plain number from 0 to 50 ms keeps 8 ms. The behind side and the caps don't change.
TEST(OmcTimeSync2, AheadEdgeIsTunableForTests)
{
  EXPECT_EQ(TimeSync2::AheadDeadUsFrom(""), TimeSync2::AHEAD_DEAD_US);
  EXPECT_EQ(TimeSync2::AheadDeadUsFrom("8"), 8000);
  EXPECT_EQ(TimeSync2::AheadDeadUsFrom("4"), 4000);
  EXPECT_EQ(TimeSync2::AheadDeadUsFrom("2.5"), 2500);
  EXPECT_EQ(TimeSync2::AheadDeadUsFrom("0"), 0);
  EXPECT_EQ(TimeSync2::AheadDeadUsFrom("50"), 50000);
  EXPECT_EQ(TimeSync2::AheadDeadUsFrom("4.125"), 4125);
  EXPECT_EQ(TimeSync2::AheadDeadUsFrom("0.05"), 50);
  for (const char* bad : {"-1", "51", "4ms", " 4", "abc", "nan", "inf", "1e9", "2.", ".5", "1.2345", "50.5", "4.-5", "0.-0", "+4"})
    EXPECT_EQ(TimeSync2::AheadDeadUsFrom(bad), TimeSync2::AHEAD_DEAD_US) << bad;

  EXPECT_EQ(TimeSync2::PerFrameUs(4000, FRAME, 4000), 0);
  EXPECT_GT(TimeSync2::PerFrameUs(4001, FRAME, 4000), 0);
  EXPECT_EQ(TimeSync2::PerFrameUs(4001, FRAME), 0);
  EXPECT_EQ(TimeSync2::PerFrameUs(4001, FRAME, 2000), TimeSync2::PerFrameUs(4001, FRAME, 4000));
  EXPECT_EQ(TimeSync2::PerFrameUs(-251, FRAME, 2000), TimeSync2::PerFrameUs(-251, FRAME));
  EXPECT_NEAR(TimeSync2::PerFrameUs(30 * FRAME, FRAME, 0), 0.005 * FRAME, 1e-9);

  TimeSync2 narrow, standard;
  narrow.SetAheadDeadUs(2000);
  EXPECT_EQ(narrow.AheadDeadUs(), 2000);
  EXPECT_EQ(standard.AheadDeadUs(), TimeSync2::AHEAD_DEAD_US);
  double a = 0, b = 0;
  for (int i = 0; i < TimeSync2::WINDOW; ++i)
    a = narrow.OnFirstRun(true, 3000, FRAME).Us(FRAME), b = standard.OnFirstRun(true, 3000, FRAME).Us(FRAME);
  EXPECT_GT(a, 0);
  EXPECT_EQ(b, 0);
  narrow.SetAheadDeadUs(std::numeric_limits<double>::quiet_NaN());
  EXPECT_EQ(narrow.AheadDeadUs(), TimeSync2::AHEAD_DEAD_US);
  narrow.SetAheadDeadUs(-5);
  EXPECT_EQ(narrow.AheadDeadUs(), TimeSync2::AHEAD_DEAD_US);
}

// The error is half the difference of the two sides' leads, in microseconds: + this side ahead.
TEST(OmcTimeSync2, ErrorIsHalfTheDifferenceOfTheLeads)
{
  EXPECT_NEAR(TimeSync2::ErrorUs(5, 3, FRAME), FRAME, 1e-9);
  EXPECT_NEAR(TimeSync2::ErrorUs(3, 5, FRAME), -FRAME, 1e-9);
  EXPECT_EQ(TimeSync2::ErrorUs(4, 4, FRAME), 0);
}

// Whole frames without their wait only when more than a frame and 10 ms behind: then the frames beyond
// the 10 ms, rounded up past the next whole frame (two just past the threshold, which leaves this side
// at most 6.7 ms ahead, inside the dead band), at most three. Never when ahead.
TEST(OmcTimeSync2, SkipsOnlyFarBehind)
{
  EXPECT_EQ(TimeSync2::SkipsFor(-(FRAME + 10000), FRAME), 0);
  EXPECT_EQ(TimeSync2::SkipsFor(-(FRAME + 10001), FRAME), 2);
  EXPECT_EQ(TimeSync2::SkipsFor(-(2 * FRAME + 9999), FRAME), 2);
  EXPECT_EQ(TimeSync2::SkipsFor(-(2 * FRAME + 10001), FRAME), 3);
  EXPECT_EQ(TimeSync2::SkipsFor(-(3 * FRAME + 10001), FRAME), 3);
  // Where the last skip leaves it: never further ahead than the dead band.
  for (double behind = FRAME + 10001; behind < 3 * FRAME + 10000; behind += 997)
    EXPECT_LE(TimeSync2::SkipsFor(-behind, FRAME) * FRAME - behind, TimeSync2::AHEAD_DEAD_US) << behind;
  EXPECT_EQ(TimeSync2::SkipsFor(-(20 * FRAME), FRAME), 3);
  EXPECT_EQ(TimeSync2::SkipsFor(10 * FRAME, FRAME), 0);
  EXPECT_EQ(TimeSync2::SkipsFor(0, FRAME), 0);
  EXPECT_EQ(TimeSync2::SkipsFor(std::numeric_limits<double>::quiet_NaN(), FRAME), 0);
}

namespace
{
// Runs `frames` first runs with a constant error; returns the first runs that skipped their wait.
std::vector<int> SkippedFrames(TimeSync2& ts, int frames, bool measured, double error_us)
{
  std::vector<int> skipped;
  for (int i = 0; i < frames; ++i)
  {
    if (ts.OnFirstRun(measured, error_us, FRAME).skip)
      skipped.push_back(ts.FirstRuns());
  }
  return skipped;
}
}  // namespace

// Far behind from the start: nothing in the first 120 first runs; then at most three, at least five
// frames apart, each a whole frame shorter.
TEST(OmcTimeSync2, SkipsAreSpacedAndNeverEarly)
{
  TimeSync2 ts;
  // The first window after the first 120 first runs ends at 150: three skips at 150, 155 and 160.
  const std::vector<int> skipped = SkippedFrames(ts, 179, true, -10 * FRAME);
  ASSERT_EQ(skipped.size(), 3u);
  EXPECT_GT(skipped.front(), TimeSync2::NO_SKIP_BEFORE);
  EXPECT_EQ(skipped.front(), 150);
  for (std::size_t i = 1; i < skipped.size(); ++i)
    EXPECT_GE(skipped[i] - skipped[i - 1], TimeSync2::SKIP_EVERY);
  EXPECT_EQ(ts.Skips(), 3);
  EXPECT_EQ(ts.SkipsLeft(), 0);
}

// Still far behind (a PC that can't catch up): one batch per lag episode, never another, however long. Once
// the error was back inside the dead band, a new episode may have its batch, two windows after the last skip.
TEST(OmcTimeSync2, OneBatchPerLagEpisode)
{
  TimeSync2 ts;
  EXPECT_EQ(SkippedFrames(ts, 900, true, -10 * FRAME).size(), 3u);
  EXPECT_EQ(ts.Batches(), 1);
  EXPECT_TRUE(ts.InEpisode());
  // Partly recovered, still behind past the dead band: the same episode.
  EXPECT_EQ(SkippedFrames(ts, 300, true, -2 * FRAME).size(), 0u);
  // In step for a window: the episode ends.
  EXPECT_EQ(SkippedFrames(ts, TimeSync2::WINDOW, true, 0).size(), 0u);
  EXPECT_FALSE(ts.InEpisode());
  // Behind again: a new batch, at the next window.
  const auto again = SkippedFrames(ts, 2 * TimeSync2::WINDOW, true, -10 * FRAME);
  EXPECT_EQ(again.size(), 3u);
  EXPECT_EQ(ts.Batches(), 2);
}

// The review's case: both means trail the phase (this side's over 32 frames, theirs a SYNC and a link
// older), so right after a batch the error looks only half recovered. Started 1.6 to 5 frames behind,
// this side must not re-arm, or keep speeding up on the stale error, and land more than the dead band
// ahead. (Just past the threshold the trim alone may close it before the first batch: no batch then.)
TEST(OmcTimeSync2, NoRearmUntilTheBatchIsVisible)
{
  for (const double start : {-(FRAME + 10001), -3.1 * FRAME, -4.0 * FRAME, -5.0 * FRAME})
  {
    TimeSync2 ts;
    std::vector<double> phase;  // this side's true lead at each first run
    double p = start, most = start;
    for (int i = 0; i < 900; ++i)
    {
      phase.push_back(p);
      const auto mean = [&](int from, int n) {
        double sum = 0;
        int k = 0;
        for (int j = std::max(0, from - n + 1); j <= from; ++j)
          sum += phase[j], ++k;
        return sum / k;
      };
      const int now = static_cast<int>(phase.size()) - 1;
      const double ours = mean(now, 32), theirs = mean(std::max(0, now - 14), 32);
      const auto step = ts.OnFirstRun(true, (ours + theirs) / 2, FRAME);
      p += step.skip ? FRAME : 0;  // a frame without its wait: this side a frame further along
      p -= step.trim_us;           // a longer frame: this side's lead shrinks
      most = std::max(most, p);
    }
    EXPECT_LE(most, TimeSync2::AHEAD_DEAD_US) << start;
    EXPECT_LE(ts.Batches(), 1) << start;
    EXPECT_NEAR(p, 0, TimeSync2::AHEAD_DEAD_US) << start;
  }
}

// The side ahead never skips and never waits: its frames are only ever a little longer.
TEST(OmcTimeSync2, TheSideAheadNeverSkips)
{
  TimeSync2 ts;
  for (int i = 0; i < 600; ++i)
  {
    const double us = ts.OnFirstRun(true, 10 * FRAME, FRAME).Us(FRAME);
    EXPECT_GE(us, 0);
    EXPECT_LE(us, 0.005 * FRAME + 1e-9);
  }
  EXPECT_EQ(ts.Skips(), 0);
}

// Until both means are in, nothing changes, however far apart they look.
TEST(OmcTimeSync2, NothingUntilMeasured)
{
  TimeSync2 ts;
  for (int i = 0; i < 300; ++i)
    EXPECT_EQ(ts.OnFirstRun(false, -10 * FRAME, FRAME).Us(FRAME), 0);
  EXPECT_EQ(ts.Skips(), 0);
  EXPECT_EQ(ts.Windows(), 10);
}

// The trim holds for the whole window and changes only at the next window.
TEST(OmcTimeSync2, TrimHoldsForAWindow)
{
  TimeSync2 ts;
  for (int i = 1; i < TimeSync2::WINDOW; ++i)
    EXPECT_EQ(ts.OnFirstRun(true, -FRAME, FRAME).Us(FRAME), 0);
  const double trim = ts.OnFirstRun(true, -FRAME, FRAME).Us(FRAME);
  EXPECT_NEAR(trim, -0.010 * FRAME / 3, 1e-9);
  for (int i = 1; i < TimeSync2::WINDOW; ++i)
    EXPECT_EQ(ts.OnFirstRun(true, 0, FRAME).Us(FRAME), trim);
  EXPECT_EQ(ts.OnFirstRun(true, 0, FRAME).Us(FRAME), 0);
}

// CatchUp with v2's cap: up to a frame owed repays 2 ms a frame; half of anything beyond, on top.
TEST(OmcTimeSync2, DebtCapRepaysTheExcessFast)
{
  EXPECT_EQ(CatchUp::StepAbove(5, TimeSync2::KEEP_MS), CatchUp::STEP_MS);
  EXPECT_EQ(CatchUp::StepAbove(TimeSync2::KEEP_MS, TimeSync2::KEEP_MS), CatchUp::STEP_MS);
  EXPECT_NEAR(CatchUp::StepAbove(TimeSync2::KEEP_MS + 10, TimeSync2::KEEP_MS), CatchUp::STEP_MS + 5, 1e-9);

  CatchUp c;
  c.SetKeep(TimeSync2::KEEP_MS);
  EXPECT_EQ(c.AfterRerun(40), 40);
  double taken = 0, first = c.Take();
  taken += first;
  EXPECT_NEAR(first, CatchUp::STEP_MS + (40 - TimeSync2::KEEP_MS) / 2, 1e-9);
  int frames = 1;
  while (c.Owed() > 0 && frames < 100)
    taken += c.Take(), ++frames;
  EXPECT_NEAR(taken, 40, 1e-9);  // never more than it was given
  EXPECT_LE(frames, 12);
  // A small lateness repays exactly as before.
  CatchUp a, b;
  b.SetKeep(TimeSync2::KEEP_MS);
  a.AfterRerun(9), b.AfterRerun(9);
  for (int i = 0; i < 6; ++i)
    EXPECT_EQ(a.Take(), b.Take());
}

// Off (no cap, or SetKeep(0)), CatchUp repays exactly as before: StepFor.
TEST(OmcTimeSync2, DebtCapOffIsTheOldRepayment)
{
  CatchUp a, b;
  b.SetKeep(TimeSync2::KEEP_MS);
  b.SetKeep(0);
  EXPECT_EQ(b.Keep(), 0);
  a.AfterRerun(60), b.AfterRerun(60);
  for (int i = 0; i < 40; ++i)
    EXPECT_EQ(a.Take(), b.Take());
  CatchUp c;
  c.SetKeep(std::numeric_limits<double>::quiet_NaN());
  EXPECT_EQ(c.Keep(), 0);
}

// ---- negotiation over a pair of libomc sessions ----

namespace
{
constexpr u32 FIRST = 100, EVERY = 10;
u32 g_last = 300;  // the match's final frame
constexpr int LINK = 3;  // ticks a packet takes
constexpr u8 T_SYNC = 33;
int g_tick = 0;

struct Side
{
  omc0_session* s = nullptr;
  Side* peer = nullptr;
  int port = 0;
  bool over = false, desync = false;
  u64 state = 0;
  u64 saved[64] = {};
  std::deque<std::pair<int, std::vector<u8>>> box;
  int syncs = 0, long_syncs = 0;  // SYNC packets this side sent, and those that carried its lead
  int forward = 0;                // first runs (ADVANCE, not rolling back)
};

void SendTo(void* ctx, const void* p, size_t n)
{
  Side* const from = static_cast<Side*>(ctx);
  const u8* const b = static_cast<const u8*>(p);
  if (n > 5 && b[5] == T_SYNC)
  {
    ++from->syncs;
    from->long_syncs += n == 24 + 20 + 8;  // header, a 20-byte body, mac
  }
  from->peer->box.emplace_back(g_tick + LINK, std::vector<u8>(b, b + n));
}

void Update(Side* d, u64 now)
{
  static const u8 setup[8] = {0, 0, 0, 7, 0, 0, 0, 99};
  while (!d->box.empty() && d->box.front().first <= g_tick)
  {
    omc0_receive(d->s, d->box.front().second.data(), d->box.front().second.size(), now);
    d->box.pop_front();
  }
  const u8 input[4] = {static_cast<u8>(1 + d->port * 10 + (g_tick / 7) % 5), 0, 0, 0};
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
      d->forward += !e->rolling_back;
      d->state = d->state * 31 + e->inputs[0] + e->inputs[4] * 7;
      if (e->frame % EVERY == 0)
        omc0_add_hash(d->s, e->frame, d->state);
      if (e->frame == g_last)
      {
        omc_result r{};
        r.final_frame = g_last;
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

struct Pair
{
  Side a, b;
  omc0_timesync2 ta{}, tb{};
  omc0_stats sa{}, sb{};
  omc0_timesync2 end_a{}, end_b{};  // the same, the last update before the match ended
  int max_lead = 0;                 // A's largest lead over B in frames, from FIRST + 200 on
};

// Plays a short match between two sessions; `offer_a`/`offer_b`: ORCA_TIMESYNC_V2 on each side.
// `stall_b`: at frame FIRST + 60, side B misses that many ticks, so it runs that many more frames behind A
// for the rest of the match (negative: side A misses them, and falls behind). The means and both frames are read once, as A reaches FIRST + 160.
// `slow_every`: from FIRST + 30, side B misses every that many'th tick, a PC that can't keep full speed
// (60: 59 frames a second). `last`: the match's final frame.
Pair Play(bool offer_a, bool offer_b, int stall_b = 0, int slow_every = 0, u32 last = 300)
{
  g_last = last;
  static const u8 secret[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  static const u8 fp[32] = {3};
  Pair p;
  p.a.peer = &p.b, p.b.peer = &p.a, p.b.port = 1;
  for (Side* d : {&p.a, &p.b})
  {
    omc0_config c{};
    c.host = d == &p.a;
    c.secret = secret, c.secret_len = sizeof secret;
    c.profile = "test@0", c.build = "test", c.name = "test";
    c.input_bytes = 4, c.first_frame = FIRST, c.hash_every = EVERY, c.frame_us = 16683;
    c.delay = 1, c.max_prediction = 16;
    c.send = SendTo, c.ctx = d;
    c.timesync2 = d == &p.a ? offer_a : offer_b;
    d->s = omc0_session_new(&c);
    EXPECT_NE(d->s, nullptr);
    omc0_offer_mode(d->s, "m", fp);
  }
  bool read = false;
  for (g_tick = 0; g_tick < 4000 && !(p.a.over && p.b.over); ++g_tick)
  {
    const u64 now = 1000000 + static_cast<u64>(g_tick) * 16683;
    omc0_stats a0{};
    omc0_get_stats(p.a.s, &a0);
    if (stall_b < 0 && a0.frame == FIRST + 60)
      ++stall_b;
    else if (!p.a.over)
      Update(&p.a, now);
    omc0_stats b{};
    omc0_get_stats(p.b.s, &b);
    if (stall_b > 0 && b.frame == FIRST + 60)
      --stall_b;
    else if (slow_every > 0 && b.frame > FIRST + 30 && g_tick % slow_every == 0)
      ;  // the slow PC's frame took longer than one tick
    else if (!p.b.over)
      Update(&p.b, now);
    omc0_stats a{};
    omc0_get_stats(p.a.s, &a);
    omc0_get_stats(p.b.s, &b);
    if (!p.a.over && !p.b.over)
    {
      omc0_get_timesync2(p.a.s, &p.end_a);
      omc0_get_timesync2(p.b.s, &p.end_b);
      if (a.frame >= FIRST + 200 && a.frame < g_last)
        p.max_lead = std::max(p.max_lead, static_cast<int>(a.frame) - static_cast<int>(b.frame));
    }
    if (!read && a.frame >= FIRST + 160)
    {
      read = true;
      omc0_get_timesync2(p.a.s, &p.ta);
      omc0_get_timesync2(p.b.s, &p.tb);
      omc0_get_stats(p.a.s, &p.sa);
      omc0_get_stats(p.b.s, &p.sb);
    }
  }
  EXPECT_TRUE(read);
  EXPECT_TRUE(p.a.over && p.b.over);
  EXPECT_FALSE(p.a.desync || p.b.desync);
  omc0_session_free(p.a.s);
  omc0_session_free(p.b.s);
  return p;
}
}  // namespace

// Both offer it: both use it, each SYNC carries the side's lead, and each side has the other's.
TEST(OmcTimeSync2, BothOfferingUseIt)
{
  const Pair p = Play(true, true);
  EXPECT_TRUE(p.ta.negotiated);
  EXPECT_TRUE(p.tb.negotiated);
  EXPECT_TRUE(p.ta.has_peer);
  EXPECT_TRUE(p.tb.has_peer);
  EXPECT_EQ(p.ta.samples, OMC0_TS2_SAMPLES);
  EXPECT_GT(p.a.long_syncs, 0);
  EXPECT_GT(p.b.long_syncs, 0);
  // Each side has the other's own mean, so both see the same gap with the sign turned.
  EXPECT_NEAR(p.ta.peer, p.tb.local, 0.5);
  EXPECT_NEAR(p.tb.peer, p.ta.local, 0.5);
  EXPECT_NEAR(TimeSync2::ErrorUs(p.ta.local, p.ta.peer, FRAME),
              -TimeSync2::ErrorUs(p.tb.local, p.tb.peer, FRAME), FRAME / 2);
  // The error is this side's lead: the difference of the two sides' frames at the same tick.
  const double lead = static_cast<double>(p.sa.frame) - static_cast<double>(p.sb.frame);
  EXPECT_NEAR(TimeSync2::ErrorUs(p.ta.local, p.ta.peer, FRAME), lead * FRAME, FRAME / 2);
}

// Only one side offers it: neither uses it, no SYNC carries more than before, and the match plays out.
TEST(OmcTimeSync2, OneSideOnlyFallsBack)
{
  for (const auto& [a, b] : {std::pair{true, false}, std::pair{false, true}})
  {
    const Pair p = Play(a, b);
    EXPECT_FALSE(p.ta.negotiated);
    EXPECT_FALSE(p.tb.negotiated);
    EXPECT_FALSE(p.ta.has_peer);
    EXPECT_FALSE(p.tb.has_peer);
    EXPECT_GT(p.a.syncs, 0);
    EXPECT_EQ(p.a.long_syncs, 0);
    EXPECT_EQ(p.b.long_syncs, 0);
  }
}

// Off on either side is today's libomc: the side ahead still waits whole frames (adv - p_adv over 4), with
// the same waits and rollbacks as when neither offers it, and no SYNC carries more. On, it never waits.
TEST(OmcTimeSync2, OffOrMixedKeepsTheWholeFrameWait)
{
  const Pair off = Play(false, false, 3), mixed_a = Play(true, false, 3), mixed_b = Play(false, true, 3),
             on = Play(true, true, 3);
  EXPECT_GT(off.sa.waits, on.sa.waits);
  for (const Pair* p : {&mixed_a, &mixed_b})
  {
    EXPECT_EQ(p->sa.waits, off.sa.waits);
    EXPECT_EQ(p->sb.waits, off.sb.waits);
    EXPECT_EQ(p->sa.rollbacks, off.sa.rollbacks);
    EXPECT_EQ(p->sb.rollbacks, off.sb.rollbacks);
    EXPECT_EQ(p->sa.frame, off.sa.frame);
    EXPECT_EQ(p->sb.frame, off.sb.frame);
    EXPECT_EQ(p->a.long_syncs + p->b.long_syncs, 0);
  }
}

// The review's blocker: a peer that can't keep full speed (59 frames a second). V2's pacing slows the side
// ahead by 0.5% at most, so without libomc's backstop its lead grew to the prediction window. With it, the
// side ahead waits whole frames past 2.5 frames by v2's measure and stays at most 3 frames ahead, as V1's
// wait kept it.
TEST(OmcTimeSync2, ASlowPeerKeepsTheLeadWithinThreeFrames)
{
  for (const int slow_every : {60, 40})
  {
    const Pair on = Play(true, true, 0, slow_every, 1500), off = Play(false, false, 0, slow_every, 1500);
    EXPECT_LE(on.max_lead, 3) << slow_every;
    EXPECT_GT(on.end_a.backstop_waits, 0u) << slow_every;
    EXPECT_EQ(on.end_b.backstop_waits, 0u) << slow_every;  // the slow side never waits
    EXPECT_LE(off.max_lead, 3) << slow_every;
  }
  // In step, the backstop never fires once the start's lead is gone.
  const Pair even = Play(true, true, 0, 0, 1500);
  EXPECT_LE(even.end_a.backstop_waits + even.end_b.backstop_waits, 2u);
}

// Neither offers it: as before, nothing measured.
TEST(OmcTimeSync2, OffMeasuresNothing)
{
  const Pair p = Play(false, false);
  EXPECT_FALSE(p.ta.negotiated);
  EXPECT_EQ(p.ta.samples, 0);
  EXPECT_EQ(p.tb.samples, 0);
  EXPECT_EQ(p.a.long_syncs + p.b.long_syncs, 0);
}

// Side A misses four ticks mid-match, so B runs ahead instead: the error follows the phase, a frame for a
// frame, either way round, and the side behind sees it with the sign turned. (With A ahead, v2's backstop
// keeps the harness's start lead to two frames.)
TEST(OmcTimeSync2, TheErrorFollowsThePhase)
{
  const Pair even = Play(true, true, 0), late = Play(true, true, -4);
  ASSERT_TRUE(late.ta.negotiated);
  const auto lead = [](const Pair& p) {
    return static_cast<double>(p.sa.frame) - static_cast<double>(p.sb.frame);
  };
  EXPECT_LT(lead(late), lead(even));
  EXPECT_LT(lead(late), 0);
  for (const Pair* p : {&even, &late})
  {
    EXPECT_NEAR(TimeSync2::ErrorUs(p->ta.local, p->ta.peer, FRAME), lead(*p) * FRAME, FRAME / 2);
    EXPECT_NEAR(TimeSync2::ErrorUs(p->tb.local, p->tb.peer, FRAME), -lead(*p) * FRAME, FRAME / 2);
  }
}

namespace
{
// Live's and RingPort's part of v2 around the real libomc pair: each side runs its own TimeSync2 at every first run;
// a skip makes that side's next frame start without its wait (one more update in a tick), and its trim moves its
// frames by whole ticks as it adds up. libomc's backstop is session.c's own. One tick is one frame time.
struct Paced
{
  TimeSync2 ts;
  double owed_us = 0;  // trim not yet a whole tick (positive: slower)
  int extra = 0;       // updates owed in the next tick (skips, or trim faster)
  int skips = 0;
};

void Pace(Side* d, Paced& p)
{
  omc0_timesync2 t{};
  omc0_get_timesync2(d->s, &t);
  const bool measured = t.negotiated && t.has_peer && t.samples >= OMC0_TS2_SAMPLES;
  const TimeSync2::Step step = p.ts.OnFirstRun(measured, TimeSync2::ErrorUs(t.local, t.peer, FRAME), FRAME);
  p.owed_us += step.trim_us;
  if (step.skip)
    ++p.extra, ++p.skips;
  while (p.owed_us <= -FRAME)
    ++p.extra, p.owed_us += FRAME;
  while (p.owed_us >= FRAME)
    --p.extra, p.owed_us -= FRAME;
}

struct PacedRun
{
  u32 a_backstops_before = 0, a_backstops_after = 0;  // A's backstop waits before and after B's stall
  int b_skips_after = 0;                               // B's skips after its stall: its batch
  int lead_before = 0, max_lead_after = 0, end_lead = 0;  // A's lead over B, frames
  int backstop_after = -1;  // ticks from B's stall to A's first backstop wait after it (-1: none)
  int lead_at_backstop = 0;  // A's lead over B, frames, just before that wait
  bool done = false;
};

// Side B misses `stall` ticks from its frame FIRST + `at` (a relay outage it can't predict past); both sides paced.
PacedRun PlayPaced(int stall, u32 at)
{
  static const u8 secret[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  static const u8 fp[32] = {3};
  g_last = FIRST + 1100;
  Side a, b;
  Paced pa, pb;
  a.peer = &b, b.peer = &a, b.port = 1;
  for (Side* d : {&a, &b})
  {
    omc0_config c{};
    c.host = d == &a;
    c.secret = secret, c.secret_len = sizeof secret;
    c.profile = "test@0", c.build = "test", c.name = "test";
    c.input_bytes = 4, c.first_frame = FIRST, c.hash_every = EVERY, c.frame_us = 16683;
    c.delay = 1, c.max_prediction = 7;
    c.send = SendTo, c.ctx = d;
    c.timesync2 = 1;
    d->s = omc0_session_new(&c);
    omc0_offer_mode(d->s, "m", fp);
  }
  PacedRun r;
  int stalled = 0, stall_tick = 0, skips_before = 0, last_lead = 0;
  bool stall_seen = false;
  for (g_tick = 0; g_tick < 6000 && !(a.over && b.over); ++g_tick)
  {
    const u64 now = 1000000 + static_cast<u64>(g_tick) * 16683;
    for (auto [d, p] : {std::pair{&a, &pa}, std::pair{&b, &pb}})
    {
      omc0_stats st{};
      omc0_get_stats(d->s, &st);
      if (d == &b && stall > 0 && st.frame >= FIRST + at && stalled < stall)
      {
        if (!stall_seen)
        {
          stall_seen = true;
          omc0_timesync2 t{};
          omc0_get_timesync2(a.s, &t);
          r.a_backstops_before = t.backstop_waits;
          omc0_stats sa{};
          omc0_get_stats(a.s, &sa);
          r.lead_before = static_cast<int>(sa.frame) - static_cast<int>(st.frame);
          stall_tick = g_tick;
          skips_before = pb.skips;
        }
        ++stalled;
        continue;  // B's frame is held: no input of A's
      }
      // Owed updates all run now (frames without their wait); a slower frame misses one tick at a time.
      const int updates = std::max(0, 1 + p->extra);
      p->extra = p->extra < 0 ? p->extra + 1 : 0;
      for (int u = 0; u < updates && !d->over; ++u)
      {
        const int before = d->forward;
        Update(d, now);
        if (d->forward != before)
          Pace(d, *p);
      }
    }
    if (stall_seen && !a.over && !b.over)
    {
      omc0_stats sa{}, sb{};
      omc0_get_stats(a.s, &sa), omc0_get_stats(b.s, &sb);
      if (sa.frame < g_last)
        r.max_lead_after = std::max(r.max_lead_after, static_cast<int>(sa.frame) - static_cast<int>(sb.frame));
      omc0_timesync2 t{};
      omc0_get_timesync2(a.s, &t);
      r.a_backstops_after = t.backstop_waits - r.a_backstops_before;
      if (r.a_backstops_after > 0 && r.backstop_after < 0)
        r.backstop_after = g_tick - stall_tick, r.lead_at_backstop = last_lead;
      r.end_lead = static_cast<int>(sa.frame) - static_cast<int>(sb.frame);
      last_lead = r.end_lead;
      r.b_skips_after = pb.skips - skips_before;
    }
  }
  r.done = a.over && b.over && !a.desync && !b.desync;
  omc0_session_free(a.s), omc0_session_free(b.s);
  return r;
}
}  // namespace

// orca68wb W1b (v2.1): a relay outage longer than the prediction window stalls one seat for 4 to 7 frames, which
// leaves it behind once the outage ends. Its own batch of skips closes that; the other seat, now ahead, must not add a
// backstop wait (a ~38 ms hitch on a seat that was doing fine) for a lead the batch is closing. The old rule waited
// in all 40 of these runs (70 waits), the first about 28 frames after the stall.
// One case still waits once, and should: a stall late in B's window has B size its batch from a half-filled mean
// (2 skips for a 5 to 7 frame lag), which leaves A a real 3 frames ahead. That lead holds (B's trim would take some
// 200 frames to close it), so A waits once, BACKSTOP_PERSIST frames after it showed. 8 of these 40 runs today.
TEST(OmcTimeSync2, AOneOffStallOfThePeerGivesNoBackstop)
{
  int none = 0;
  for (const int stall : {4, 5, 6, 7})
  {
    for (u32 at = 500; at < 530; at += 3)  // anywhere in the 30-frame windows
    {
      const PacedRun r = PlayPaced(stall, at);
      EXPECT_TRUE(r.done) << stall << " at " << at;
      EXPECT_GE(r.max_lead_after, stall - 2) << stall << " at " << at;  // the stall really put A ahead
      EXPECT_LE(std::abs(r.end_lead), 1) << stall << " at " << at;      // B's skips and trim closed it
      if (r.b_skips_after >= TimeSync2::MAX_SKIPS)  // B's whole batch: never a wait
        EXPECT_EQ(r.a_backstops_after, 0u) << stall << " at " << at << ": lead " << r.max_lead_after;
      EXPECT_LE(r.a_backstops_after, 1u) << stall << " at " << at;
      if (r.a_backstops_after > 0)  // only for a lead B's batch left, once it held
      {
        EXPECT_GE(r.lead_at_backstop, 3) << stall << " at " << at;
        EXPECT_GE(r.backstop_after, TimeSync2::BACKSTOP_PERSIST) << stall << " at " << at;
      }
      none += r.a_backstops_after == 0;
    }
  }
  EXPECT_GE(none, 30);  // at least three in four (32 today)
}

