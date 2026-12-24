// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "Core/Orca/Perf.h"
#include "Core/Orca/VideoWait.h"

namespace
{
using Orca::VideoWait::Accumulator;
using Orca::VideoWait::Cause;
using Orca::VideoWait::Pass;
using Orca::VideoWait::Totals;

constexpr u64 MS = 1'000'000;

std::size_t P(Pass pass)
{
  return static_cast<std::size_t>(pass);
}
std::size_t C(Cause cause)
{
  return static_cast<std::size_t>(cause);
}

TEST(OrcaVideoWait, PassesFollowTheBoundaryKinds)
{
  EXPECT_EQ(Orca::VideoWait::PassFor(false, false), Pass::Shown);
  EXPECT_EQ(Orca::VideoWait::PassFor(false, true), Pass::Shown);  // a first run is never hidden
  EXPECT_EQ(Orca::VideoWait::PassFor(true, false), Pass::Drawn);
  EXPECT_EQ(Orca::VideoWait::PassFor(true, true), Pass::Hidden);
}

// Each wait goes to the pass running when it ended, by cause; passes are counted as they start.
TEST(OrcaVideoWait, WaitsGoToTheirPassAndCause)
{
  Accumulator acc;
  acc.Add(Cause::Other, 5 * MS);  // before any boundary: the first shown pass
  acc.StartPass(Pass::Shown);
  acc.Add(Cause::ReadWait, 1 * MS);
  acc.Add(Cause::ReadWait, 2 * MS);
  acc.Add(Cause::Wrap, 7 * MS);
  acc.StartPass(Pass::Drawn);
  acc.Add(Cause::ReadWait, 3 * MS);
  acc.StartPass(Pass::Hidden);
  acc.Add(Cause::Reset, 4 * MS);
  acc.StartPass(Pass::Hidden);
  acc.StartPass(Pass::Shown);

  const Totals t = acc.Read();
  EXPECT_EQ(t.passes[P(Pass::Shown)], 2u);
  EXPECT_EQ(t.passes[P(Pass::Drawn)], 1u);
  EXPECT_EQ(t.passes[P(Pass::Hidden)], 2u);
  const auto& shown = t.cells[P(Pass::Shown)];
  EXPECT_EQ(shown[C(Cause::ReadWait)].ns, 3 * MS);
  EXPECT_EQ(shown[C(Cause::ReadWait)].waits, 2u);
  EXPECT_EQ(shown[C(Cause::Wrap)].ns, 7 * MS);
  EXPECT_EQ(shown[C(Cause::Wrap)].waits, 1u);
  EXPECT_EQ(shown[C(Cause::Other)].ns, 5 * MS);
  EXPECT_EQ(t.cells[P(Pass::Drawn)][C(Cause::ReadWait)].ns, 3 * MS);
  EXPECT_EQ(t.cells[P(Pass::Hidden)][C(Cause::Reset)].ns, 4 * MS);
  EXPECT_EQ(t.cells[P(Pass::Hidden)][C(Cause::Reset)].waits, 1u);

  const auto read = t.Of(Cause::ReadWait);
  EXPECT_EQ(read.ns, 6 * MS);
  EXPECT_EQ(read.waits, 3u);
  EXPECT_EQ(t.Of(Cause::Other).waits, 1u);
}

// A window or a match is the running totals less the ones at its start.
TEST(OrcaVideoWait, SinceTakesOutTheEarlierTotals)
{
  Accumulator acc;
  acc.StartPass(Pass::Shown);
  acc.Add(Cause::ReadWait, 1 * MS);
  acc.ReadWaitSkipped(true);
  acc.ReadWaitSkipped(false);
  const Totals start = acc.Read();
  acc.ReadWaitSkipped(true);
  acc.ReadWaitSkipped(true);
  acc.ReadWaitSkipped(false);
  acc.Add(Cause::ReadWait, 2 * MS);
  acc.StartPass(Pass::Drawn);
  acc.Add(Cause::Wrap, 3 * MS);
  const Totals since = acc.Read().Since(start);
  EXPECT_EQ(since.skipped, 2u);
  EXPECT_EQ(since.ready, 1u);
  EXPECT_EQ(since.passes[P(Pass::Shown)], 0u);
  EXPECT_EQ(since.passes[P(Pass::Drawn)], 1u);
  EXPECT_EQ(since.cells[P(Pass::Shown)][C(Cause::ReadWait)].ns, 2 * MS);
  EXPECT_EQ(since.cells[P(Pass::Shown)][C(Cause::ReadWait)].waits, 1u);
  EXPECT_EQ(since.cells[P(Pass::Drawn)][C(Cause::Wrap)].ns, 3 * MS);
  // Never below zero, whichever way round.
  const Totals none = start.Since(acc.Read());
  EXPECT_EQ(none.Of(Cause::ReadWait).ns, 0u);
  EXPECT_EQ(none.passes[P(Pass::Drawn)], 0u);
}

// Waits may come from any thread (a host thread's pause, a blocking video request): none is lost.
TEST(OrcaVideoWait, WaitsFromManyThreadsAllCount)
{
  Accumulator acc;
  acc.StartPass(Pass::Shown);
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i)
  {
    threads.emplace_back([&acc] {
      for (int n = 0; n < 10'000; ++n)
        acc.Add(Cause::Other, 3);
    });
  }
  for (std::thread& thread : threads)
    thread.join();
  EXPECT_EQ(acc.Read().Of(Cause::Other).waits, 40'000u);
  EXPECT_EQ(acc.Read().Of(Cause::Other).ns, 120'000u);
}

TEST(OrcaVideoWait, SummaryIsPerShownFrame)
{
  Accumulator acc;
  for (int i = 0; i < 4; ++i)
  {
    acc.StartPass(Pass::Shown);
    acc.Add(Cause::ReadWait, 1 * MS);
  }
  acc.StartPass(Pass::Drawn);
  acc.Add(Cause::ReadWait, 1 * MS / 2);
  acc.Add(Cause::Wrap, 2 * MS);
  acc.StartPass(Pass::Hidden);
  acc.Add(Cause::Other, 1 * MS);
  acc.ReadWaitSkipped(true);
  // 4.5 ms of readwait over 4 shown frames; the re-runs' waits count, their passes are not frames.
  EXPECT_EQ(Orca::VideoWait::Summary(acc.Read()),
            "readwait 1.125 ms/frame (5), wrap 0.500 (1), reset 0.000 (0), other 0.250 (1); "
            "4 shown frames, 1 drawn and 1 hidden passes; readwait 1 skipped, 0 already ready");
  EXPECT_EQ(Orca::VideoWait::Summary(Totals{}),
            "readwait 0.000 ms/frame (0), wrap 0.000 (0), reset 0.000 (0), other 0.000 (0); "
            "0 shown frames, 0 drawn and 0 hidden passes; readwait 0 skipped, 0 already ready");
}

TEST(OrcaVideoWait, JsonLineSplitsByPassAndFitsTheAppsLine)
{
  Accumulator acc;
  acc.StartPass(Pass::Shown);
  acc.Add(Cause::ReadWait, 1'250'000);
  acc.Add(Cause::Wrap, 40'000);
  acc.StartPass(Pass::Hidden);
  acc.Add(Cause::Other, 3 * MS);
  acc.ReadWaitSkipped(false);
  EXPECT_EQ(Orca::VideoWait::Json(acc.Read()),
            "{\"v\":1,\"k\":\"vwait\",\"p\":[1,0,1],\"r\":[1.25,1,0.00,0,0.00,0],"
            "\"w\":[0.04,1,0.00,0,0.00,0],\"x\":[0.00,0,0.00,0,0.00,0],\"o\":[0.00,0,0.00,0,3.00,1],"
            "\"skip\":0,\"ready\":1}");

  // The longest a line can be: every number at its cap.
  Totals most;
  for (auto& pass : most.cells)
  {
    for (auto& cell : pass)
      cell = {~0ull, ~0ull};
  }
  most.passes = {~0ull, ~0ull, ~0ull};
  most.skipped = most.ready = ~0ull;
  const std::string json = Orca::VideoWait::Json(most);
  EXPECT_LE(json.size() + sizeof("orca perf ") - 1, Orca::Perf::LINE_BYTES) << json;
  EXPECT_NE(json.find("9999.99,99999"), std::string::npos) << json;
}
}  // namespace
