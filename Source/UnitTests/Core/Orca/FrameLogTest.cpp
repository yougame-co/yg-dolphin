// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fmt/format.h>
#include <gtest/gtest.h>

#include "Common/FileUtil.h"
#include "Core/BroadcastSink.h"
#include "Core/Omc/PeerWait.h"
#include "Core/Orca/BroadcastTrace.h"
#include "Core/Orca/FrameLog.h"
#include "Core/Orca/Profile.h"
#include "Core/Rollback/Diag.h"

namespace
{
using Orca::FrameLog::Anchor;
using Orca::FrameLog::Event;
using Orca::FrameLog::Joiner;
using Orca::FrameLog::Kind;
using Orca::FrameLog::Line;
using Orca::FrameLog::Mode;
using Orca::FrameLog::RelayRow;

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
            "7,f,42,0,d,10000,1001.000,20000,1002.000,25000,1002.500,x,overlay,30000,1003.000,,,,,"
            "\n");
  // A menu present: no frame, no display time.
  Line menu;
  menu.present = 10'000;
  menu.present_seq = 3;
  menu.bound = true;
  EXPECT_EQ(Orca::FrameLog::FormatLine(menu, anchor), "3,r,,,,,,10000,1001.000,,,,,,,,,,,\n");
  Line unbound = menu;
  unbound.bound = false;
  EXPECT_EQ(Orca::FrameLog::FormatLine(unbound, anchor).substr(0, 4), "3,n,");
  // A forward frame with nothing presented.
  Line empty;
  empty.frame = 1;
  empty.excluded = true;
  empty.end = 0;
  EXPECT_EQ(Orca::FrameLog::FormatLine(empty, anchor), ",,1,1,,,,,,,,,,0,1000.000,,,,,\n");
  // A relayed packet's lines: only the relay columns.
  const RelayRow sent{true, 30'000, 181, 0x0badf00d};
  const RelayRow received{false, 45'000, 9, 0};
  EXPECT_EQ(Orca::FrameLog::FormatRelayLine(sent, anchor),
            std::string(15, ',') + "relay_send,30000,1003.000,181,0badf00d\n");
  EXPECT_EQ(Orca::FrameLog::FormatRelayLine(received, anchor),
            std::string(15, ',') + "relay_recv,45000,1004.500,9,\n");
  // The header names as many columns as every line has.
  const std::string header = Orca::FrameLog::HeaderLine();
  EXPECT_EQ(header.substr(header.find(",end_ms,")), ",end_ms,relay,relay_t,relay_ms,bytes,key\n");
  EXPECT_EQ(Commas(header), 19u);
  EXPECT_EQ(Commas(Orca::FrameLog::FormatLine(line, anchor)), 19u);
  EXPECT_EQ(Commas(Orca::FrameLog::FormatLine(menu, anchor)), 19u);
  EXPECT_EQ(Commas(Orca::FrameLog::FormatLine(empty, anchor)), 19u);
  EXPECT_EQ(Commas(Orca::FrameLog::FormatRelayLine(sent, anchor)), 19u);
  EXPECT_EQ(Commas(Orca::FrameLog::FormatRelayLine(received, anchor)), 19u);
}

// The relayed match packets are the room's {"t":"omc"} frames, sent with "to" and received with
// "from" (the room may write '/' as "\/"): the same packet has the same key on both ends.
TEST(OrcaFrameLog, RelayFramesAndTheirKey)
{
  const std::string sent = R"({"t":"omc","to":"seat-b","d":"T01DMQAB/w+z"})";
  const std::string received = R"({"t":"omc","from":"seat-a","d":"T01DMQAB\/w+z"})";
  EXPECT_TRUE(Orca::FrameLog::IsRelayFrame(sent));
  EXPECT_TRUE(Orca::FrameLog::IsRelayFrame(received));
  for (const char* other : {R"({"t":"msg","d":{"k":"relay","v":"1"}})",
                            R"({"t":"carrier","c":"room-relay"})", R"({"t":"begin","revision":3})",
                            R"({"t":"welcome","room":{"omc":{"fps":150}}})", ""})
  {
    EXPECT_FALSE(Orca::FrameLog::IsRelayFrame(other)) << other;
  }
  const u32 key = Orca::FrameLog::RelayKey(sent);
  EXPECT_NE(key, 0u);
  EXPECT_EQ(Orca::FrameLog::RelayKey(received), key);
  // FNV-1a of the payload alone.
  u32 fnv = 2166136261u;
  for (const char c : std::string_view("T01DMQAB/w+z"))
    fnv = (fnv ^ static_cast<u8>(c)) * 16777619u;
  EXPECT_EQ(key, fnv);
  EXPECT_NE(Orca::FrameLog::RelayKey(R"({"t":"omc","to":"seat-b","d":"T01DMQAB/w+y"})"), key);
  // None without a payload.
  EXPECT_EQ(Orca::FrameLog::RelayKey(R"({"t":"omc","to":"seat-b"})"), 0u);
  EXPECT_EQ(Orca::FrameLog::RelayKey(R"({"t":"omc","to":"seat-b","d":""})"), 0u);
}

// Relay events never touch the present lines (their frames, holds and displays): those come out
// exactly as without them, and the relay lines come apart, in order.
TEST(OrcaFrameLog, RelayLinesLeaveThePresentLinesAlone)
{
  const std::vector<Event> presents{
      Boundary(0, 100), Poll(150),         Present(1, 200),
      PresentId(11),    Boundary(1, 300),  Displayed(11, true, 310, 5, 5),
      Poll(350),        Present(2, 400),   Boundary(2, 500)};
  const auto relay = [](bool send, u64 ticks, u64 bytes, u32 key) {
    Event e;
    e.kind = Kind::Relay;
    e.flag = send ? Orca::FrameLog::RELAY_SEND : Orca::FrameLog::RELAY_RECV;
    e.ticks = ticks;
    e.id = bytes;
    e.a = key;
    return e;
  };
  const Anchor anchor{0, 1000.0, RATE};
  const auto take = [&](Joiner& joiner, bool all, std::vector<std::string>* out) {
    for (const Line& line : joiner.Take(all))
      out->push_back(Orca::FrameLog::FormatLine(line, anchor));
  };
  // A hold of 2 lines: three relay events after every present event would push the present lines
  // out before their display came, if a relay line counted.
  Joiner plain(RATE, 2);
  Joiner mixed(RATE, 2);
  std::vector<std::string> want, got;
  std::vector<RelayRow> rows;
  for (std::size_t i = 0; i < presents.size(); ++i)
  {
    plain.Feed(presents[i]);
    mixed.Feed(presents[i]);
    for (u32 j = 0; j < 3; ++j)
      mixed.Feed(relay(j != 1, presents[i].ticks + j + 1, 100 + i, static_cast<u32>(i * 3 + j)));
    take(plain, false, &want);
    take(mixed, false, &got);
    // Written as they come, between any two writes.
    const auto taken = mixed.TakeRelays();
    EXPECT_EQ(taken.size(), 3u);
    rows.insert(rows.end(), taken.begin(), taken.end());
  }
  take(plain, true, &want);
  take(mixed, true, &got);
  EXPECT_EQ(got, want);
  // Frame 0's line (nothing presented), then presents 1 (shown, exactly) and 2.
  ASSERT_EQ(got.size(), 3u);
  EXPECT_NE(got[1].find(",x,"), std::string::npos) << got[1];
  EXPECT_EQ(mixed.Presented(), plain.Presented());
  EXPECT_EQ(mixed.Confirmed(), plain.Confirmed());
  EXPECT_EQ(mixed.UnmatchedDisplays(), 0u);
  EXPECT_TRUE(mixed.TakeRelays().empty());
  ASSERT_EQ(rows.size(), presents.size() * 3);
  for (std::size_t i = 0; i < rows.size(); ++i)
  {
    SCOPED_TRACE(i);
    EXPECT_EQ(rows[i].send, i % 3 != 1);
    EXPECT_EQ(rows[i].ticks, presents[i / 3].ticks + i % 3 + 1);
    EXPECT_EQ(rows[i].bytes, 100 + i / 3);
    EXPECT_EQ(rows[i].key, i);
  }
}

// With the test mark, each relayed packet handed to ygnet or by it gets its line in the file;
// another room frame gets none.
TEST(OrcaFrameLog, WritesRelayLinesWithTheTestMark)
{
  const std::string folder = File::CreateTempDir();
  ASSERT_FALSE(folder.empty());
  const std::string path = folder + "/framelog.csv";
  const std::string sent = R"({"t":"omc","to":"seat-b","d":"T01DMQAB/w+z"})";
  const std::string received = R"({"t":"omc","from":"seat-b","d":"T01DMQAC\/w+z"})";
  const double before_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
  u64 first = 0, last = 0;
  {
    EnvScope env;
    env.Set("ORCA_TEST_FRAMELOG", path);
    env.Set("ORCA_TEST_COMMANDS", "1");
    env.Set("ORCA_SESSION", "1");
    Orca::FrameLog::Start();
    ASSERT_TRUE(Orca::FrameLog::On());
    first = Orca::FrameLog::Ticks();
    Orca::FrameLog::NoteRelay(true, sent);
    Orca::FrameLog::NoteRelay(true, R"({"t":"msg","d":{"k":"relay","v":"1"}})");
    Orca::FrameLog::NoteRelay(false, received);
    Orca::FrameLog::NoteRelay(false, R"({"t":"lobby","ready":[]})");
    last = Orca::FrameLog::Ticks();
    Orca::FrameLog::Stop();
  }
  const double after_ms = std::chrono::duration<double, std::milli>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
  std::string text;
  ASSERT_TRUE(File::ReadFileToString(path, text));
  std::vector<std::string> relays;
  for (std::size_t at = 0, end; at < text.size(); at = end + 1)
  {
    end = text.find('\n', at);
    if (end == std::string::npos)
      end = text.size();
    const std::string row = text.substr(at, end - at);
    if (row.find(",relay_send,") != std::string::npos ||
        row.find(",relay_recv,") != std::string::npos)
    {
      relays.push_back(row);
    }
  }
  ASSERT_EQ(relays.size(), 2u) << text;
  const auto check = [&](const std::string& row, const char* kind, const std::string& frame) {
    SCOPED_TRACE(row);
    EXPECT_EQ(Commas(row), 19u);
    EXPECT_EQ(row.rfind(std::string(15, ','), 0), 0u);
    // kind, relay_t, relay_ms, bytes, key
    std::vector<std::string> fields;
    for (std::size_t at = 15, comma; at <= row.size(); at = comma + 1)
    {
      comma = row.find(',', at);
      if (comma == std::string::npos)
        comma = row.size();
      fields.push_back(row.substr(at, comma - at));
    }
    ASSERT_EQ(fields.size(), 5u);
    EXPECT_EQ(fields[0], kind);
    const u64 ticks = std::stoull(fields[1]);
    EXPECT_GE(ticks, first);
    EXPECT_LE(ticks, last);
    const double ms = std::stod(fields[2]);
    EXPECT_GE(ms, before_ms - 1000);
    EXPECT_LE(ms, after_ms + 1000);
    EXPECT_EQ(fields[3], std::to_string(frame.size()));
    EXPECT_EQ(fields[4], fmt::format("{:08x}", Orca::FrameLog::RelayKey(frame)));
  };
  check(relays[0], "relay_send", sent);
  check(relays[1], "relay_recv", received);
  File::DeleteDirRecursively(folder);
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

TEST(OrcaFrameLog, BroadcastCostsUseNearestRankAndCountEveryDrop)
{
  Orca::BroadcastTrace::Samples samples;
  EXPECT_TRUE(samples.Summary().empty());
  for (u64 i = 100; i > 0; --i)
  {
    samples.Add({.submit_ns = i * 1'000'000, .flush_ns = i * 2'000'000,
                 .drops = i == 1 ? 3u : 0u, .ready = i % 2 == 0, .submitted = true,
                 .flushed = true});
    samples.write.push_back(i * 3'000'000);
  }
  EXPECT_EQ(samples.Summary(),
            "broadcast 100 frames, ready 50, drops 3, submitted 100, flushed 100, writes 100; "
            "submit ms mean 50.500 p95 95.000 p99 99.000, "
            "flush ms mean 101.000 p95 190.000 p99 198.000, "
            "ring-write ms mean 151.500 p95 285.000 p99 297.000");
}

TEST(OrcaFrameLog, LiveBroadcastWindowsAreIndependentOfMatchAndCsv)
{
  namespace Trace = Orca::BroadcastTrace;
  using namespace std::chrono_literals;
  const Trace::Clock::time_point start{};
  Trace::Reset();
  Trace::SetLive(true, {960, 540, 60}, "D3D", start);
  const u64 id = Trace::NextId();
  Trace::Record({.id = id, .submit_ns = 2'000'000, .flush_ns = 1'000'000, .drops = 2,
                 .ready = true, .submitted = true, .flushed = true});
  Trace::RecordWrite(id, 3'000'000);
  const u64 delayed = Trace::NextId();
  EXPECT_TRUE(Trace::Drain(nullptr, false, start + 29s).empty());
  Trace::Reset();  // A match starts partway through the feed.
  Trace::Record({.id = Trace::NextId()});  // Cadence skip.
  const auto first = Trace::Drain(nullptr, false, start + 30s);
  ASSERT_EQ(first.size(), 1u);
  EXPECT_EQ(first[0],
            "orca: broadcast cost 960x540@60 d3d11 window=30.000s "
            "submit_ms=[mean 1.000 p95 2.000 p99 2.000] "
            "flush_ms=[mean 0.500 p95 1.000 p99 1.000] "
            "write_ms=[mean 3.000 p95 3.000 p99 3.000] "
            "captures=1 dropped=2 ready=1 frames=2 flushed=1 writes=1");
  EXPECT_TRUE(Trace::Drain(nullptr, false, start + 59s).empty());
  // A write can arrive after a match boundary and a periodic report.
  Trace::RecordWrite(delayed, 4'000'000);
  Trace::Record({.id = Trace::NextId(), .drops = 1});
  const auto last = Trace::Drain(nullptr, false, start + 60s);
  ASSERT_EQ(last.size(), 1u);
  EXPECT_TRUE(last[0].ends_with("write_ms=[mean 4.000 p95 4.000 p99 4.000] "
                                "captures=0 dropped=1 ready=0 frames=1 flushed=0 writes=1"));
  Trace::SetLive(false, {960, 540, 60}, "D3D", start + 61s);
  Trace::SetLive(false, {960, 540, 60}, "D3D", start + 62s);
  const auto off = Trace::Drain(nullptr, true, start + 63s);
  ASSERT_EQ(off.size(), 2u);
  EXPECT_TRUE(off[1].starts_with("orca: broadcast cost 960x540@60 d3d11 window=0.000s"));
  EXPECT_TRUE(off[0].ends_with("captures=0 dropped=0 ready=0 frames=0 flushed=0 writes=0"));
  EXPECT_TRUE(Trace::Summary().starts_with(
      "broadcast 2 frames, ready 0, drops 1, submitted 0, flushed 0, writes 0"));
  Trace::Reset();
}

TEST(OrcaFrameLog, LiveBroadcastOffRestartResizeAndExitBetweenDrains)
{
  namespace Trace = Orca::BroadcastTrace;
  using namespace std::chrono_literals;
  const Trace::Clock::time_point start{};
  Trace::SetLive(true, {960, 540, 60}, "Metal", start);
  const u64 old = Trace::NextId();
  Trace::Record({.id = old, .submitted = true});
  Trace::SetLive(false, {960, 540, 60}, "Metal", start + 1s);
  Trace::SetLive(true, {640, 480, 30}, "Metal", start + 2s);
  Trace::RecordWrite(old, 8'000'000);
  Trace::SetLive(true, {}, "Metal", start + 3s);
  Trace::Record({.id = Trace::NextId(), .drops = 3});
  std::string csv;
  const auto lines = Trace::Drain(&csv, true, start + 5s);
  ASSERT_EQ(lines.size(), 3u);
  EXPECT_TRUE(lines[0].starts_with("orca: broadcast cost 960x540@60 Metal window=1.000s"));
  EXPECT_NE(lines[0].find("captures=1 dropped=0"), std::string::npos);
  EXPECT_TRUE(lines[1].starts_with("orca: broadcast cost 640x480@30 Metal window=1.000s"));
  EXPECT_TRUE(lines[1].ends_with("captures=0 dropped=0 ready=0 frames=0 flushed=0 writes=0"));
  EXPECT_TRUE(lines[2].starts_with("orca: broadcast cost 1280x720@30 Metal window=2.000s"));
  EXPECT_TRUE(lines[2].ends_with("captures=0 dropped=3 ready=0 frames=1 flushed=0 writes=0"));
  EXPECT_NE(csv.find(fmt::format("# broadcast id={} ring_write_ns=8000000", old)), std::string::npos);
  EXPECT_TRUE(Trace::Drain(nullptr, true, start + 6s).empty());
  Trace::Reset();
}

TEST(OrcaFrameLog, BroadcastTraceKeepsWorkerIdsAcrossMatches)
{
  namespace Trace = Orca::BroadcastTrace;
  const std::string folder = File::CreateTempDir();
  ASSERT_FALSE(folder.empty());
  const std::string path = folder + "/broadcast.csv";
  EnvScope env;
  env.Set("ORCA_SESSION", "1");
  env.Set("ORCA_TEST_FRAMELOG", path);
  env.Set("ORCA_TEST_COMMANDS", "1");
  env.Set("ORCA_TEST_PERF", "");
  Orca::FrameLog::Start();
  EXPECT_TRUE(Trace::On());
  const u64 before = Trace::NextId();
  Trace::Record({.id = before, .drops = 3});
  Rollback::Diag::ResetSummary();
  const u64 id = Trace::NextId();
  Trace::Record({.id = id, .present = 42, .submit_ns = 1'000'000, .drops = 2,
                 .ready = true, .submitted = true});
  Trace::RecordWrite(before, 99'000'000);
  Trace::RecordWrite(id, 2'000'000);
  Trace::Record({.id = Trace::NextId()});  // cadence skip
  const auto summary = Rollback::Diag::DescribeWindow();
  EXPECT_NE(summary.find("broadcast 2 frames, ready 1, drops 2, submitted 1, flushed 0, writes 1"),
            std::string::npos) << summary;
  EXPECT_NE(summary.find("submit ms mean 0.500"), std::string::npos);
  EXPECT_NE(summary.find("flush ms mean 0.000"), std::string::npos);
  EXPECT_NE(summary.find("ring-write ms mean 2.000"), std::string::npos);
  Orca::FrameLog::Stop();
  EXPECT_FALSE(Trace::On());
  std::string text;
  ASSERT_TRUE(File::ReadFileToString(path, text));
  const std::string prefix = fmt::format("# broadcast id={} ", id);
  EXPECT_NE(text.find(prefix + "present=42 submitted=true submit_ns=1000000 flushed=false "
                              "flush_ns=0 ready=true drops=2\n"), std::string::npos);
  EXPECT_NE(text.find(prefix + "ring_write_ns=2000000\n"), std::string::npos);
  File::DeleteDirRecursively(folder);
}

TEST(OrcaFrameLog, PeerDiagnosticsRequireMarkedFrameLogOrPerf)
{
  const std::string folder = File::CreateTempDir();
  ASSERT_FALSE(folder.empty());
  const std::string path = folder + "/peer.csv";
  EnvScope env;
  env.Set("ORCA_SESSION", "1");
  env.Set("ORCA_TEST_FRAMELOG", path);
  env.Set("ORCA_TEST_COMMANDS", "");
  env.Set("ORCA_TEST_PERF", "");
  Orca::FrameLog::Start();
  EXPECT_FALSE(Omc::PeerWait::On());
  EXPECT_FALSE(Orca::BroadcastTrace::On());
  Orca::FrameLog::Stop();

  env.Set("ORCA_TEST_PERF", "1");
  Orca::FrameLog::Start();
  EXPECT_TRUE(Omc::PeerWait::On());
  EXPECT_TRUE(Orca::BroadcastTrace::On());
  EXPECT_FALSE(Orca::FrameLog::On());
  Orca::FrameLog::Stop();
  EXPECT_FALSE(File::Exists(path));
  EXPECT_FALSE(Omc::PeerWait::On());

  env.Set("ORCA_TEST_COMMANDS", "1");
  env.Set("ORCA_TEST_PERF", "");
  Orca::FrameLog::Start();
  EXPECT_TRUE(Omc::PeerWait::On());
  Omc::PeerWait::Trace trace(Omc::PeerWait::Carrier::Relay);
  trace.Begin({207, 208, 200, 205, 7}, 1000);
  trace.Polled(1000, 21001, true);
  trace.End(21001);
  Orca::FrameLog::Stop();
  EXPECT_FALSE(Omc::PeerWait::On());
  std::string text;
  ASSERT_TRUE(File::ReadFileToString(path, text));
  EXPECT_TRUE(text.starts_with("# orca framelog v3 "));
  EXPECT_NE(text.find("# omc peer wait: carrier=room_relay start_us=1000 wait_us=20001 "),
            std::string::npos);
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
  EXPECT_EQ(text.rfind("# orca framelog v3 ", 0), 0u) << text;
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
      EXPECT_EQ(Commas(row), 19u) << row;
      if (row.find(",x,") != std::string::npos)
        ++shown;
    }
  }
  EXPECT_EQ(presents, 3u) << text;
  EXPECT_EQ(shown, 1u) << text;
  File::DeleteDirRecursively(folder);
}
