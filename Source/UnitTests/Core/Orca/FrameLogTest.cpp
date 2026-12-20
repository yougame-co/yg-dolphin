// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "Common/FileUtil.h"
#include "Core/Orca/FrameLog.h"
#include "Core/Orca/Profile.h"

namespace
{
using Orca::FrameLog::Anchor;
using Orca::FrameLog::Event;
using Orca::FrameLog::Joiner;
using Orca::FrameLog::Kind;
using Orca::FrameLog::Line;
using Orca::FrameLog::Mode;

// A 10 MHz clock (QPC's usual rate).
constexpr u64 RATE = 10'000'000;

Event Boundary(s64 frame, u64 ticks, bool excluded = false)
{
  Event e;
  e.kind = Kind::Boundary;
  e.frame = frame;
  e.ticks = ticks;
  e.flag = excluded ? 1 : 0;
  return e;
}
Event Poll(u64 ticks, char source = 'd')
{
  Event e;
  e.kind = Kind::Poll;
  e.ticks = ticks;
  e.flag = static_cast<u8>(source);
  return e;
}
Event Present(u64 seq, u64 ticks, bool picture = true, bool bound = true)
{
  Event e;
  e.kind = Kind::Present;
  e.id = seq;
  e.ticks = ticks;
  e.flag = static_cast<u8>((bound ? Orca::FrameLog::PRESENT_BOUND : 0) |
                           (picture ? Orca::FrameLog::PRESENT_PICTURE : 0));
  return e;
}
Event PresentId(u64 id)
{
  Event e;
  e.kind = Kind::PresentId;
  e.id = id;
  return e;
}
Event Displayed(u64 key, bool backend, u64 ticks, u64 present_refresh = 0, u64 sync_refresh = 0,
                Mode mode = Mode::Unknown)
{
  Event e;
  e.kind = Kind::Displayed;
  e.id = key;
  e.ticks = ticks;
  e.a = present_refresh;
  e.b = sync_refresh;
  e.flag = static_cast<u8>(static_cast<u8>(mode) | (backend ? Orca::FrameLog::BACKEND_KEY : 0));
  return e;
}

std::size_t Commas(const std::string& text)
{
  return static_cast<std::size_t>(std::count(text.begin(), text.end(), ','));
}

void SetEnv(const char* name, const std::string& value)
{
#ifdef _WIN32
  _putenv_s(name, value.c_str());
#else
  if (value.empty())
    unsetenv(name);
  else
    setenv(name, value.c_str(), 1);
#endif
}

// Sets environment variables for one test and puts them back after.
class EnvScope
{
public:
  void Set(const char* name, const std::string& value)
  {
    m_saved.emplace_back(name, Orca::GetEnv(name));
    SetEnv(name, value);
  }
  ~EnvScope()
  {
    for (auto it = m_saved.rbegin(); it != m_saved.rend(); ++it)
      SetEnv(it->first, it->second);
  }

private:
  std::vector<std::pair<const char*, std::string>> m_saved;
};
}  // namespace

TEST(OrcaFrameLog, RingIsFifoAndRefusesWhenFull)
{
  auto ring = std::make_unique<Orca::FrameLog::Ring<4>>();
  for (u64 i = 1; i <= 4; ++i)
    EXPECT_TRUE(ring->Push(Poll(i)));
  EXPECT_FALSE(ring->Push(Poll(5)));
  for (u64 i = 1; i <= 4; ++i)
  {
    const auto e = ring->Pop();
    ASSERT_TRUE(e.has_value());
    EXPECT_EQ(e->ticks, i);
  }
  EXPECT_FALSE(ring->Pop().has_value());
  // It wraps.
  for (u64 round = 0; round < 10; ++round)
  {
    EXPECT_TRUE(ring->Push(Poll(100 + round)));
    EXPECT_EQ(ring->Pop()->ticks, 100 + round);
  }
}

TEST(OrcaFrameLog, RingTakesTwoProducers)
{
  auto ring = std::make_unique<Orca::FrameLog::Ring<1024>>();
  constexpr u64 EACH = 400;
  const auto produce = [&](char source) {
    for (u64 i = 0; i < EACH; ++i)
      while (!ring->Push(Poll(i, source)))
        std::this_thread::yield();
  };
  std::thread a(produce, 'a');
  std::thread b(produce, 'b');
  u64 next_a = 0, next_b = 0;
  while (next_a < EACH || next_b < EACH)
  {
    const auto e = ring->Pop();
    if (!e)
    {
      std::this_thread::yield();
      continue;
    }
    // Each producer's events come out in its own order.
    if (e->flag == 'a')
      EXPECT_EQ(e->ticks, next_a++);
    else
      EXPECT_EQ(e->ticks, next_b++);
  }
  a.join();
  b.join();
  EXPECT_FALSE(ring->Pop().has_value());
}

TEST(OrcaFrameLog, EpochFromAnchor)
{
  const Anchor anchor{1'000'000, 1'700'000'000'000.0, RATE};
  EXPECT_DOUBLE_EQ(Orca::FrameLog::EpochMs(anchor, 1'000'000), 1'700'000'000'000.0);
  EXPECT_DOUBLE_EQ(Orca::FrameLog::EpochMs(anchor, 1'000'000 + 166'667), 1'700'000'000'016.6667);
  EXPECT_DOUBLE_EQ(Orca::FrameLog::EpochMs(anchor, 1'000'000 - 10'000), 1'699'999'999'999.0);
}

TEST(OrcaFrameLog, JoinsPollPresentAndExactDisplay)
{
  Joiner joiner(RATE);
  // The frame before: nothing presented, so its own line is written at once.
  joiner.Feed(Boundary(9, 50));
  joiner.Feed(Poll(100, 'd'));
  joiner.Feed(Present(1, 200));
  joiner.Feed(PresentId(77));
  joiner.Feed(Boundary(10, 300));
  auto lines = joiner.Take();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0].frame, 9);
  EXPECT_FALSE(lines[0].present.has_value());
  // The present waits for its display time.
  EXPECT_TRUE(joiner.Take().empty());
  joiner.Feed(Displayed(77, true, 450, 5, 5, Mode::None));
  lines = joiner.Take();
  ASSERT_EQ(lines.size(), 1u);
  const Line& line = lines[0];
  EXPECT_EQ(line.present_seq, 1u);
  EXPECT_TRUE(line.bound);
  EXPECT_TRUE(line.picture);
  EXPECT_EQ(line.frame, 10);
  EXPECT_EQ(line.source, 'd');
  EXPECT_EQ(line.poll, 100u);
  EXPECT_EQ(line.present, 200u);
  EXPECT_EQ(line.present_backend, 77u);
  EXPECT_EQ(line.display, 450u);
  EXPECT_EQ(line.display_q, 'x');
  EXPECT_EQ(line.mode, Mode::None);
  EXPECT_EQ(line.end, 300u);
  EXPECT_EQ(joiner.Presented(), 1u);
  EXPECT_EQ(joiner.Confirmed(), 1u);
}

TEST(OrcaFrameLog, MenusWithNoMatchGetALinePerPresent)
{
  // No forward boundary ever comes (the menus at boot): every present still gets its line, with
  // Metal's display time, written once enough later lines are held behind it.
  Joiner joiner(RATE, 2);
  joiner.Feed(Present(1, 10));
  joiner.Feed(Displayed(1, false, 15));
  joiner.Feed(Present(2, 20, false));
  joiner.Feed(Displayed(2, false, 25));
  EXPECT_TRUE(joiner.Take().empty());
  joiner.Feed(Present(3, 30));
  auto lines = joiner.Take();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0].present_seq, 1u);
  EXPECT_FALSE(lines[0].frame.has_value());
  EXPECT_EQ(lines[0].display, 15u);
  EXPECT_EQ(lines[0].display_q, 'x');
  lines = joiner.Take(true);
  ASSERT_EQ(lines.size(), 2u);
  EXPECT_EQ(lines[0].present_seq, 2u);
  EXPECT_FALSE(lines[0].picture);
  EXPECT_EQ(lines[0].display, 25u);
  EXPECT_EQ(lines[1].present_seq, 3u);
  EXPECT_FALSE(lines[1].display.has_value());
  EXPECT_EQ(joiner.Presented(), 3u);
  EXPECT_EQ(joiner.Confirmed(), 2u);
  EXPECT_EQ(joiner.UnmatchedDisplays(), 0u);
}

TEST(OrcaFrameLog, DisplayBeforeTheBoundaryAndOrcaKeys)
{
  // Metal: keyed by Orca's present number; the handler can run before the frame ends.
  Joiner joiner(RATE);
  joiner.Feed(Boundary(2, 50));
  joiner.Feed(Poll(100, 'a'));
  joiner.Feed(Present(5, 200));
  joiner.Feed(Displayed(5, false, 260));
  joiner.Feed(Boundary(3, 300));
  const auto lines = joiner.Take();
  ASSERT_EQ(lines.size(), 2u);
  EXPECT_EQ(lines[0].frame, 2);
  EXPECT_EQ(lines[1].frame, 3);
  EXPECT_EQ(lines[1].display, 260u);
  EXPECT_EQ(lines[1].display_q, 'x');
  EXPECT_EQ(lines[1].source, 'a');
  // An Orca number does not match a backend one.
  Joiner other(RATE);
  other.Feed(Present(5, 200));
  other.Feed(Displayed(5, true, 260));
  EXPECT_EQ(other.UnmatchedDisplays(), 1u);
  EXPECT_EQ(other.Confirmed(), 0u);
}

TEST(OrcaFrameLog, EstimatesFromTheRefreshPeriodAndIgnoresRepeats)
{
  Joiner joiner(RATE);
  constexpr u64 PERIOD = 166'667;  // 60 Hz at 10 MHz
  joiner.Feed(Boundary(0, 500));
  // Frame 1's present (DXGI 1) shown exactly at refresh 10.
  joiner.Feed(Present(1, 1000));
  joiner.Feed(PresentId(1));
  joiner.Feed(Boundary(1, 2000));
  joiner.Feed(Displayed(1, true, 10 * PERIOD, 10, 10));
  // Repeated (nothing newer shown yet): ignored, and the period is learned from the next sample.
  joiner.Feed(Present(2, 3000));
  joiner.Feed(PresentId(2));
  joiner.Feed(Displayed(1, true, 11 * PERIOD, 10, 11));
  joiner.Feed(Boundary(2, 4000));
  // Frame 2's present shown at refresh 12, sampled at refresh 13.
  joiner.Feed(Displayed(2, true, 13 * PERIOD, 12, 13, Mode::Composed));
  const auto lines = joiner.Take();
  ASSERT_EQ(lines.size(), 3u);
  EXPECT_EQ(lines[1].frame, 1);
  EXPECT_EQ(lines[1].display, 10 * PERIOD);
  EXPECT_EQ(lines[2].frame, 2);
  EXPECT_EQ(lines[2].display_q, 'e');
  ASSERT_TRUE(lines[2].display.has_value());
  EXPECT_EQ(*lines[2].display, 12 * PERIOD);
  EXPECT_EQ(lines[2].mode, Mode::Composed);
  EXPECT_EQ(joiner.UnmatchedDisplays(), 0u);
  EXPECT_EQ(joiner.Confirmed(), 2u);
}

TEST(OrcaFrameLog, NeverShownHeldAndFlushed)
{
  Joiner joiner(RATE, 2);
  joiner.Feed(Boundary(0, 5));
  // Shown never (Metal's presentedTime 0).
  joiner.Feed(Present(1, 10));
  joiner.Feed(Boundary(1, 20));
  joiner.Feed(Displayed(1, false, 0));
  auto lines = joiner.Take();
  ASSERT_EQ(lines.size(), 2u);
  EXPECT_FALSE(lines[1].display.has_value());
  EXPECT_EQ(lines[1].display_q, 'd');
  EXPECT_EQ(joiner.Confirmed(), 0u);
  // No display event at all (OpenGL, Vulkan): held for two later lines, then written without one.
  joiner.Feed(Present(2, 30));
  joiner.Feed(Boundary(2, 40));
  joiner.Feed(Present(3, 50));
  joiner.Feed(Boundary(3, 60));
  EXPECT_TRUE(joiner.Take().empty());
  joiner.Feed(Present(4, 70));
  joiner.Feed(Boundary(4, 80));
  lines = joiner.Take();
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0].frame, 2);
  EXPECT_EQ(lines[0].present_seq, 2u);
  lines = joiner.Take(true);
  ASSERT_EQ(lines.size(), 2u);
  EXPECT_EQ(lines[1].frame, 4);
}

TEST(OrcaFrameLog, EveryPresentInAFrameGetsItsLine)
{
  Joiner joiner(RATE);
  joiner.Feed(Boundary(6, 50));
  joiner.Feed(Poll(100, 'd'));
  joiner.Feed(Poll(150, 'd'));
  joiner.Feed(Present(1, 200));
  joiner.Feed(Present(2, 210, false));  // a redraw without a new picture
  joiner.Feed(PresentId(9));            // present 2's
  joiner.Feed(Present(3, 220, false, false));  // no back buffer: nothing reached the window
  joiner.Feed(Boundary(7, 300, true));
  const auto lines = joiner.Take(true);
  ASSERT_EQ(lines.size(), 4u);
  EXPECT_EQ(lines[0].frame, 6);
  for (std::size_t i = 1; i < 4; ++i)
  {
    EXPECT_EQ(lines[i].present_seq, i);
    EXPECT_EQ(lines[i].frame, 7);
    EXPECT_TRUE(lines[i].excluded);
    EXPECT_EQ(lines[i].poll, 100u);
    EXPECT_EQ(lines[i].end, 300u);
  }
  EXPECT_FALSE(lines[1].present_backend.has_value());
  EXPECT_EQ(lines[2].present_backend, 9u);
  EXPECT_FALSE(lines[3].bound);
  // Only presents that handed a back buffer to the window system count.
  EXPECT_EQ(joiner.Presented(), 2u);
}

TEST(OrcaFrameLog, ALongSpanWithoutABoundaryNamesNoFrame)
{
  // A match's frame ends, then menus present with no boundary for longer than the hold: the next
  // boundary (a new match) must not claim the menus' presents.
  Joiner joiner(RATE, 2);
  joiner.Feed(Boundary(1, 10));
  joiner.Feed(Present(1, 20));
  joiner.Feed(Present(2, 30));
  joiner.Feed(Present(3, 40));
  auto lines = joiner.Take();
  ASSERT_EQ(lines.size(), 2u);
  EXPECT_EQ(lines[0].frame, 1);
  EXPECT_EQ(lines[1].present_seq, 1u);
  EXPECT_FALSE(lines[1].frame.has_value());
  joiner.Feed(Boundary(2, 50));
  lines = joiner.Take(true);
  ASSERT_EQ(lines.size(), 3u);
  EXPECT_EQ(lines[0].present_seq, 2u);
  EXPECT_FALSE(lines[0].frame.has_value());
  EXPECT_EQ(lines[1].present_seq, 3u);
  EXPECT_FALSE(lines[1].frame.has_value());
  EXPECT_FALSE(lines[2].present.has_value());
  EXPECT_EQ(lines[2].frame, 2);
  // The frame after it is named again.
  joiner.Feed(Present(4, 60));
  joiner.Feed(Boundary(3, 70));
  lines = joiner.Take(true);
  ASSERT_EQ(lines.size(), 1u);
  EXPECT_EQ(lines[0].frame, 3);
}

TEST(OrcaFrameLog, FormatsCsv)
{
  const Anchor anchor{0, 1000.0, RATE};
  Line line;
  line.present = 20'000;
  line.present_seq = 7;
  line.bound = true;
  line.picture = true;
  line.frame = 42;
  line.source = 'd';
  line.poll = 10'000;  // 1 ms
  line.display = 25'000;
  line.display_q = 'x';
  line.mode = Mode::Overlay;
  line.end = 30'000;
  EXPECT_EQ(Orca::FrameLog::FormatLine(line, anchor),
            "7,f,42,0,d,10000,1001.000,20000,1002.000,25000,1002.500,x,overlay,30000,1003.000\n");
  // A menu present: no frame, no display time.
  Line menu;
  menu.present = 10'000;
  menu.present_seq = 3;
  menu.bound = true;
  EXPECT_EQ(Orca::FrameLog::FormatLine(menu, anchor), "3,r,,,,,,10000,1001.000,,,,,,\n");
  Line unbound = menu;
  unbound.bound = false;
  EXPECT_EQ(Orca::FrameLog::FormatLine(unbound, anchor).substr(0, 4), "3,n,");
  // A forward frame with nothing presented.
  Line empty;
  empty.frame = 1;
  empty.excluded = true;
  empty.end = 0;
  EXPECT_EQ(Orca::FrameLog::FormatLine(empty, anchor), ",,1,1,,,,,,,,,,0,1000.000\n");
  // The header names as many columns as every line has.
  const std::string header = Orca::FrameLog::HeaderLine();
  EXPECT_EQ(Commas(header), 14u);
  EXPECT_EQ(Commas(Orca::FrameLog::FormatLine(line, anchor)), 14u);
  EXPECT_EQ(Commas(Orca::FrameLog::FormatLine(menu, anchor)), 14u);
  EXPECT_EQ(Commas(Orca::FrameLog::FormatLine(empty, anchor)), 14u);
}

TEST(OrcaFrameLog, SummaryLine)
{
  EXPECT_EQ(Orca::FrameLog::SummaryLine(58, 57, true, false),
            "omc present diagnostic: presented 58 frames, screen-confirmed 57 in the last 1 s, "
            "window visible=true occluded=false");
  EXPECT_EQ(Orca::FrameLog::SummaryLine(0, 0, std::nullopt, std::nullopt),
            "omc present diagnostic: presented 0 frames, screen-confirmed 0 in the last 1 s, "
            "window visible=? occluded=?");
  EXPECT_EQ(Orca::FrameLog::SummaryLine(60, 0, true, std::nullopt),
            "omc present diagnostic: presented 60 frames, screen-confirmed 0 in the last 1 s, "
            "window visible=true occluded=?");
}

TEST(OrcaFrameLog, OffWithoutTheTestMark)
{
  const std::string folder = File::CreateTempDir();
  ASSERT_FALSE(folder.empty());
  const std::string path = folder + "/framelog.csv";
  {
    EnvScope env;
    // Nothing asked: off.
    env.Set("ORCA_TEST_FRAMELOG", "");
    Orca::FrameLog::Start();
    EXPECT_FALSE(Orca::FrameLog::On());
    // A path but no test mark (a player's session): off, and no file.
    env.Set("ORCA_TEST_FRAMELOG", path);
    env.Set("ORCA_TEST_COMMANDS", "");
    env.Set("ORCA_SESSION", "1");
    Orca::FrameLog::Start();
    EXPECT_FALSE(Orca::FrameLog::On());
    EXPECT_FALSE(File::Exists(path));
    // The test mark's other half: ORCA_TEST_COMMANDS=1 outside a session stays off too.
    env.Set("ORCA_TEST_COMMANDS", "1");
    env.Set("ORCA_SESSION", "");
    if (!Orca::SessionActive())
    {
      Orca::FrameLog::Start();
      EXPECT_FALSE(Orca::FrameLog::On());
      EXPECT_FALSE(File::Exists(path));
    }
  }
  File::DeleteDirRecursively(folder);
}

TEST(OrcaFrameLog, WritesLinesAndTheSummaryWithTheTestMark)
{
  const std::string folder = File::CreateTempDir();
  ASSERT_FALSE(folder.empty());
  const std::string path = folder + "/sub/framelog.csv";
  {
    EnvScope env;
    env.Set("ORCA_TEST_FRAMELOG", path);
    env.Set("ORCA_TEST_COMMANDS", "1");
    env.Set("ORCA_SESSION", "1");
    Orca::FrameLog::Start();
    ASSERT_TRUE(Orca::FrameLog::On());
    Orca::FrameLog::NoteWindow(true, false);
    for (int i = 0; i < 3; ++i)
      Orca::FrameLog::NotePresent(true, true);
    Orca::FrameLog::NoteDisplayed(Orca::FrameLog::LastPresent(), false,
                                  Orca::FrameLog::Ticks(), 0, 0, Mode::Unknown);
    // One summary, a second after the start.
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));
    Orca::FrameLog::Stop();
    EXPECT_FALSE(Orca::FrameLog::On());
  }
  std::string text;
  ASSERT_TRUE(File::ReadFileToString(path, text));
  EXPECT_EQ(text.rfind("# orca framelog v2 ", 0), 0u) << text;
  EXPECT_NE(text.find(Orca::FrameLog::HeaderLine()), std::string::npos) << text;
  EXPECT_NE(text.find("# omc present diagnostic: presented 3 frames, screen-confirmed 1 in the "
                      "last 1 s, window visible=true occluded=false\n"),
            std::string::npos)
      << text;
  // Three present lines, the last one shown.
  std::size_t presents = 0, shown = 0;
  std::size_t at = 0;
  while ((at = text.find('\n', at)) != std::string::npos)
  {
    ++at;
    if (at < text.size() && text[at] >= '1' && text[at] <= '9')
    {
      ++presents;
      const std::size_t end = text.find('\n', at);
      const std::string row = text.substr(at, end - at);
      EXPECT_EQ(Commas(row), 14u) << row;
      if (row.find(",x,") != std::string::npos)
        ++shown;
    }
  }
  EXPECT_EQ(presents, 3u) << text;
  EXPECT_EQ(shown, 1u) << text;
  File::DeleteDirRecursively(folder);
}
