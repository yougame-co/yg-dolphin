// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Status.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

#include <fmt/format.h>

#include "Core/Omc/PeerWait.h"
#include "Core/Omc/YouGameMatch.h"
#include "Core/Orca/Activity.h"
#include "Core/Orca/BootMemory.h"
#include "Core/Orca/Branding.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/Bundle.h"
#include "Core/Orca/Mod.h"
#include "Core/Orca/Music.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/UX/LocalPorts.h"
#include "Core/Orca/UX/PagePick.h"
#include "Core/Orca/UX/UX.h"
#include "Core/Rollback/ReplayStream.h"

namespace Orca::Status
{
namespace
{
std::mutex s_mutex;
std::string s_state;
std::atomic<int> s_join_percent{-1};
bool s_errored = false;
std::atomic<bool> s_started{false};
std::atomic<bool> s_online_withdrawn{false};
std::atomic<bool> s_stopping{false};
std::atomic<bool> s_shortcuts_available{false};
std::atomic<bool> s_menuclick_available{false};
std::atomic<bool> s_process_priority_available{false};
std::FILE* s_out = nullptr;
// Capability readers run on the room/controller threads. Never keep this lock during output.
std::mutex s_caps_mutex;
std::set<std::string, std::less<>> s_app_caps;
// The last `orca caps` list printed (nullopt: none yet), under s_mutex.
std::optional<std::string> s_printed_caps;
// The app's last `caps` line, and the offer s_app_caps was last agreed against (under s_mutex).
std::string s_app_list;
std::string s_offer_seen;

// Both lists' names (under s_mutex).
std::set<std::string, std::less<>> Agreed(std::string_view offered, std::string_view app)
{
  std::set<std::string, std::less<>> ours;
  std::istringstream mine{std::string(offered)};
  for (std::string name; mine >> name;)
    ours.insert(name);
  std::set<std::string, std::less<>> both;
  std::istringstream theirs{std::string(app)};
  for (std::string name; theirs >> name;)
  {
    if (ours.count(name))
      both.insert(name);
  }
  return both;
}

// Called under s_mutex to preserve agreement ordering; publish without holding the capability
// lock across Print, whose stream can wait for the desktop app to drain its pipe.
void AgreeCaps(std::string_view offered, std::string_view app)
{
  auto agreed = Agreed(offered, app);
  std::lock_guard lock(s_caps_mutex);
  s_app_caps = std::move(agreed);
}

// When CapsSettled was first asked (host clock: when "ready" waits, never what the game computes).
std::optional<std::chrono::steady_clock::time_point> s_settle_asked;
void (*s_error_listener)(std::string_view, std::string_view) = nullptr;
void (*s_first_frame_listener)() = nullptr;

void Write(std::FILE* out, const std::string& line)
{
  const int wrote = std::fputs(line.c_str(), out);
  const int flushed = std::fflush(out);
  if (Omc::PeerWait::On() && line.starts_with("yg "))
    Omc::PeerWait::NoteRelay(wrote < 0 || flushed ? "stdio_error" : "stdio_flush", line, true);
}

struct ProtocolWriter
{
  std::mutex mutex;
  std::condition_variable ready, drained;
  std::deque<std::pair<std::FILE*, std::string>> queue;
  std::optional<std::chrono::steady_clock::time_point> deadline;
  size_t bytes = 0;

  void Run()
  {
    std::unique_lock lock(mutex);
    for (;;)
    {
      ready.wait(lock, [this] { return !queue.empty(); });
      auto [out, line] = std::move(queue.front());
      queue.pop_front();
      lock.unlock();
      Write(out, line);
      lock.lock();
      bytes -= line.size();
      if (!bytes)
        drained.notify_all();
    }
  }
};

// As with the SDK reader, a blocked pipe must never require a join at process exit.
std::atomic<ProtocolWriter*> s_writer{nullptr};

void Print(std::string line)
{
  WriteProtocol(s_out ? s_out : stdout, std::move(line));
}

// Whether this run prints the caps and plain status lines (Line): a session, or the offline
// embedded run with no session that offers "localports" (UX/LocalPorts.h).
bool Speaks()
{
  return SessionActive() || UX::LocalPorts::Offered();
}

void PrintState(std::string_view state, bool repeat = true, std::string_view fields = {})
{
  if (state == "playing" || state == "left" || state == "left lobby" || state == "joining 0")
    EndJoinProgress();
  if (!repeat && s_state == state)
    return;
  s_state = state;
  Print(fmt::format("orca state {}{}\n", state, fields));
}

// One line per status: a sentence can't break the protocol.
std::string OneLine(std::string_view text)
{
  std::string out(text);
  for (char& c : out)
  {
    if (c == '\n' || c == '\r')
      c = ' ';
  }
  return out;
}
}  // namespace

void StartAsyncOutput()
{
  static auto* const writer = new ProtocolWriter;
  if (!s_writer.exchange(writer))
    std::thread([] { writer->Run(); }).detach();
}

void WriteProtocol(std::FILE* out, std::string line)
{
  auto* writer = s_writer.load();
  if (!writer)
    return Write(out, line);

  std::lock_guard lock(writer->mutex);
  // Bound the backlog even if the app keeps its pipe open and never reads again.
  if (line.empty() || writer->bytes + line.size() > 1024 * 1024)
    return;
  writer->bytes += line.size();
  writer->queue.emplace_back(out, std::move(line));
  writer->ready.notify_one();
}

bool DrainOutput(std::chrono::steady_clock::time_point deadline)
{
  auto* writer = s_writer.load();
  if (!writer)
    return true;
  std::unique_lock lock(writer->mutex);
  writer->deadline = deadline;
  return writer->drained.wait_until(lock, deadline, [writer] { return !writer->bytes; });
}

bool FinishOutput()
{
  auto* writer = s_writer.load();
  if (!writer)
    return true;
  std::unique_lock lock(writer->mutex);
  const auto deadline = writer->deadline.value_or(std::chrono::steady_clock::now() +
                                                  std::chrono::milliseconds(150));
  return writer->drained.wait_until(lock, deadline, [writer] { return !writer->bytes; });
}

void State(std::string_view state)
{
  if (!SessionActive())
    return;
  std::lock_guard lock(s_mutex);
  PrintState(state, false);
}

void Event(std::string_view state)
{
  if (!SessionActive())
    return;
  std::lock_guard lock(s_mutex);
  PrintState(state);
}

void Plug(int seat, std::string_view player_id, std::string_view state)
{
  if (!SessionActive())
    return;
  std::string fields = fmt::format(" port={}", seat + 1);
  constexpr std::string_view allowed =
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
  if (!player_id.empty() && player_id.size() <= 64 &&
      player_id.find_first_not_of(allowed) == std::string_view::npos)
    fields += fmt::format(" playerId={}", player_id);
  std::lock_guard lock(s_mutex);
  Print(fmt::format("orca plug{}\n", fields));
  if (!state.empty())
    PrintState(state, true, fields);
}

void PublishJoinProgress(int percent)
{
  s_join_percent.store(percent, std::memory_order_relaxed);
}

void EndJoinProgress()
{
  s_join_percent.store(-1, std::memory_order_relaxed);
}

void PumpJoinProgress(std::chrono::steady_clock::time_point now)
{
  // Only the window thread polls this timer. Don't take the output lock on every pass.
  static std::optional<Bridge::Heartbeat> heartbeat;
  if (s_join_percent.load(std::memory_order_relaxed) < 0)
  {
    heartbeat.reset();
    return;
  }
  // The download just reported its last percentage. Start the next second at load.
  if (!heartbeat)
  {
    heartbeat.emplace().Due(now);
    return;
  }
  if (!heartbeat->Due(now) || !SessionActive())
    return;
  // Recheck under the same lock as State and Event. Never print after "playing" or "left".
  std::lock_guard lock(s_mutex);
  const int percent = s_join_percent.load(std::memory_order_relaxed);
  if (percent >= 0 && !IsStopping())
    PrintState(fmt::format("joining {}", percent));
}

void Menu(std::string_view event)
{
  if (!SessionActive())
    return;
  std::lock_guard lock(s_mutex);
  Print(fmt::format("orca menu {}\n", OneLine(event)));
}

void Result(std::string_view json)
{
  if (!SessionActive() || !Cap(RESULTS_CAP))
    return;
  std::string line = fmt::format("orca result {}", HarnessReport(OneLine(json)));
  // The app forwards at most 300 characters of a line.
  if (line.size() > 300)
    return;
  std::lock_guard lock(s_mutex);
  Print(line + "\n");
}

void Line(std::string_view line)
{
  if (!Speaks())
    return;
  std::lock_guard lock(s_mutex);
  Print(OneLine(line) + "\n");
}

void WarnMmuInvalid(unsigned int pc, unsigned int address, bool write)
{
  std::lock_guard lock(s_mutex);
  Print(fmt::format("orca warn mmu_invalid {} pc=0x{:08x} addr=0x{:08x}\n",
                    write ? "write" : "read", pc, address));
}

void Report(std::string_view code, std::string_view sentence)
{
  bool app_reports;
  {
    std::lock_guard lock(s_mutex);
    // The app's protocol support survives withdrawal of this boot's online features.
    app_reports = Agreed("join", s_app_list).contains("join");
  }
  if (!app_reports)
  {
    Error(code, sentence);
    return;
  }
  BootMemory::LogMemory();
  if (!SessionActive())
    return;
  std::lock_guard lock(s_mutex);
  Print(fmt::format("orca error {} {}\n", code, OneLine(BrandWords(sentence))));
}

void SetProcessPriorityAvailable(bool available)
{
  s_process_priority_available = available;
}

std::string OfferedCaps()
{
  const bool priority = s_process_priority_available;
  if (priority && !Speaks())
    return "process-priority";
  // An offline embedded run with no session ("Play on my copy", UX/LocalPorts.h): none of a
  // session's features, only what this run has. Newest last.
  if (!SessionActive() && UX::LocalPorts::Offered())
  {
    std::string caps;
#ifdef HAVE_BROADCAST_SINK
    caps += " broadcast";
#endif
    if (s_shortcuts_available)
      caps += fmt::format(" {}", SHORTCUTS_CAP);
    if (s_menuclick_available)
      caps += fmt::format(" {}", MENUCLICK_CAP);
    caps += fmt::format(" {}", LOCALPORTS_CAP);
#ifdef HAVE_BROADCAST_SINK
    caps += fmt::format(" {}", BROADCAST_OPTS_CAP);
#endif
    if (priority)
      caps += " process-priority";
    return caps.substr(1);
  }
  // The app observes the native search. It must never start a second queue or issue host.
  const bool pool = Omc::YouGame::HostedPool();
  std::string caps;
  std::istringstream base{CAPS};
  for (std::string cap; base >> cap;)
  {
    if (pool && (cap == "host" || cap == "direct" || cap == "pause"))
      continue;
    if ((s_online_withdrawn || Rollback::ReplayStream::ProductMode() || Mod::LocalPackRequested()) &&
        (cap == "join" || cap == "host" || cap == "direct"))
      continue;
    if (!caps.empty())
      caps += ' ';
    caps += cap;
  }
  if (pool && !s_online_withdrawn)
    caps += " omc-pool";
  if (Music::Supported())
    caps += fmt::format(" {}", MUSIC_CAP);
  // PICK_CAPS went out with "locks" (a profile with the app's queue): never offered twice.
  bool picks = false;
  // Mod mode (Core/Orca/Mod.h): besides the music switch above (host-only, the same rule in both
  // modes), what mod.json offers and its builtin carries, only once the builtin's guard words have
  // held and never after they failed (Mod::Offers). The pick caps go with "locks", as for a legacy
  // ruleset profile.
  if (!pool && Mod::ActiveMod())
  {
    for (const char* cap : {RESULTS_CAP, LOCKS_CAP, QUEUE2_CAP})
    {
      if (Mod::Offers(cap))
        caps += fmt::format(" {}", cap);
    }
    if (Mod::Offers(LOCKS_CAP))
    {
      caps += fmt::format(" {}", PICK_CAPS);
      picks = true;
    }
  }
  else if (!pool)
  {
    // What the game module says (Engine/Module.h): results where it reads them while its addresses
    // hold, the locks with a ruleset.
    Orca::Engine::Module& game = UX::Game();
    if (game.Active() && game.Describe().results)
      caps += fmt::format(" {}", RESULTS_CAP);
    if (game.ProfileRuleset() != Orca::Engine::Ruleset::None)
    {
      caps += fmt::format(" {} {} {}", LOCKS_CAP, QUEUE2_CAP, PICK_CAPS);
      picks = true;
    }
  }
  // Engine caps, like "music": every profile, legacy or mod, whatever its builtin or guards. Last,
  // so an app that reads fewer words drops them before any other.
  caps += fmt::format(" {} {}", TALK_CAP, RUMBLE_CAP);
  if (Rollback::ReplayStream::ProductMode())
  {
    caps += fmt::format(" {}", REPLAY_CAP);
#ifdef HAVE_BROADCAST_SINK
    caps += " broadcast";
#endif
  }
  caps += fmt::format(" {} {}", RECORD_CAP, HOSTUI_CAP);
  // Append-only: old desktop builds read at most 24 words.
  if (!pool && SessionActive() && GetEnv("ORCA_COSEATS") != "0")
    caps += " coseats";
  // Casual queue doubles also works with one seat per computer, without co-seats.
  if (!pool && SessionActive())
    caps += " qdoubles rdoubles";
  if (s_shortcuts_available)
    caps += fmt::format(" {}", SHORTCUTS_CAP);
  // Last: the page may take plain Escape to leave full screen (Status.h ESCFREE_CAP).
  if (SessionActive())
    caps += fmt::format(" {}", ESCFREE_CAP);
#ifdef HAVE_BROADCAST_SINK
  // Live sessions: after escfree so every older word keeps its place (Status.h).
  if (SessionActive() && !Rollback::ReplayStream::ProductMode())
    caps += " broadcast";
#endif
  // The newest word, last (Status.h MENUCLICK_CAP).
  if (s_menuclick_available)
    caps += fmt::format(" {}", MENUCLICK_CAP);
  // Then a hosted pool's queue picks, each only for a queue this run has (Status.h PICK_CAPS,
  // UX/PagePick.h): the page may send `embed queue casual|ranked`.
  if (!picks && !s_online_withdrawn)
    caps += UX::PagePick::OfferedCaps();
#ifdef HAVE_BROADCAST_SINK
  // The newest word: the live feed's size and cadence (Status.h BROADCAST_OPTS_CAP).
  if (SessionActive() && !Rollback::ReplayStream::ProductMode())
    caps += fmt::format(" {}", BROADCAST_OPTS_CAP);
#endif
  // Append only. Older desktops read a fixed number of capability words.
  if (pool && !s_online_withdrawn && Omc::YouGame::CanSwitchRooms())
    caps += " room-switch";
  if (priority)
    caps += " process-priority";
  return caps;
}

void SetShortcutsAvailable(bool available)
{
  s_shortcuts_available = available;
}

void SetMenuClickAvailable(bool available)
{
  s_menuclick_available = available;
}

void PrintCaps()
{
  if (!s_process_priority_available && !Speaks())
    return;
  const std::string caps = OfferedCaps();
  std::lock_guard lock(s_mutex);
  s_printed_caps = caps;
  Print(fmt::format("orca caps {}\n", caps));
}

bool CapsSettled()
{
  if (!SessionActive() || Mod::GuardsDecided())
    return true;
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(s_mutex);
  if (!s_settle_asked)
    s_settle_asked = now;
  return now - *s_settle_asked >= CAPS_SETTLE_LIMIT;
}

void UpdateCaps()
{
  // Legacy profiles offer the same caps for the whole run: nothing to follow.
  if (!SessionActive() || (!Mod::ActiveMod() && !s_online_withdrawn))
    return;
  const std::string caps = OfferedCaps();
  std::lock_guard lock(s_mutex);
  if (s_offer_seen == caps)
    return;
  s_offer_seen = caps;
  // What is on follows the offer at once (a withdrawn cap off, a cap the app already listed on),
  // before any new answer from the app.
  AgreeCaps(caps, s_app_list);
  if (s_printed_caps && *s_printed_caps != caps)
  {
    s_printed_caps = caps;
    Print(fmt::format("orca caps {}\n", caps));
  }
}

void WithdrawOnline()
{
  s_online_withdrawn = true;
  UpdateCaps();
}

void ResetOnline()
{
  s_online_withdrawn = false;
  const std::string caps = OfferedCaps();
  std::lock_guard lock(s_mutex);
  // Legacy profiles do not pass through UpdateCaps after a reboot. Restore the agreement here
  // against the app's existing list, without waiting for another caps command.
  AgreeCaps(caps, s_app_list);
  s_offer_seen.clear();
}

void SetAppCaps(std::string_view list)
{
  const std::string offered = OfferedCaps();
  std::lock_guard lock(s_mutex);
  s_app_list = std::string(list);
  AgreeCaps(offered, list);
}

bool Cap(std::string_view name)
{
  std::lock_guard lock(s_caps_mutex);
  return s_app_caps.find(name) != s_app_caps.end();
}

void Stats(std::string_view json)
{
  if (!SessionActive() || !Cap("stats"))
    return;
  std::lock_guard lock(s_mutex);
  Print(fmt::format("orca stats {}\n", OneLine(json)));
}

void Shaders(std::size_t compiled, std::size_t total)
{
  if (!SessionActive())
    return;
  std::lock_guard lock(s_mutex);
  Print(fmt::format("orca shaders {} {}\n", compiled, total));
}

void Error(std::string_view code, std::string_view sentence)
{
  BootMemory::LogMemory();
  if (!Speaks())
    return;
  std::lock_guard lock(s_mutex);
  if (s_errored)
    return;
  EndJoinProgress();
  s_errored = true;
  const std::string branded = OneLine(BrandWords(sentence));
  Print(fmt::format("orca error {} {}\n", code, branded));
  if (s_error_listener)
    s_error_listener(code, branded);
}

void SetOutput(std::FILE* out)
{
  std::lock_guard lock(s_mutex);
  // Test desktops can rotate their capture file. Finish all references before they close it.
  if (auto* writer = s_writer.load())
  {
    std::unique_lock output_lock(writer->mutex);
    writer->drained.wait(output_lock, [writer] { return !writer->bytes; });
  }
  s_out = out;
}

void SetErrorListener(void (*listener)(std::string_view code, std::string_view sentence))
{
  std::lock_guard lock(s_mutex);
  s_error_listener = listener;
}

int ExitCode()
{
  std::lock_guard lock(s_mutex);
  return s_errored ? 1 : 0;
}

void GameStarted()
{
  if (s_started.load(std::memory_order_relaxed) ||
      s_started.exchange(true, std::memory_order_relaxed))
  {
    return;
  }
  if (s_first_frame_listener)
    s_first_frame_listener();
}

void SetFirstFrameListener(void (*listener)())
{
  s_first_frame_listener = listener;
}

void Stopping()
{
  EndJoinProgress();
  s_stopping.store(true, std::memory_order_relaxed);
}

bool IsStopping()
{
  return s_stopping.load(std::memory_order_relaxed);
}

void ClearStoppingForTests()
{
  s_stopping.store(false, std::memory_order_relaxed);
}

int Finish()
{
  if (!SessionActive())
    return UX::LocalPorts::Offered() ? ExitCode() : 0;
  // The activity lines' last one, if the game ran and nothing printed it yet.
  Activity::Finish();
  bool stuck;
  {
    std::lock_guard lock(s_mutex);
    stuck = !s_errored && !s_started.load(std::memory_order_relaxed) &&
            !s_stopping.load(std::memory_order_relaxed);
  }
  if (stuck)
    Error("boot", "YG Dolphin couldn't start the game");
  State("ended");
  return ExitCode();
}
}  // namespace Orca::Status
