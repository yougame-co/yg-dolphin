// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdio>
#include <functional>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "InputCommon/MenuClick.h"

namespace Orca::UX
{
class AppPadOrder;
}

// Embed mode: Orca draws inside the YouGame desktop app's window instead of its own. The app starts
// it with
//   --embed --parent <handle> --rect X Y W H     (or --rect X,Y,W,H)   [--embed-adopted]
// or sets YOUGAME_EMBED=1 for a native BO build. Native launches use YOUGAME_EMBED_PARENT on macOS
// and X11, and launcher adoption on Windows. The app sends one command per line on stdin and reads
// one event per line on stdout. Lines starting with "yg " are the stdio bridge's (Orca/Bridge.h).
// See ORCA.md, "Embedding".
// With cap "shortcuts": `embed shortcuts menu=Shift+Tab chat=Shift+Enter` atomically replaces
// the two window shortcuts. Either field may be omitted; a bare command clears both. Each combo
// is distinct Shift/Ctrl/Alt modifiers joined by '+', then Tab, Enter, A-Z, F1-F12 or Backquote.
// Key identities are physical US keyboard positions, matching Quartz/DInput/evdev mapping
// names. X11 uses XKB physical key names for both window events and XInput2 metadata;
// existing logical XInput2 display/mapping labels remain intact. For example, AZERTY A
// at the US Q position is shortcut Q. No layout-dependent event letter is compared to
// a physical backend label. Embedded input is classified from existing controller snapshots
// while the app grants game focus; standalone windows use their own keyboard events.
// Malformed lines keep the previous bindings. Chords and their modifiers are hidden from controller
// mappings; edges use `yg {"overlay":"down|up"}` or `yg {"chat":"down|up|cancel"}` on stdout.
namespace Embed
{
struct Rect
{
  int x = 0;
  int y = 0;
  int w = 1;
  int h = 1;
};

// Actual bounds in screen coordinates (macOS points; Windows/X11 pixels).
struct WindowBounds
{
  double x, y, w, h;
  double scale;
};
bool TraceEnabled();
void Trace(const Rect& requested, const WindowBounds& actual);

struct Options
{
  bool enabled = false;
  // HWND on Windows, CGWindowID (the window number) on macOS, the X11 window id on Linux, as a
  // decimal number. Zero when the Windows launcher supplies it only through SetParent.
  unsigned long long parent = 0;
  Rect rect;
  // Start hidden until a usable rect arrives (too small or no --rect).
  bool too_small = false;
  // --embed-adopted (Windows, the sandbox): the window starts as a hidden top-level window and
  // waits for the app's launcher to make it a child of `parent`, since a sandboxed process may not
  // create a window under the app's. Elsewhere it changes nothing: a Mac's Orca window is top-level
  // anyway.
  bool adopted = false;
  // The native launcher prefixes window commands with "embed " and negotiates caps over stdio.
  bool from_environment = false;
};

// One decisive self-embedding result, held until ready. Adopted sessions leave this disabled.
class Result
{
public:
  explicit Result(bool enabled = false) : m_enabled(enabled) {}
  void Decide(std::string_view reason = {});
  bool Decided() const { return !m_enabled || m_decided; }
  std::optional<std::string> TakeLine(bool ready);

private:
  bool m_enabled = false;
  bool m_decided = false;
  std::optional<std::string> m_line;
};

// Removes --embed, --embed-adopted, --parent and --rect from argv so the regular parser never sees
// them. Without --embed, BO builds also check YOUGAME_EMBED. Bad input sets *error and returns nullopt.
std::optional<Options> TakeArguments(std::vector<char*>* argv, std::string* error);

// Parses "X Y W H" or "X,Y,W,H"; normally clamps w/h to 1. Raw sizes are for tracing commands.
std::optional<Rect> ParseRect(const std::string& text, bool clamp_size = true);

// A rect with a side under MIN_SIDE pixels hides the game instead of resizing it, until a big
// enough rect arrives. A --rect that small opens the window at MIN_SIDE, hidden. Very thin windows
// can crash the overlay.
constexpr int MIN_SIDE = 32;
bool TooSmall(const Rect& rect);

// Gives the protocol a private copy of stdout and points fd 1 at stderr, so log output never mixes
// with protocol lines. Returns the protocol stream. Call once, at startup.
std::FILE* ClaimStdout();

// Writes one protocol line. Adds the newline; embedded newlines become spaces.
void Out(const std::string& line);

// Adapt native.ts window commands in place. False for host messages we can ignore.
bool PrepareNativeCommand(std::string* line);
// The page's menu, queue, room and priority commands accept an optional "embed " prefix.
void PreparePageCommand(std::string* line);
// What the stdin reader does with each app line that is not the bridge's: PreparePageCommand in
// every mode (YOUGAME_EMBED, --embed-adopted, --embed --parent, ORCA_TEST_COMMANDS), then, from the
// app's launcher (`from_environment`), PrepareNativeCommand. False: dropped.
bool PrepareLine(std::string* line, bool from_environment);

// Capture once at process startup, across game reboots. The native value is a Windows
// priority class or a Unix nice value. A failed read must never guess a restore target.
struct ProcessPriority
{
  enum class Result
  {
    Ok,
    NotPermitted,
    Partial,
    Failed
  };
  std::optional<int> launch;
  std::function<Result(int)> set;
  std::function<std::optional<int>()> read_back = {};

  // Linux nice values belong to individual threads. Snapshot before the first write.
  static Result SetThreads(const std::vector<int>& tids, int target,
                           const std::function<std::optional<int>(int)>& read,
                           const std::function<bool(int, int)>& write);

  std::string Command(std::istream& args) const;
};
const ProcessPriority& Priority();

// The verb "queue" (Platform::ProcessEmbedCommands), `rest` the words after it: the page's pick
// "casual" or "ranked" (Orca/UX/PagePick.h Request, which logs what it does with it), or this
// player's rating "rating <n|->" (UX/QueueApp.h). False for anything else: "unsupported queue".
bool QueueCommand(std::string_view rest);

// Whether the page may send `menu on|off` (cap "menuclick", InputCommon/MenuClick.h): an embedded
// window that the app's launcher started (YOUGAME_EMBED) or adopted (--embed-adopted, how the
// Windows app always embeds Orca). Not Orca's own window, nor a self-embedded --embed --parent one.
bool MenuClickAvailable(const Options& options);

// Test only: a "test ..." line on stdin, taken only with the test mark (ORCA_TEST_COMMANDS=1 in a
// session; Platform::ProcessEmbedCommands logs and drops it otherwise):
//   test click <x> <y> [left|right]   a click at fractions 0..1 of Orca's render window, posted to
//                                     Orca's own window as the system's button messages
//                                     (InputCommon/MenuClick.h TestClick)
//   test key escape                   Escape in the game's window, as test-menu: Orca's online menu
struct TestLine
{
  enum class Kind
  {
    Refused,    // No test mark: nothing was parsed.
    Malformed,  // "unsupported test"
    Click,
    KeyEscape,
  };
  Kind kind = Kind::Malformed;
  InputCommon::MenuClick::TestClick click;
};
// `line` is the whole line, "test" included.
TestLine ParseTestLine(std::string_view line, bool test_mark);

// True when the stdin reader consumed the line as an app controller snapshot.
bool TakePadsLine(std::string_view line, bool from_environment, Orca::UX::AppPadOrder& pad_order);

// Reads stdin on its own thread. A closed stdin counts as "quit". Bridge lines go to Orca::Bridge
// on that thread; a line over Orca::Bridge::MAX_LINE is dropped (a brokered connection's event:
// over MAX_NET_LINE).
void StartReading(bool from_environment = false);
// Returns the commands read since the last call, oldest first.
std::vector<std::string> TakeCommands();
}  // namespace Embed
