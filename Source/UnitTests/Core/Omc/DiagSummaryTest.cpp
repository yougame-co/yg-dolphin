// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The Diag summary a live match logs at its end (Omc::Live's MatchOver, under Diag::SnapTime:
// YG_SNAPTIME=1, or ORCA_TEST_PERF, which the app passes to the copies it starts for tests): what
// it holds covers that match alone, from its Prepare (Diag::ResetSummary). ORCA_TEST_PERF alone
// times one pass in 7; no switch, as for a player, leaves it all off.

#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Core/Rollback/Diag.h"
#include "Core/Rollback/Rollback.h"

namespace
{
namespace Diag = Rollback::Diag;

bool Has(const std::vector<std::string>& lines, const std::string& part)
{
  for (const auto& line : lines)
    if (line.find(part) != std::string::npos)
      return true;
  return false;
}

// "" unsets it.
void SetEnv(const char* name, const char* value)
{
#ifdef _WIN32
  _putenv_s(name, value);
#else
  if (*value)
    setenv(name, value, 1);
  else
    unsetenv(name);
#endif
}

using Env = std::vector<std::pair<const char*, const char*>>;

// Diag reads its switches once, at the start: only a fresh process (a "threadsafe" death test runs
// the binary again) sees them. Unset again after.
class ScopedChild
{
public:
  explicit ScopedChild(Env env) : m_env(std::move(env)), m_style(GTEST_FLAG_GET(death_test_style))
  {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    for (const auto& [name, value] : m_env)
      SetEnv(name, value);
  }
  ~ScopedChild()
  {
    for (const auto& entry : m_env)
      SetEnv(entry.first, "");
    GTEST_FLAG_SET(death_test_style, m_style);
  }
  ScopedChild(const ScopedChild&) = delete;
  ScopedChild& operator=(const ScopedChild&) = delete;

private:
  Env m_env;
  std::string m_style;
};

// The app's value for an agent's copy: 15 s windows, 900 warm-up frames (Orca/Perf.h).
constexpr const char* TEST_PERF = "15,900";

// One pass of each `rerun` kind, from boundary to boundary, with `jit_ns` of JIT compiles in it.
void Pass(bool rerun, u64 jit_ns = 0)
{
  Diag::PassBoundaryEnd(rerun, false);
  if (jit_ns)
    Diag::PassAdd(Diag::PassWork::Jit, jit_ns);
  Diag::PassBoundaryStart();
}

[[noreturn]] void Exit()
{
  std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
}

void CheckPassesAcrossAReset()
{
  ASSERT_TRUE(Diag::PassTiming());
  Diag::ResetSummary();
  Pass(false);  // before any rollback: the load and countdown, not counted
  EXPECT_EQ(Diag::DescribePasses(), "");
  EXPECT_NE(Diag::DescribeWindow().find("no rollback, so no first runs counted"),
            std::string::npos);
  Pass(true, 1'000'000);
  Pass(false);
  const std::string first = Diag::DescribePasses();
  EXPECT_NE(first.find("Diag passes, first runs: 1;"), std::string::npos) << first;
  EXPECT_NE(first.find("Diag passes, re-runs shown to no one, drawn: 1;"), std::string::npos)
      << first;
  EXPECT_NE(Diag::DescribeWindow().find("first runs counted from the first rollback"),
            std::string::npos);
  EXPECT_TRUE(Has(Diag::SummaryLines(), "Diag passes, first runs: 1;"));

  // The next match starts with a re-run open: the totals restart, and that pass ends against its
  // own base (5 ms of JIT, not the sum since the start).
  Diag::PassBoundaryEnd(true, false);
  Diag::PassAdd(Diag::PassWork::Jit, 5'000'000);
  Diag::ResetSummary();
  EXPECT_TRUE(Diag::SummaryLines().empty());
  Diag::PassBoundaryStart();
  const std::string second = Diag::DescribePasses();
  EXPECT_EQ(second.find("first runs"), std::string::npos) << second;
  EXPECT_NE(second.find("Diag passes, re-runs shown to no one, drawn: 1;"), std::string::npos)
      << second;
  EXPECT_NE(second.find("JIT compiles 5.000"), std::string::npos) << second;
  // First runs count again only from this match's own first rollback.
  Pass(false);
  EXPECT_EQ(Diag::DescribePasses().find("first runs"), std::string::npos);
  Pass(true);
  Pass(false);
  EXPECT_NE(Diag::DescribePasses().find("Diag passes, first runs: 1;"), std::string::npos);
}

// ORCA_TEST_PERF alone: the same counters, with one pass in 7 timed, as the sites see it.
void CheckTestPerfSamplesPasses()
{
  ASSERT_TRUE(Diag::SnapTime());
  ASSERT_TRUE(Diag::PassTiming());
  EXPECT_FALSE(Diag::KeepThrottle());  // pacing is not Diag's to change here
  Diag::ResetSummary();
  EXPECT_NE(Diag::DescribeWindow().find("passes timed 1 in 7 (ORCA_TEST_PERF)"), std::string::npos)
      << Diag::DescribeWindow();

  // The match's first pass (its first rollback) is timed.
  Diag::PassBoundaryEnd(true, false);
  EXPECT_TRUE(Diag::PassTimed());
  EXPECT_TRUE(Diag::PassTimed(true));
  Diag::PassBoundaryStart();

  // Then one in 7: passes 7 and 14, the video thread's columns from 6 and 13. A CPU-thread work
  // adds only in a timed pass. A video-thread work starts where it is timed and ends in the next
  // pass: the one from 6 ends in 7 and is counted whole, the one from 7 ends in 8 and is not.
  std::string cpu, video;
  bool video_open = false;
  for (int n = 1; n <= 14; ++n)
  {
    Diag::PassBoundaryEnd(false, false);
    cpu += Diag::PassTimed() ? 'x' : '.';
    video += Diag::PassTimed(true) ? 'x' : '.';
    if (video_open)
      Diag::PassAdd(Diag::PassWork::VideoTexture, 2'000'000);
    if (Diag::PassTimed())
      Diag::PassAdd(Diag::PassWork::Jit, 1'000'000);
    video_open = Diag::PassTimed(true);
    Diag::PassBoundaryStart();
  }
  EXPECT_EQ(cpu, "......x......x");
  EXPECT_EQ(video, ".....xx.....xx");

  const std::string passes = Diag::DescribePasses();
  EXPECT_NE(passes.find("Diag passes, first runs: 2 timed of 14 (1 in 7);"), std::string::npos)
      << passes;
  EXPECT_NE(passes.find("JIT compiles 1.000"), std::string::npos) << passes;
  EXPECT_NE(passes.find("video thread: texture lookups/decodes 2.000"), std::string::npos) << passes;
  EXPECT_NE(passes.find("Diag passes, re-runs shown to no one, drawn: 1 timed of 1 (1 in 7);"),
            std::string::npos)
      << passes;

  // The snapshot and port counters are per save and load, cheap: all of them count.
  Diag::AddPortSave(1.0);
  Diag::AddPortSave(1.0);
  EXPECT_TRUE(Has(Diag::SummaryLines(), "Diag session port: 2 saves"));
}

// YG_SNAPTIME=1 times every pass, ORCA_TEST_PERF or not, and logs as before.
void CheckSnapTimeTimesEveryPass()
{
  ASSERT_TRUE(Diag::SnapTime());
  Diag::ResetSummary();
  EXPECT_EQ(Diag::DescribeWindow().find("passes timed"), std::string::npos);
  Pass(true);
  int timed = 0;
  for (int n = 1; n <= 14; ++n)
  {
    Diag::PassBoundaryEnd(false, false);
    if (Diag::PassTimed() && Diag::PassTimed(true))
      ++timed;
    Diag::PassBoundaryStart();
  }
  EXPECT_EQ(timed, 14);
  const std::string passes = Diag::DescribePasses();
  EXPECT_NE(passes.find("Diag passes, first runs: 14;"), std::string::npos) << passes;
  EXPECT_EQ(passes.find("timed of"), std::string::npos) << passes;
}

// Neither switch, as for a player: nothing is timed or counted.
void CheckOffWithoutASwitch()
{
  EXPECT_FALSE(Diag::SnapTime());
  EXPECT_FALSE(Diag::PassTiming());
  EXPECT_FALSE(Diag::PassTimed());
  EXPECT_FALSE(Diag::PassTimed(true));
  Diag::ResetSummary();
  Pass(true, 1'000'000);
  Pass(false, 1'000'000);
  EXPECT_FALSE(Diag::PassTimed());
  EXPECT_EQ(Diag::DescribePasses(), "");
  EXPECT_TRUE(Diag::SummaryLines().empty());
  EXPECT_EQ(Diag::DescribeWindow().find(';'), std::string::npos) << Diag::DescribeWindow();
}
}  // namespace

// The counters a live seat fills (under SnapTime, which gates every caller) restart at each
// match's start, and the window line says how long it ran.
TEST(OmcDiagSummary, ResetStartsTheNextMatchsWindow)
{
  Diag::ResetSummary();
  EXPECT_TRUE(Diag::SummaryLines().empty());
  Diag::AddPortSave(2.0);
  Diag::AddRingLoad(1.5, 3, Rollback::CodeKept::All, 0);
  const auto lines = Diag::SummaryLines();
  EXPECT_TRUE(Has(lines, "Diag session port: 1 saves")) << lines.size();
  EXPECT_TRUE(Has(lines, "Diag ring loads: 1,"));
  Diag::ResetSummary();
  EXPECT_TRUE(Diag::SummaryLines().empty());
  Diag::AddPortSave(3.0);
  EXPECT_TRUE(Has(Diag::SummaryLines(), "Diag session port: 1 saves"));
  EXPECT_EQ(Diag::DescribeWindow().rfind("window ", 0), 0u) << Diag::DescribeWindow();
  Diag::ResetSummary();
}

// With pass timing on, the "Diag passes" totals restart at a match's start too, and first runs
// count again from that match's first rollback.
TEST(OmcDiagSummary, PassTotalsRestartPerMatch)
{
  const ScopedChild child({{"YG_SNAPTIME", "1"}, {"ORCA_TEST_PERF", ""}});
  ASSERT_EXIT((CheckPassesAcrossAReset(), Exit()), ::testing::ExitedWithCode(0), "");
}

// An app-started test seat (ORCA_TEST_PERF, no YG_SNAPTIME) gets the counters and the match-end
// summary, with pass timing sampled one pass in 7 so the seat runs as it would untimed.
TEST(OmcDiagSummary, TestPerfTurnsOnTheCountersSampled)
{
  const ScopedChild child({{"YG_SNAPTIME", ""}, {"ORCA_TEST_PERF", TEST_PERF}, {"YG_THROTTLE", ""}});
  ASSERT_EXIT((CheckTestPerfSamplesPasses(), Exit()), ::testing::ExitedWithCode(0), "");
}

TEST(OmcDiagSummary, SnapTimeStillTimesEveryPass)
{
  const ScopedChild child({{"YG_SNAPTIME", "1"}, {"ORCA_TEST_PERF", TEST_PERF}});
  ASSERT_EXIT((CheckSnapTimeTimesEveryPass(), Exit()), ::testing::ExitedWithCode(0), "");
}

TEST(OmcDiagSummary, OffWithoutEitherSwitch)
{
  const ScopedChild child({{"YG_SNAPTIME", ""}, {"ORCA_TEST_PERF", ""}});
  ASSERT_EXIT((CheckOffWithoutASwitch(), Exit()), ::testing::ExitedWithCode(0), "");
}
