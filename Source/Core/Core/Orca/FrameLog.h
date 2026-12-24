// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

// Test only: a per-present timing log for latency and display tests. See ORCA.md, "Frame timing
// log".
//
// ORCA_TEST_FRAMELOG=<path>, read only with the test mark (ORCA_TEST_COMMANDS=1 in a session, as
// ORCA_TEST_PERF), writes one CSV line per present call, every picture Orca hands the window
// system whether a match runs or not (the menus at boot have none), and one line for each forward
// frame (Orca/Perf.h: a match frame that ran for the first time in real time, not a rollback
// re-run) in which nothing was presented:
//   present     Orca's number for the present call; empty on a forward frame's line with none
//   pic         f a back buffer with an emulated picture, r a back buffer without a new one (a
//               redraw, UI only), n no back buffer (no drawable came: nothing reached the window
//               system); empty with no present
//   frame       the match frame that was running when it was presented (the one that ended at the
//               next forward boundary); empty outside a match, before its first boundary, or when
//               the line was written before that boundary came
//   x           1 when Perf leaves that frame out of the speed numbers (catch-up, replay, unseen)
//   src         where the lead seat's pad for that frame came from: d Dolphin's own (keyboard,
//               GameCube adapter, SDL), a the app's input stream, s a test script; empty with no
//               poll
//   poll        when Orca read that pad (after the controller interface's poll)
//   present     (present_t, present_ms) when the present call was made
//   display     when the window system says the picture reached the screen, where it tells:
//               D3D11/D3D12 from DXGI frame statistics, Metal from presentedTime; empty elsewhere
//               (OpenGL, Vulkan) and when it never said
//   dq          x display read exactly; e estimated from the refresh count (DXGI); d never shown
//               (Metal's presentedTime 0)
//   mode        DXGI's composition mode for that present (composed, overlay, none, failure)
//   end         that frame's end (its forward boundary)
// and one line per relayed match packet, a room relay frame ({"t":"omc",...}, OMC0's and OMC1's)
// that Orca hands to ygnet or ygnet hands to Orca (Omc/YouGameMatch.cpp: Finder::SendRelayFrame,
// the room connection's on_message), its present and frame columns empty:
//   relay       relay_send or relay_recv; empty on the lines above
//   relay       (relay_t, relay_ms) when: just before ygnet_send_n, or as on_message begins
//   bytes       the frame's length
//   key         its payload's name on both ends, to pair a send with the other seats' receives:
//               FNV-1a of its "d" value with JSON escapes left out, 8 hex digits; empty without one
// The relay lines are written as they come, after the present lines the same write gives, which
// can be held for a display time: in order by time only within each kind.
// Every time comes twice: <name>_t, the raw high-resolution clock (QPC on Windows,
// mach_absolute_time on macOS, CLOCK_MONOTONIC ns elsewhere; the header gives ticks per second),
// and <name>_ms, Unix epoch milliseconds. Unknown values are empty.
//
// Once a second the log (and the file, as a # line) also says
//   omc present diagnostic: presented N frames, screen-confirmed M in the last 1 s, window
//   visible=<bool> occluded=<bool>
// N the present calls that handed a back buffer to the window system, M the presents the window
// system confirmed on screen (a display time above), and the window as the platform last said:
// macOS from the NSWindow (isVisible, and occlusionState without NSWindowOcclusionStateVisible),
// Windows its visibility (occlusion unknown); ? where unknown (headless, and before the first
// report).
//
// Off, each hook is one relaxed load of a bool and a branch. On, hooks push a small event into a
// fixed lock-free ring; a writer thread joins and writes them, so no emulation or video thread
// touches the disk. Observation only: nothing here reaches emulation, the replay, the netcode, the
// input or the checksums.
namespace Orca::FrameLog
{
extern std::atomic<bool> g_on;
inline bool On()
{
  return g_on.load(std::memory_order_relaxed);
}

// The raw high-resolution clock, and its rate.
u64 Ticks();
u64 TicksPerSecond();
// A host time in seconds (CACurrentMediaTime's base, which Metal's presentedTime uses) in ticks.
u64 TicksFromHostSeconds(double seconds);

enum class Mode : u8
{
  Unknown,
  Composed,
  Overlay,
  None,
  Failure,
};
const char* ModeName(Mode mode);

enum class Kind : u8
{
  Boundary,   // a forward frame ended: frame, flag 1 excluded, ticks
  Poll,       // the lead seat's pad was read: flag the source ('d', 'a', 's'), ticks
  Present,    // a present call: id Orca's present number, flag PRESENT_* bits, ticks
  PresentId,  // the backend's own number for the last present (DXGI's present count): id
  Displayed,  // id the present, ticks the display time (0: never shown), a/b DXGI's
              // PresentRefreshCount/SyncRefreshCount (equal: exact), flag the mode, plus
              // BACKEND_KEY when id is the backend's number rather than Orca's
  Relay,      // a relayed match packet: flag RELAY_SEND or RELAY_RECV, ticks, id its frame's
              // length, a its key (RelayKey)
};
constexpr u8 BACKEND_KEY = 0x80;
constexpr u8 RELAY_SEND = 1;
constexpr u8 RELAY_RECV = 2;
// Present flags: a back buffer was bound (something went to the window system), and it showed an
// emulated picture.
constexpr u8 PRESENT_BOUND = 0x01;
constexpr u8 PRESENT_PICTURE = 0x02;

struct Event
{
  Kind kind = Kind::Boundary;
  u8 flag = 0;
  s64 frame = 0;
  u64 ticks = 0;
  u64 id = 0;
  u64 a = 0;
  u64 b = 0;
};

// A bounded multi-producer, single-consumer ring (Vyukov's): Push never blocks or allocates and
// fails when full.
template <std::size_t N, typename T = Event>
class Ring
{
  static_assert(N >= 2 && (N & (N - 1)) == 0, "a power of two");

public:
  Ring()
  {
    for (std::size_t i = 0; i < N; ++i)
      m_slots[i].seq.store(i, std::memory_order_relaxed);
  }
  bool Push(T event)
  {
    u64 pos = m_head.load(std::memory_order_relaxed);
    for (;;)
    {
      Slot& slot = m_slots[pos & (N - 1)];
      const u64 seq = slot.seq.load(std::memory_order_acquire);
      const s64 diff = static_cast<s64>(seq) - static_cast<s64>(pos);
      if (diff == 0)
      {
        if (m_head.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
        {
          slot.event = std::move(event);
          slot.seq.store(pos + 1, std::memory_order_release);
          return true;
        }
      }
      else if (diff < 0)
      {
        return false;
      }
      else
      {
        pos = m_head.load(std::memory_order_relaxed);
      }
    }
  }
  // The consumer only.
  std::optional<T> Pop()
  {
    Slot& slot = m_slots[m_tail & (N - 1)];
    if (slot.seq.load(std::memory_order_acquire) != m_tail + 1)
      return std::nullopt;
    T event = std::move(slot.event);
    slot.seq.store(m_tail + N, std::memory_order_release);
    ++m_tail;
    return event;
  }

private:
  struct Slot
  {
    std::atomic<u64> seq{0};
    T event;
  };
  std::array<Slot, N> m_slots;
  std::atomic<u64> m_head{0};
  u64 m_tail = 0;
};

// Ticks to Unix epoch ms, from one paired reading of both clocks.
struct Anchor
{
  u64 ticks = 0;
  double epoch_ms = 0;
  u64 per_second = 1;
};
double EpochMs(const Anchor& anchor, u64 ticks);

struct Line
{
  // The present call; empty on a forward frame's line with nothing presented.
  std::optional<u64> present;
  u64 present_seq = 0;                 // Orca's number for it
  std::optional<u64> present_backend;  // the backend's (DXGI's present count)
  bool bound = false;
  bool picture = false;
  std::optional<u64> display;
  char display_q = 0;  // 'x', 'e', 'd'
  Mode mode = Mode::Unknown;
  // The forward frame it was presented in, once that frame's boundary came.
  std::optional<s64> frame;
  bool excluded = false;
  char source = 0;
  std::optional<u64> poll;
  std::optional<u64> end;
  // Nothing more is coming for its display: its display event came, or it has no present.
  bool settled = false;
  // Its frame is decided: a forward boundary came after it (or before it, for a frame's own line).
  bool closed = false;
};
std::string HeaderLine();
std::string FormatLine(const Line& line, const Anchor& anchor);

// A relayed match packet's line.
struct RelayRow
{
  bool send = false;
  u64 ticks = 0;
  u64 bytes = 0;
  u32 key = 0;  // 0: none
};
std::string FormatRelayLine(const RelayRow& row, const Anchor& anchor);
// Whether a room frame is a relayed match packet: {"t":"omc",...}.
bool IsRelayFrame(std::string_view frame);
// FNV-1a of a relayed frame's "d" value, JSON escapes left out (a room may write '/' as "\/"):
// the same on the seat that sent it and on those that received it. 0 without one.
u32 RelayKey(std::string_view frame);

// The once-a-second summary (without a newline). visible, occluded: empty when unknown.
std::string SummaryLine(u64 presented, u64 confirmed, std::optional<bool> visible,
                        std::optional<bool> occluded);

// Joins the events into lines, in the order the ring gave them. Pure: tests drive it.
class Joiner
{
public:
  // per_second: the clock's rate, to sanity-check a refresh period; hold: how many later lines a
  // line waits for its display time and its frame before it is written without them.
  explicit Joiner(u64 per_second, std::size_t hold = 30) : m_per_second(per_second), m_hold(hold)
  {
  }
  void Feed(const Event& event);
  // Lines ready to write, oldest first: frame decided and display known (or never coming), or
  // held long enough; with `all`, every line.
  std::vector<Line> Take(bool all = false);
  // The relay lines fed since the last call, oldest first. Kept apart from the present lines:
  // they never hold, close or name one.
  std::vector<RelayRow> TakeRelays();
  u64 UnmatchedDisplays() const { return m_unmatched; }
  u64 LastUnmatchedKey() const { return m_last_unmatched_key; }
  // Running totals for the summary: present calls that bound a back buffer, and presents whose
  // display time came (each once).
  u64 Presented() const { return m_presented; }
  u64 Confirmed() const { return m_confirmed; }

private:
  Line* FindPresent(u64 key, bool backend);
  void Display(const Event& event);
  void Boundary(const Event& event);

  u64 m_per_second;
  std::size_t m_hold;
  std::deque<Line> m_lines;
  std::vector<RelayRow> m_relays;
  // The running frame's first poll (since the last forward boundary).
  std::optional<u64> m_poll;
  char m_source = 0;
  // The running frame's start is known: a forward boundary came, and no line presented since was
  // written before this frame's end.
  bool m_framing = false;
  u64 m_last_present_seq = 0;
  // DXGI: the last sample's sync point, for the refresh period.
  std::optional<std::pair<u64, u64>> m_last_sync;  // refresh count, ticks
  double m_period = 0;                             // ticks per refresh, 0 unknown
  u64 m_unmatched = 0;
  u64 m_last_unmatched_key = 0;
  u64 m_presented = 0;
  u64 m_confirmed = 0;
};

// ---- At run time ----

// Reads ORCA_TEST_FRAMELOG once at startup (after the command line); with the test mark and a file
// it could open, starts the writer and turns the hooks on.
void Start();
// Writes every line still held and closes the file; the hooks go off. The main thread, once
// nothing presents (also at exit, but an embedded copy can leave without running atexit).
void Stop();
// Each forward frame's boundary (Perf::OnBoundary). CPU thread.
void NoteBoundary(s64 frame, bool excluded);
// The lead seat's pad was read for a first-run frame. CPU thread.
void NotePoll(char source);
// Just before the backend's present call. `bound`: a back buffer was bound; `picture`: it shows an
// emulated frame. Returns Orca's number for it.
u64 NotePresent(bool bound, bool picture);
// The number NotePresent last returned.
u64 LastPresent();
// The backend's own number for the present it just made (DXGI's present count).
void NotePresentId(u64 id);
// A present reached the screen at `ticks` (0: it never did). `backend`: key is the number given
// to NotePresentId, else NotePresent's. DXGI: present_refresh and sync_refresh as its statistics
// give them, ticks its SyncQPCTime; others pass 0, 0. Any thread.
void NoteDisplayed(u64 key, bool backend, u64 ticks, u64 present_refresh, u64 sync_refresh,
                   Mode mode);
// The game's window as the platform sees it (empty: unknown). The platform's thread.
void NoteWindow(std::optional<bool> visible, std::optional<bool> occluded);
// A room frame Orca hands to ygnet (`send`) or ygnet hands to Orca; only a relayed match packet
// (IsRelayFrame) gets a line. Callers check On() first. Any thread; never blocks.
void NoteRelay(bool send, std::string_view frame);
}  // namespace Orca::FrameLog
