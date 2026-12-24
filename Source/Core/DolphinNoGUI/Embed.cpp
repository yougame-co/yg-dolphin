// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinNoGUI/Embed.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#ifdef __linux__
#include <filesystem>
#endif
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "Common/Logging/Log.h"
#include "Core/Orca/BootPhase.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/Controllers.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/LocalPorts.h"
#include "Core/Orca/UX/PagePick.h"
#include "Core/Orca/UX/QueueApp.h"
#include "Core/Orca/UX/SetEnd.h"
#include "Core/Orca/UX/TextEntry.h"
#include "InputCommon/MenuClick.h"

namespace Embed
{
namespace
{
// Never destroyed: the reader thread may still be blocked on stdin while the process exits.
struct Inbox
{
  std::mutex mutex;
  std::vector<std::string> lines;
};
Inbox& GetInbox()
{
  static Inbox* const inbox = new Inbox;
  return *inbox;
}

std::FILE* s_protocol = nullptr;

std::mutex& OutMutex()
{
  static std::mutex* const mutex = new std::mutex;
  return *mutex;
}

bool ParseInt(const char* text, int* out)
{
  if (!text || !*text)
    return false;
  char* end = nullptr;
  const long value = std::strtol(text, &end, 10);
  if (*end != '\0' || value < -100000 || value > 100000)
    return false;
  *out = static_cast<int>(value);
  return true;
}
}  // namespace

std::optional<Rect> ParseRect(const std::string& text, bool clamp_size)
{
  std::string spaced = text;
  for (char& c : spaced)
  {
    if (c == ',')
      c = ' ';
  }
  std::istringstream in(spaced);
  Rect r;
  if (!(in >> r.x >> r.y >> r.w >> r.h))
    return std::nullopt;
  std::string rest;
  if (in >> rest)
    return std::nullopt;
  if (clamp_size)
  {
    r.w = std::max(r.w, 1);
    r.h = std::max(r.h, 1);
  }
  return r;
}

bool TraceEnabled()
{
  const char* const value = std::getenv("ORCA_EMBED_TRACE");
  return value && std::strcmp(value, "1") == 0;
}

void Trace(const Rect& requested, const WindowBounds& actual)
{
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
  NOTICE_LOG_FMT(ROLLBACK, "embed-trace t={} req={},{},{},{} real={},{},{},{} scale={}", ms,
                 requested.x, requested.y, requested.w, requested.h, actual.x, actual.y, actual.w,
                 actual.h, actual.scale);
}

bool TooSmall(const Rect& rect)
{
  return rect.w < MIN_SIDE || rect.h < MIN_SIDE;
}

std::optional<Options> TakeArguments(std::vector<char*>* argv, std::string* error)
{
  Options options;
  bool have_parent = false;
  bool have_rect = false;
  std::vector<char*> kept;
  for (size_t i = 0; i < argv->size(); ++i)
  {
    char* const arg = (*argv)[i];
    if (i == 0 || !arg)
    {
      kept.push_back(arg);
      continue;
    }
    const auto next = [&](size_t n) -> const char* {
      return i + n < argv->size() ? (*argv)[i + n] : nullptr;
    };
    if (std::strcmp(arg, "--embed") == 0)
    {
      options.enabled = true;
    }
    else if (std::strcmp(arg, "--embed-adopted") == 0)
    {
      options.adopted = true;
    }
    else if (std::strcmp(arg, "--parent") == 0)
    {
      const char* value = next(1);
      char* end = nullptr;
      options.parent = value ? std::strtoull(value, &end, 10) : 0;
      if (!value || !*value || *end != '\0' || options.parent == 0)
      {
        *error = "--parent needs a window handle (a decimal number)";
        return std::nullopt;
      }
      have_parent = true;
      ++i;
    }
    else if (std::strcmp(arg, "--rect") == 0)
    {
      have_rect = true;
      // Either four arguments or one "X,Y,W,H".
      Rect r;
      if (ParseInt(next(1), &r.x) && ParseInt(next(2), &r.y) && ParseInt(next(3), &r.w) &&
          ParseInt(next(4), &r.h))
      {
        r.w = std::max(r.w, 1);
        r.h = std::max(r.h, 1);
        options.rect = r;
        i += 4;
      }
      else if (const char* one = next(1); one && ParseRect(one))
      {
        options.rect = *ParseRect(one);
        ++i;
      }
      else
      {
        *error = "--rect needs X Y W H (or X,Y,W,H)";
        return std::nullopt;
      }
    }
    else
    {
      kept.push_back(arg);
    }
  }
  // An explicit --embed always owns the launch, including its parent validation on Windows.
  if (options.enabled && !have_parent)
  {
    *error = "--embed needs --parent";
    return std::nullopt;
  }
#if defined(ORCA_BRAWL_ONLINE) && (defined(_WIN32) || defined(__APPLE__) || defined(__linux__))
  if (!options.enabled && Orca::GetEnv("YOUGAME_EMBED") == "1")
  {
#ifdef _WIN32
    // The native launcher knows the HWND but passes it only to SetParent.
    options.adopted = true;
#else
    // Both CGWindowID and X11 resource IDs are 32-bit. Reject signs, junk and overflow before
    // casting to the platform's ID, so a bad handle cannot select a different window.
    const std::string value = Orca::GetEnv("YOUGAME_EMBED_PARENT");
    std::uint32_t parent = 0;
    const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), parent);
    if (ec != std::errc{} || end != value.data() + value.size() || parent == 0)
    {
      *error = "YOUGAME_EMBED=1 needs a nonzero decimal YOUGAME_EMBED_PARENT";
      return std::nullopt;
    }
    options.parent = parent;
#endif
    options.enabled = true;
    options.from_environment = true;
  }
#endif
  if (options.adopted && !options.enabled)
  {
    *error = "--embed-adopted needs --embed";
    return std::nullopt;
  }
  options.too_small = options.enabled && TooSmall(options.rect);
  // Native launches send their first rect on stdin. Give the renderer a normal-sized surface
  // but keep it hidden, as for a tiny --rect, until the app places it.
  if (options.from_environment && !have_rect)
    options.rect = {0, 0, 640, 480};
  options.rect.w = std::max(options.rect.w, MIN_SIDE);
  options.rect.h = std::max(options.rect.h, MIN_SIDE);
  *argv = std::move(kept);
  return options;
}

void Result::Decide(std::string_view reason)
{
  if (!m_enabled || m_decided)
    return;
  m_decided = true;
  if (reason.empty())
    Orca::BootPhase::Mark(Orca::BootPhase::Phase::Window);
  m_line = reason.empty() ? "orca embed ok" : "orca embed failed " + std::string(reason);
}

std::optional<std::string> Result::TakeLine(bool ready)
{
  if (!ready)
    return std::nullopt;
  return std::exchange(m_line, std::nullopt);
}

std::FILE* ClaimStdout()
{
  std::fflush(stdout);
#ifdef _WIN32
  const int fd = _dup(_fileno(stdout));
  std::FILE* const protocol = fd >= 0 ? _fdopen(fd, "w") : nullptr;
  _dup2(_fileno(stderr), _fileno(stdout));
  SetStdHandle(STD_OUTPUT_HANDLE, GetStdHandle(STD_ERROR_HANDLE));
#else
  const int fd = dup(STDOUT_FILENO);
  std::FILE* const protocol = fd >= 0 ? fdopen(fd, "w") : nullptr;
  dup2(STDERR_FILENO, STDOUT_FILENO);
#endif
  s_protocol = protocol;
  return protocol ? protocol : stdout;
}

void Out(const std::string& line)
{
  std::string one = line;
  for (char& c : one)
  {
    if (c == '\n' || c == '\r')
      c = ' ';
  }
  one += '\n';
  std::lock_guard lock(OutMutex());
  std::FILE* const out = s_protocol ? s_protocol : stdout;
  Orca::Status::WriteProtocol(out, std::move(one));
}

bool PrepareNativeCommand(std::string* line)
{
  // Native pad snapshots are already mapped. The controls profile is for the app's own pages.
  if (line->starts_with("yg-controls "))
    return false;
  constexpr std::string_view prefix = "embed ";
  if (!line->starts_with(prefix))
    return true;
  const std::string_view command = std::string_view(*line).substr(prefix.size());
  const std::string_view verb = command.substr(0, command.find(' '));
  if (verb == "shortcuts")
    return true;  // The shortcuts parser validates the entire prefixed line.
  // Only translate the native window protocol. In particular ignore "scale": frameRectLine
  // already sends the same pixel coordinates as orca.ts, including the title bar offset.
  // "menu on|off": the page's menu over the game (InputCommon/MenuClick.h, cap "menuclick").
  // "queue casual|ranked": the page's queue pick (Orca/UX/PagePick.h, caps "pick-casual",
  // "pick-ranked" in a hosted pool).
  if (verb != "rect" && verb != "view" && verb != "fullscreen" && verb != "focus" &&
      verb != "blur" && verb != "hide" && verb != "show" && verb != "volume" && verb != "quit" &&
      verb != "menu" && verb != "queue")
    return false;
  line->erase(0, prefix.size());
  return true;
}

void PreparePageCommand(std::string* line)
{
  constexpr std::string_view prefix = "embed ";
  const std::string_view text(*line);
  if (!text.starts_with(prefix))
    return;
  const std::string_view command = text.substr(prefix.size());
  const std::string_view verb = command.substr(0, command.find(' '));
  if (verb == "menu" || verb == "queue" || verb == "room" || verb == "priority")
    line->erase(0, prefix.size());
}

bool PrepareLine(std::string* line, bool from_environment)
{
  PreparePageCommand(line);
  return !from_environment || PrepareNativeCommand(line);
}

namespace
{
using PriorityResult = ProcessPriority::Result;
#ifdef _WIN32
constexpr int NORMAL = NORMAL_PRIORITY_CLASS;
constexpr int ABOVE = ABOVE_NORMAL_PRIORITY_CLASS;

std::optional<int> ReadPriority()
{
  const DWORD value = GetPriorityClass(GetCurrentProcess());
  if (!value)
    return std::nullopt;
  return static_cast<int>(value);
}

PriorityResult SetPriority(int value)
{
  if (SetPriorityClass(GetCurrentProcess(), value))
    return PriorityResult::Ok;
  const DWORD error = GetLastError();
  return error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD ?
             PriorityResult::NotPermitted :
             PriorityResult::Failed;
}

const char* PriorityName(int value)
{
  switch (value)
  {
  case BELOW_NORMAL_PRIORITY_CLASS:
    return "below";
  case NORMAL_PRIORITY_CLASS:
    return "normal";
  case ABOVE_NORMAL_PRIORITY_CLASS:
    return "above";
  case HIGH_PRIORITY_CLASS:
    return "high";
  case IDLE_PRIORITY_CLASS:
    return "idle";
  case REALTIME_PRIORITY_CLASS:
    return "realtime";
  default:
    return "other";
  }
}
#else
constexpr int NORMAL = 0;
constexpr int ABOVE = -5;

std::optional<int> ReadPriority(int tid = 0)
{
  errno = 0;
  const int value = getpriority(PRIO_PROCESS, tid);
  if (value == -1 && errno != 0)
    return std::nullopt;
  return value;
}

PriorityResult SetPriority(int value)
{
#ifdef __linux__
  // PRIO_PROCESS takes a TID on Linux. Later threads inherit their creator's nice value.
  std::vector<int> tids;
  std::error_code error;
  for (std::filesystem::directory_iterator it("/proc/self/task", error), end;
       !error && it != end; it.increment(error))
  {
    const auto name = it->path().filename().string();
    int tid;
    const auto [ptr, ec] = std::from_chars(name.data(), name.data() + name.size(), tid);
    if (ec != std::errc{} || ptr != name.data() + name.size() || tid <= 0)
      return PriorityResult::Partial;
    tids.push_back(tid);
  }
  if (error)
    return PriorityResult::Partial;
  return ProcessPriority::SetThreads(tids, value, ReadPriority, [](int tid, int nice) {
    return setpriority(PRIO_PROCESS, tid, nice) == 0;
  });
#else
  // On Darwin PRIO_PROCESS with who = 0 targets the current process.
  if (setpriority(PRIO_PROCESS, 0, value) == 0)
    return PriorityResult::Ok;
  return errno == EPERM || errno == EACCES ? PriorityResult::NotPermitted : PriorityResult::Failed;
#endif
}

const char* PriorityName(int value)
{
  return value > 0 ? "below" : value < 0 ? "above" : "normal";
}
#endif
}  // namespace

ProcessPriority::Result ProcessPriority::SetThreads(
    const std::vector<int>& tids, int target, const std::function<std::optional<int>(int)>& read,
    const std::function<bool(int, int)>& write)
{
  if (tids.empty())
    return Result::Partial;

  std::vector<std::pair<int, int>> changes;
  for (const int tid : tids)
  {
    const auto previous = read(tid);
    if (!previous)
      return Result::Partial;
    if (*previous != target)
      changes.emplace_back(tid, *previous);
  }

  for (auto it = changes.begin(); it != changes.end(); ++it)
  {
    if (write(it->first, target))
      continue;
    // Try every rollback even if a thread exited or the OS denies a priority increase.
    while (it != changes.begin())
    {
      --it;
      write(it->first, it->second);
    }
    return Result::Partial;
  }
  return Result::Ok;
}

const ProcessPriority& Priority()
{
#ifdef _WIN32
  // A job object can constrain the effective class even after SetPriorityClass succeeds.
  static const ProcessPriority priority{ReadPriority(), SetPriority, ReadPriority};
#else
  static const ProcessPriority priority{ReadPriority(), SetPriority};
#endif
  return priority;
}

std::string ProcessPriority::Command(std::istream& args) const
{
  std::string word, extra;
  if (!(args >> word) || (args >> extra) ||
      (word != "normal" && word != "above" && word != "restore"))
    return "orca priority refused bad-argument";
  if (!launch)
    return "orca priority refused launch-unavailable";

  const int target = word == "restore" ? *launch : word == "above" ? ABOVE : NORMAL;
  const Result result = set(target);
  if (result == Result::NotPermitted)
    return "orca priority refused not-permitted";
  if (result == Result::Partial)
    return "orca priority refused partial";
  if (result != Result::Ok)
    return "orca priority refused set-failed";
  const auto actual = read_back ? read_back() : std::optional<int>(target);
  if (actual != target)
    return "orca priority refused not-applied";
  if (word == "restore")
    return std::string("orca priority restored ") + PriorityName(*actual);
  return "orca priority " + word;
}

bool QueueCommand(std::string_view rest)
{
  std::istringstream in{std::string(rest)};
  std::string what, value;
  in >> what >> value;
  int rating = 0;
  const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), rating);
  if (const auto pick = Orca::UX::PagePick::ParseWord(what); pick && value.empty())
  {
    Orca::UX::PagePick::Request(*pick);
    return true;
  }
  if (what == "rating" && value == "-")
  {
    Orca::UX::QueueApp::SetOwnRating(-1);
    return true;
  }
  if (what == "rating" && error == std::errc{} && end == value.data() + value.size() &&
      rating >= 0 && rating <= 0xFFFE)
  {
    Orca::UX::QueueApp::SetOwnRating(rating);
    // After a set, this is the new rating; the end-of-set panel counts up to it (UX/SetEnd.h).
    Orca::UX::SetEnd::Current().QueueRating(rating, Orca::UX::SetEnd::NowMs());
    return true;
  }
  return false;
}

bool MenuClickAvailable(const Options& options)
{
  return options.enabled && (options.from_environment || options.adopted);
}

TestLine ParseTestLine(std::string_view line, bool test_mark)
{
  if (!test_mark)
    return {TestLine::Kind::Refused};
  std::istringstream in{std::string(line)};
  std::string test, what;
  in >> test >> what;
  std::string rest;
  std::getline(in, rest);
  if (test != "test")
    return {};
  if (what == "click")
  {
    if (const auto click = InputCommon::MenuClick::ParseTestClick(rest))
      return {TestLine::Kind::Click, *click};
    return {};
  }
  std::istringstream words(rest);
  std::string key, more;
  if (what == "key" && (words >> key) && key == "escape" && !(words >> more))
    return {TestLine::Kind::KeyEscape};
  return {};
}

// The frame loop could see a press and release in one wait as just the release. Update the
// controller cache as each line arrives on stdin.
bool TakePadsLine(std::string_view line, bool from_environment, Orca::UX::AppPadOrder& pad_order)
{
  if (!line.starts_with("yg-pads "))
    return false;

  // The first snapshot can arrive in the same read as "caps", before the host processes it.
  // Offered() allows that snapshot but excludes sessions and hosted pools owned by YouGameMatch.
  if (!from_environment && !Orca::UX::LocalPorts::Offered())
    return false;
  if (from_environment && !Orca::Bridge::Enabled())
    return true;

  auto pads = Orca::UX::ParsePadsLine(line);
  if (pads && from_environment)
    pad_order.Arrange(&*pads);
  Orca::UX::AcceptAppPads(std::move(pads));
  return true;
}

void StartReading(bool from_environment)
{
  Orca::Status::SetProcessPriorityAvailable(true);
  // Read the raw file descriptor, not stdin: a thread blocked in a FILE read holds that FILE's
  // lock, and fflush(nullptr) at shutdown or exit would then hang forever.
  std::thread([from_environment] {
    // 64 KB reads: a controller snapshot on the stdio bridge is a few KB, and many can queue up.
    // A brokered connection's event may be longer (a room's whole welcome), up to MAX_NET_LINE.
    Orca::Bridge::LineSplitter splitter(Orca::Bridge::MAX_LINE, Orca::Bridge::NET_PUSH_PREFIX,
                                        Orca::Bridge::MAX_NET_LINE);
    // Never freed, like the inbox: this thread may still be blocked on stdin when the process
    // exits.
    auto* const buffer = new char[64 * 1024];
    u64 dropped = 0;
    bool draining = false;
    Orca::UX::AppPadOrder pad_order;
    while (true)
    {
#ifdef _WIN32
      const int got = _read(0, buffer, 64 * 1024);
#else
      const ssize_t got = read(STDIN_FILENO, buffer, 64 * 1024);
      if (got < 0 && errno == EINTR)
        continue;
#endif
      if (got <= 0)
        break;
      // Bridge lines are handled here, on this thread; the commands wait for the frame loop.
      std::vector<std::string> fed =
          splitter.Feed(std::string_view(buffer, static_cast<size_t>(got)));
      // What the app forwards from its keyboard (UX/TextEntry.h AppLine) goes to the screen from
      // here, before any line is moved, and no copy of it stays: the read buffer and each such
      // line are wiped where they are (LineSplitter leaves no copy of its own).
      Orca::UX::TextEntry::WipeBytes(buffer, static_cast<size_t>(got));
      std::vector<std::string> others;
      for (std::string& line : fed)
      {
        if (draining)
        {
          if (line.starts_with(Orca::Bridge::PREFIX))
            others.push_back(std::move(line));
          else
            Orca::UX::TextEntry::WipeBytes(line.data(), line.capacity());
        }
        else if (Orca::UX::TextEntry::AppLine(line))
          Orca::UX::TextEntry::WipeBytes(line.data(), line.capacity());
        else if (!TakePadsLine(line, from_environment, pad_order))
        {
          if (from_environment)
            pad_order.ReadControls(line);
          others.push_back(std::move(line));
        }
      }
      std::vector<std::string> lines = Orca::Bridge::Route(std::move(others), draining);
      if (splitter.Dropped() != dropped)
      {
        dropped = splitter.Dropped();
        std::fprintf(stderr, "Orca: dropped a line over %zu bytes from the app (%llu so far)\n",
                     Orca::Bridge::MAX_LINE, static_cast<unsigned long long>(dropped));
      }
      if (lines.empty())
        continue;
      bool quit = false;
      Inbox& inbox = GetInbox();
      {
        std::lock_guard lock(inbox.mutex);
        for (std::string& line : lines)
        {
          if (!PrepareLine(&line, from_environment))
            continue;
          if (line == "quit")
          {
            // Cancel capture immediately, even inside AppKit's event wait. Leave the
            // actual stop on the host thread and preserve command order.
            Orca::Status::Stopping();
            quit = true;
          }
          inbox.lines.push_back(std::move(line));
        }
      }
      if (quit)
      {
        // The CPU still owns the session. The room relay needs stdout for LEAVE and stdin
        // for netSend replies. This detached reader never holds up shutdown.
        draining = Orca::Bridge::BeginQuit();
        if (!draining)
          return;
      }
    }
    // The app may close its input immediately after quit. Leave stdout available for LEAVE.
    if (draining)
      return;
    // The app closed the pipe or died, so there is nobody left to show the game to, nor a menu of
    // its own over the game: clicks are the game's again at once, not after the frame loop's quit.
    Orca::Status::Stopping();
    InputCommon::MenuClick::SetOpen(false);
    Orca::Bridge::Close();
    Inbox& inbox = GetInbox();
    std::lock_guard lock(inbox.mutex);
    inbox.lines.emplace_back("quit");
  }).detach();
}

std::vector<std::string> TakeCommands()
{
  Inbox& inbox = GetInbox();
  std::vector<std::string> lines;
  std::lock_guard lock(inbox.mutex);
  lines.swap(inbox.lines);
  return lines;
}
}  // namespace Embed
