// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/FrameLog.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <thread>

#include <fmt/format.h>

#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/Logging/LogManager.h"
#include "Common/Thread.h"
#include "Common/Version.h"
#include "Core/Omc/PeerWait.h"
#include "Core/Orca/BroadcastTrace.h"
#include "Core/Orca/Profile.h"

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach_time.h>
#else
#include <time.h>
#endif

namespace Orca::FrameLog
{
std::atomic<bool> g_on{false};

namespace
{
#if defined(__APPLE__)
const mach_timebase_info_data_t& Timebase()
{
  static const mach_timebase_info_data_t timebase = [] {
    mach_timebase_info_data_t info{};
    mach_timebase_info(&info);
    if (info.numer == 0 || info.denom == 0)
      info = {1, 1};
    return info;
  }();
  return timebase;
}
#endif

const char* ClockName()
{
#if defined(_WIN32)
  return "qpc";
#elif defined(__APPLE__)
  return "mach";
#else
  return "monotonic";
#endif
}

void Field(std::string* out, const std::optional<u64>& ticks, const Anchor& anchor)
{
  if (ticks)
    *out += fmt::format(",{},{:.3f}", *ticks, EpochMs(anchor, *ticks));
  else
    *out += ",,";
}

const char* Tri(const std::optional<bool>& value)
{
  return !value ? "?" : *value ? "true" : "false";
}
}  // namespace

u64 Ticks()
{
#if defined(_WIN32)
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  return static_cast<u64>(now.QuadPart);
#elif defined(__APPLE__)
  return mach_absolute_time();
#else
  timespec now{};
  clock_gettime(CLOCK_MONOTONIC, &now);
  return static_cast<u64>(now.tv_sec) * 1000000000ULL + static_cast<u64>(now.tv_nsec);
#endif
}

u64 TicksPerSecond()
{
#if defined(_WIN32)
  static const u64 rate = [] {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return static_cast<u64>(frequency.QuadPart);
  }();
  return rate;
#elif defined(__APPLE__)
  // ticks * numer / denom = ns.
  const auto& timebase = Timebase();
  return static_cast<u64>(1e9 * timebase.denom / timebase.numer);
#else
  return 1000000000ULL;
#endif
}

u64 TicksFromHostSeconds(double seconds)
{
  if (!(seconds > 0))
    return 0;
#if defined(__APPLE__)
  const auto& timebase = Timebase();
  return static_cast<u64>(seconds * 1e9 * timebase.denom / timebase.numer + 0.5);
#else
  return static_cast<u64>(seconds * static_cast<double>(TicksPerSecond()) + 0.5);
#endif
}

const char* ModeName(Mode mode)
{
  switch (mode)
  {
  case Mode::Composed:
    return "composed";
  case Mode::Overlay:
    return "overlay";
  case Mode::None:
    return "none";
  case Mode::Failure:
    return "failure";
  case Mode::Unknown:
    break;
  }
  return "";
}

double EpochMs(const Anchor& anchor, u64 ticks)
{
  const double delta = ticks >= anchor.ticks ? static_cast<double>(ticks - anchor.ticks) :
                                               -static_cast<double>(anchor.ticks - ticks);
  return anchor.epoch_ms + delta * 1000.0 / static_cast<double>(anchor.per_second);
}

std::string HeaderLine()
{
  return "present,pic,frame,x,src,poll_t,poll_ms,present_t,present_ms,display_t,display_ms,dq,"
         "mode,end_t,end_ms,relay,relay_t,relay_ms,bytes,key\n";
}

std::string FormatLine(const Line& line, const Anchor& anchor)
{
  std::string out;
  if (line.present)
    out += fmt::format("{},{}", line.present_seq, !line.bound ? 'n' : line.picture ? 'f' : 'r');
  else
    out += ',';
  out += ',';
  if (line.frame)
    out += fmt::format("{},{}", *line.frame, line.excluded ? 1 : 0);
  else
    out += ',';
  out += ',';
  if (line.source)
    out += line.source;
  Field(&out, line.poll, anchor);
  Field(&out, line.present, anchor);
  Field(&out, line.display, anchor);
  out += ',';
  if (line.display_q)
    out += line.display_q;
  out += ',';
  out += ModeName(line.mode);
  Field(&out, line.end, anchor);
  // No relay columns.
  out += ",,,,,\n";
  return out;
}

std::string FormatRelayLine(const RelayRow& row, const Anchor& anchor)
{
  // The present and frame columns, empty.
  std::string out(15, ',');
  out += row.send ? "relay_send" : "relay_recv";
  Field(&out, row.ticks, anchor);
  out += fmt::format(",{},", row.bytes);
  if (row.key != 0)
    out += fmt::format("{:08x}", row.key);
  out += '\n';
  return out;
}

bool IsRelayFrame(std::string_view frame)
{
  return frame.starts_with(R"({"t":"omc",)");
}

u32 RelayKey(std::string_view frame)
{
  constexpr std::string_view d = R"("d":")";
  const std::size_t at = frame.find(d);
  if (at == std::string_view::npos)
    return 0;
  u32 hash = 2166136261u;
  bool any = false;
  for (std::size_t i = at + d.size(); i < frame.size(); ++i)
  {
    char c = frame[i];
    if (c == '"')
      break;
    // An escape: the character it stands for ("\/" for '/').
    if (c == '\\')
    {
      if (++i == frame.size())
        break;
      c = frame[i];
    }
    hash = (hash ^ static_cast<u8>(c)) * 16777619u;
    any = true;
  }
  return any ? hash : 0;
}

std::string SummaryLine(u64 presented, u64 confirmed, std::optional<bool> visible,
                        std::optional<bool> occluded)
{
  return fmt::format("omc present diagnostic: presented {} frames, screen-confirmed {} in the last "
                     "1 s, window visible={} occluded={}",
                     presented, confirmed, Tri(visible), Tri(occluded));
}

Line* Joiner::FindPresent(u64 key, bool backend)
{
  for (auto it = m_lines.rbegin(); it != m_lines.rend(); ++it)
  {
    if (it->present && (backend ? it->present_backend == key : it->present_seq == key))
      return &*it;
  }
  return nullptr;
}

void Joiner::Display(const Event& event)
{
  const bool backend = (event.flag & BACKEND_KEY) != 0;
  const Mode mode = static_cast<Mode>(event.flag & ~BACKEND_KEY);
  // DXGI: learn the refresh period from successive sync points.
  if (event.b != 0 && event.ticks != 0)
  {
    if (m_last_sync && event.b > m_last_sync->first && event.ticks > m_last_sync->second)
    {
      const double period = static_cast<double>(event.ticks - m_last_sync->second) /
                            static_cast<double>(event.b - m_last_sync->first);
      // 20-500 Hz.
      const double per_second = static_cast<double>(m_per_second);
      if (period >= per_second / 500 && period <= per_second / 20)
        m_period = period;
    }
    m_last_sync = std::make_pair(event.b, event.ticks);
  }
  Line* line = FindPresent(event.id, backend);
  if (!line)
  {
    ++m_unmatched;
    m_last_unmatched_key = event.id;
    return;
  }
  // DXGI reports the last present shown until another one is: the first report decides.
  if (line->settled)
    return;
  line->mode = mode;
  line->settled = true;
  if (event.ticks == 0)
  {
    line->display_q = 'd';
    return;
  }
  // The window system says it reached the screen, whether or not its time can be placed.
  ++m_confirmed;
  if (event.a == event.b)
  {
    line->display = event.ticks;
    line->display_q = 'x';
  }
  else if (event.b > event.a && m_period > 0)
  {
    const double back = static_cast<double>(event.b - event.a) * m_period;
    if (back < static_cast<double>(event.ticks))
    {
      line->display = event.ticks - static_cast<u64>(back + 0.5);
      line->display_q = 'e';
    }
  }
}

void Joiner::Boundary(const Event& event)
{
  // The lines presented since the last forward boundary ran in this frame, when its start is known.
  bool any = false;
  for (auto it = m_lines.rbegin(); it != m_lines.rend() && !it->closed; ++it)
  {
    it->closed = true;
    if (!m_framing)
      continue;
    it->frame = event.frame;
    it->excluded = event.flag != 0;
    it->end = event.ticks;
    it->poll = m_poll;
    it->source = m_source;
    any = true;
  }
  if (!any)
  {
    // A forward frame with nothing presented in it (or with a start unknown) still gets its line.
    Line line;
    line.frame = event.frame;
    line.excluded = event.flag != 0;
    line.end = event.ticks;
    line.poll = m_poll;
    line.source = m_source;
    line.closed = true;
    line.settled = true;
    m_lines.push_back(std::move(line));
  }
  m_poll.reset();
  m_source = 0;
  m_framing = true;
}

void Joiner::Feed(const Event& event)
{
  switch (event.kind)
  {
  case Kind::Poll:
    // The first read after the last forward boundary is the one this frame's input came from.
    if (!m_poll)
    {
      m_poll = event.ticks;
      m_source = static_cast<char>(event.flag);
    }
    break;
  case Kind::Present:
  {
    m_last_present_seq = event.id;
    Line line;
    line.present = event.ticks;
    line.present_seq = event.id;
    line.bound = (event.flag & PRESENT_BOUND) != 0;
    line.picture = (event.flag & PRESENT_PICTURE) != 0;
    if (line.bound)
      ++m_presented;
    m_lines.push_back(std::move(line));
    break;
  }
  case Kind::PresentId:
    if (Line* line = FindPresent(m_last_present_seq, false))
      line->present_backend = event.id;
    break;
  case Kind::Displayed:
    Display(event);
    break;
  case Kind::Boundary:
    Boundary(event);
    break;
  case Kind::Relay:
    m_relays.push_back(
        RelayRow{event.flag == RELAY_SEND, event.ticks, event.id, static_cast<u32>(event.a)});
    break;
  }
}

std::vector<RelayRow> Joiner::TakeRelays()
{
  return std::exchange(m_relays, {});
}

std::vector<Line> Joiner::Take(bool all)
{
  std::vector<Line> out;
  while (!m_lines.empty() &&
         (all || (m_lines.front().settled && m_lines.front().closed) || m_lines.size() > m_hold))
  {
    // Written before its frame ended: the running frame's lines can no longer all be named.
    if (!m_lines.front().closed)
      m_framing = false;
    out.push_back(std::move(m_lines.front()));
    m_lines.pop_front();
  }
  return out;
}

// ---- At run time ----

namespace
{
// About 34 s of events at 4 a frame: the writer drains it every 20 ms.
Ring<8192> s_ring;
std::atomic<u64> s_dropped{0};
std::atomic<u64> s_present_seq{0};
std::atomic<bool> s_stop{false};
// The window: -1 unknown, 0 no, 1 yes.
std::atomic<int> s_window_visible{-1};
std::atomic<int> s_window_occluded{-1};
File::IOFile s_file;
std::thread s_writer;

void Push(const Event& event)
{
  if (!s_ring.Push(event))
    s_dropped.fetch_add(1, std::memory_order_relaxed);
}

std::optional<bool> ReadTri(const std::atomic<int>& value)
{
  const int v = value.load(std::memory_order_relaxed);
  if (v < 0)
    return std::nullopt;
  return v != 0;
}

Anchor ReadAnchor()
{
  Anchor best;
  u64 best_span = std::numeric_limits<u64>::max();
  for (int i = 0; i < 5; ++i)
  {
    const u64 before = Ticks();
    const auto system = std::chrono::system_clock::now();
    const u64 after = Ticks();
    if (after - before < best_span)
    {
      best_span = after - before;
      best.ticks = before + (after - before) / 2;
      best.epoch_ms =
          std::chrono::duration<double, std::milli>(system.time_since_epoch()).count();
      best.per_second = TicksPerSecond();
    }
  }
  return best;
}

// To the normal log beside the omc lines (ROLLBACK, on when embedded); to stderr, which the app
// keeps too, when that category is off.
void SayToLog(const std::string& line)
{
  auto* const logs = Common::Log::LogManager::GetInstance();
  if (logs && logs->IsEnabled(Common::Log::LogType::ROLLBACK, Common::Log::LogLevel::LNOTICE))
    NOTICE_LOG_FMT(ROLLBACK, "{}", line);
  else
    std::fprintf(stderr, "%s\n", line.c_str());
}

void WriterLoop(bool csv)
{
  Common::SetCurrentThreadName("Orca FrameLog");
  Joiner joiner(TicksPerSecond());
  Anchor anchor = ReadAnchor();
  u64 dropped_said = 0;
  u64 unmatched_said = 0;
  u64 unmatched_at = Ticks();
  u64 summary_at = Ticks();
  u64 presented_said = 0;
  u64 confirmed_said = 0;
  for (;;)
  {
    const bool stopping = s_stop.load(std::memory_order_acquire);
    while (const auto event = s_ring.Pop())
      joiner.Feed(*event);
    const u64 now = Ticks();
    // Re-pair the clocks every second, so a long run follows the wall clock.
    if (now - anchor.ticks > TicksPerSecond())
      anchor = ReadAnchor();
    std::string out;
    for (const Line& line : joiner.Take(stopping))
      out += FormatLine(line, anchor);
    for (const RelayRow& row : joiner.TakeRelays())
      out += FormatRelayLine(row, anchor);
    const u64 dropped = s_dropped.load(std::memory_order_relaxed);
    if (dropped != dropped_said)
    {
      out += fmt::format("# dropped {} events in all (the ring was full)\n", dropped);
      dropped_said = dropped;
    }
    // A display event that names no present: an already written line's, or (every frame) a
    // backend whose numbers don't match. Said at most every 5 s.
    if (joiner.UnmatchedDisplays() != unmatched_said &&
        (stopping || now - unmatched_at > 5 * TicksPerSecond()))
    {
      out += fmt::format("# display events matching no present: {} in all (last key {})\n",
                         joiner.UnmatchedDisplays(), joiner.LastUnmatchedKey());
      unmatched_said = joiner.UnmatchedDisplays();
      unmatched_at = now;
    }
    if (csv && now - summary_at >= TicksPerSecond())
    {
      const std::string summary =
          SummaryLine(joiner.Presented() - presented_said, joiner.Confirmed() - confirmed_said,
                      ReadTri(s_window_visible), ReadTri(s_window_occluded));
      presented_said = joiner.Presented();
      confirmed_said = joiner.Confirmed();
      summary_at = now;
      SayToLog(summary);
      out += fmt::format("# {}\n", summary);
    }
    for (const auto& line : BroadcastTrace::Drain(csv ? &out : nullptr, stopping))
      SayToLog(line);
    while (const auto line = Omc::PeerWait::TakeLine())
    {
      SayToLog(*line);
      if (csv)
        out += fmt::format("# {}\n", *line);
    }
    if (csv && !out.empty())
    {
      s_file.WriteString(out);
      s_file.Flush();
    }
    if (stopping)
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  if (csv)
    s_file.Close();
}

bool OpenLog()
{
  const std::string path = GetEnv("ORCA_TEST_FRAMELOG");
  if (path.empty())
    return false;
  // The test mark, as ORCA_TEST_PERF (Perf.cpp TestRun).
  if (GetEnv("ORCA_TEST_COMMANDS") != "1" || !SessionActive())
  {
    std::fprintf(stderr,
                 "Orca: ORCA_TEST_FRAMELOG is read only with ORCA_TEST_COMMANDS=1 in a session\n");
    return false;
  }
  File::CreateFullPath(path);
  if (!s_file.Open(path, "wb"))
  {
    std::fprintf(stderr, "Orca: ORCA_TEST_FRAMELOG: can't write %s\n", path.c_str());
    return false;
  }
  const Anchor anchor = ReadAnchor();
  s_file.WriteString(fmt::format("# orca framelog v3 rev={} clock={} ticks_per_s={} "
                                 "anchor_t={} anchor_ms={:.3f}\n",
                                 Common::GetScmRevGitStr().substr(0, 10), ClockName(),
                                 TicksPerSecond(), anchor.ticks, anchor.epoch_ms));
  s_file.WriteString(HeaderLine());
  s_file.Flush();
  std::fprintf(stderr, "Orca: frame timing log to %s (ORCA_TEST_FRAMELOG)\n", path.c_str());
  return true;
}
}  // namespace

void Start()
{
  if (s_writer.joinable())
    return;
  const bool csv = OpenLog();
  if (!csv && GetEnv("ORCA_TEST_PERF").empty())
    return;
  BroadcastTrace::Reset();
  BroadcastTrace::g_on.store(true, std::memory_order_relaxed);
  s_stop.store(false, std::memory_order_relaxed);
  s_writer = std::thread(WriterLoop, csv);
  g_on.store(csv, std::memory_order_relaxed);
  Omc::PeerWait::g_on.store(true, std::memory_order_relaxed);
  std::atexit(Stop);
}

void Stop()
{
  if (!s_writer.joinable())
    return;
  BroadcastTrace::g_on.store(false, std::memory_order_relaxed);
  Omc::PeerWait::g_on.store(false, std::memory_order_relaxed);
  g_on.store(false, std::memory_order_relaxed);
  s_stop.store(true, std::memory_order_release);
  s_writer.join();
}

void NoteBoundary(s64 frame, bool excluded)
{
  Event event;
  event.kind = Kind::Boundary;
  event.frame = frame;
  event.flag = excluded ? 1 : 0;
  event.ticks = Ticks();
  Push(event);
}

void NotePoll(char source)
{
  Event event;
  event.kind = Kind::Poll;
  event.flag = static_cast<u8>(source);
  event.ticks = Ticks();
  Push(event);
}

u64 NotePresent(bool bound, bool picture)
{
  const u64 seq = s_present_seq.fetch_add(1, std::memory_order_relaxed) + 1;
  Event event;
  event.kind = Kind::Present;
  event.id = seq;
  event.flag = static_cast<u8>((bound ? PRESENT_BOUND : 0) | (picture ? PRESENT_PICTURE : 0));
  event.ticks = Ticks();
  Push(event);
  return seq;
}

u64 LastPresent()
{
  return s_present_seq.load(std::memory_order_relaxed);
}

void NotePresentId(u64 id)
{
  Event event;
  event.kind = Kind::PresentId;
  event.id = id;
  Push(event);
}

void NoteDisplayed(u64 key, bool backend, u64 ticks, u64 present_refresh, u64 sync_refresh,
                   Mode mode)
{
  Event event;
  event.kind = Kind::Displayed;
  event.id = key;
  event.ticks = ticks;
  event.a = present_refresh;
  event.b = sync_refresh;
  event.flag = static_cast<u8>(static_cast<u8>(mode) | (backend ? BACKEND_KEY : 0));
  Push(event);
}

void NoteRelay(bool send, std::string_view frame)
{
  // The time first, as near the hand-off as this can be.
  const u64 ticks = Ticks();
  if (!IsRelayFrame(frame))
    return;
  Event event;
  event.kind = Kind::Relay;
  event.flag = send ? RELAY_SEND : RELAY_RECV;
  event.ticks = ticks;
  event.id = frame.size();
  event.a = RelayKey(frame);
  Push(event);
}

void NoteWindow(std::optional<bool> visible, std::optional<bool> occluded)
{
  s_window_visible.store(visible ? (*visible ? 1 : 0) : -1, std::memory_order_relaxed);
  s_window_occluded.store(occluded ? (*occluded ? 1 : 0) : -1, std::memory_order_relaxed);
}
}  // namespace Orca::FrameLog
