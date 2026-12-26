// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"
#include "InputCommon/GCPadStatus.h"

namespace picojson
{
class value;
}

// Parses the YouGame desktop app's controller snapshots and maps them to the local player's
// GameCube pad. Pure functions with no I/O or clocks, so unit tests cover all of it. This only
// decides which bytes the local player sends, so it is not part of the compatibility key.
namespace Orca::UX
{
// One physical GameCube adapter port, raw from the adapter's 0x21 report.
struct AdapterPort
{
  int port = 0;  // 0-3, the adapter's physical port
  int seat = 0;  // 0-3, assigned in the app's Controls panel (seat 0 is the local player)
  bool connected = false;
  bool wireless = false;
  u16 buttons = 0;  // byte 1 | (byte 2 & 0xF) << 8: A B X Y Left Right Down Up, Start Z R L
  std::array<u8, 4> axes{128, 128, 128, 128};  // stick X, Y, C-stick X, Y
  std::array<u8, 2> triggers{0, 0};            // L, R
  std::array<u8, 6> origin{128, 128, 128, 128, 0, 0};  // calibrated neutral position
};

// An SDL gamepad with the W3C "standard" layout (17 buttons, 4 axes).
struct StandardPad
{
  int index = 0;
  std::optional<int> seat;  // explicit local ordinal in multi-seat mode
  std::array<float, 4> axes{};      // -1..1: left X, left Y (down +), right X, right Y (down +)
  std::array<float, 17> buttons{};  // 0..1
  std::array<bool, 17> pressed{};
  // The connection name on yg-pads lines. Stable snapshots set only "virtual" for the keyboard.
  std::string id;
  std::string name;  // yg-pads lines only: the model's name, cut to about 48 bytes
  std::string kind;  // yg-pads lines only: the app's family for it: "ps", "xbox", "switch", "other"
  // yg-pads lines only: a friend's pad the app relays from another computer ("remote":true), for
  // the local ports mode (UX/LocalPorts.h) alone. Its `id` is then [A-Za-z0-9._:-]{1,64}.
  bool remote = false;
};

struct Snapshot
{
  std::string session;  // helper process run; sequence numbers are only ordered within one
  u64 sequence = 0;
  double sent_at = 0;      // helper clock, epoch ms
  double received_at = 0;  // helper clock: last valid adapter report (0 = none yet)
  bool owned = false;      // helper holds an adapter (ports then has all four)
  bool suspended = false;
  // The app's yg-pads lines (ParsePadsLine): the app writes a line only when a pad changes, so each
  // holds until the next one and never goes stale.
  bool held = false;
  std::vector<AdapterPort> ports;
  std::vector<StandardPad> pads;  // standard-mapped pads only
  bool stable_pads = false;  // the app puts the lead first without renumbering controllers
};

// Parses one SSE `data:` payload. Anything malformed or out of range rejects the whole snapshot.
std::optional<Snapshot> ParseSnapshotEvent(std::string_view json);
// The same event already parsed ({type: "controllers", snapshot}), from the stdio bridge
// (Orca/Bridge.h).
std::optional<Snapshot> ParseSnapshotEvent(const picojson::value& event);
// One `yg-pads {"seq":N,"t":MS,"pads":[...]}` line, the app's pad relay for a native build that asked
// for the "pads" cap (the YouGame app's desktop/src/native-pad-relay.ts). Each pad has its seat
// (`slot`, 0-3), XInput-style buttons (`b`), sticks (`lx` `ly` `rx` `ry`, -32768..32767, up is +) and
// triggers (`lt` `rt`, 0-255); here it is a standard gamepad whose index and seat are that slot.
// An optional `"remote":true` marks a friend's pad (StandardPad::remote): one local and one remote
// pad may share a slot, never two of a kind. Pads are sorted by slot, a local one before a remote
// one. Anything malformed rejects the whole line.
std::optional<Snapshot> ParsePadsLine(std::string_view line);

// Puts the pad the local player is using first in each yg-pads line, by the rules the app applies to
// the embedded Orca's snapshots (desktop/src/orca-controls.ts PadOrder, virtual-pad.ts): the
// keyboard while any key is held, else the pad the player put in seat 1 once it has been pressed,
// else the real pad pressed most recently, else the lowest seat; a released keyboard comes last.
// The relay itself only seats pads, so an idle pad in seat 1 would otherwise swallow the keyboard
// and every other pad. Each pad keeps its index and seat. One per stream; not thread-safe.
class AppPadOrder
{
public:
  // One `yg-controls {...}` line: its `first` names the pad the player put in seat 1 (or null).
  void ReadControls(std::string_view line);
  void Arrange(Snapshot* snapshot);

private:
  struct Pad
  {
    u32 held = 0;        // the buttons and stick directions held on its last line
    u64 pressed_at = 0;  // the line of its last new press, 0 = none yet
  };
  std::map<std::string, Pad> m_pads;
  std::string m_first;  // that pad's model, "" = none chosen
  std::string m_lead;
  u64 m_line = 0;
};

// Whether picojson may parse `text`: at most 64 KB, nested at most 8 deep, and no number long
// enough to overflow a double (picojson has no nesting limit and aborts on such a number).
bool SafeJson(std::string_view text);
// The same checks with another size limit (the bridge's connection events, which carry whole room
// frames: Orca/Bridge.h MAX_NET_INBOUND).
bool SafeJson(std::string_view text, size_t max_bytes);

// Input older than this is treated as neutral. The helper republishes every 100 ms.
constexpr double STALE_MS = 250;

// Connected, nothing pressed, sticks centred. Used for stale or suspended input.
GCPadStatus NeutralPad();

// Decodes a port exactly like Dolphin's GCAdapter::DecodeChannel, then subtracts the calibration
// origin. With the default origin the result matches Dolphin's adapter path byte for byte.
GCPadStatus MapAdapterPort(const AdapterPort& port);

// Maps a standard gamepad: A = south, B = west, X = east, Y = north, Z = either bumper,
// L/R = triggers (digital press from half their travel).
GCPadStatus MapStandardPad(const StandardPad& pad);
// The buttons MapStandardPad reads as L + R + A + Start, as they are marked on this pad (its `kind`
// and `name`; an older app sends no kind). The GameCube's names for a pad it doesn't know.
std::string_view QuitChordOn(const StandardPad& pad);

enum class PadSource
{
  Adapter,
  Gamepad,
};

struct LocalChoice
{
  PadSource source;
  int index;  // adapter port or gamepad index
  GCPadStatus pad;
  bool neutral;  // stale or suspended
};

// Picks the local player's pad: the connected adapter port with the lowest seat, else the first
// standard gamepad. Returns nullopt when there is neither, so the caller falls back to Dolphin's
// own input mapping instead of a stuck neutral pad. `age_ms` is measured on this machine's steady
// clock, so staleness never compares two processes' wall clocks.
std::optional<LocalChoice> ChooseLocalPad(const Snapshot& snapshot, double age_ms);

// The menu sees one standard stream (including keyboard) and up to four adapter ports.
// A match can keep the actual gamepad index only when the app promises stable indices.
class MenuPadOrder
{
public:
  static constexpr int STANDARD = 4;
  struct Device
  {
    int slot;  // physical adapter port or STANDARD
    std::optional<int> index;  // only for a stable standard pad
  };
  void Observe(const Snapshot& snapshot);
  std::optional<Device> Lead() const { return m_lead; }
  // One local player, after Observe. Keep a missing device until the lead is at rest.
  Device MatchDevice(const Snapshot& snapshot, Device locked) const;
  static std::optional<LocalChoice> Read(const Snapshot& snapshot, double age_ms, Device device);

private:
  std::array<u32, 5> m_down{};
  std::optional<Device> m_lead;
};

// Every controller at one computer as its own player, while nothing online runs. Pure, not
// thread-safe. A controller counts once it is pressed, so an idle one beside the player's own takes
// nobody's place: until a second one is pressed there are no ports here and the caller's own choice
// stands. From then on the app's seats decide: the lowest seat is port 1, the others keep their
// seat's port, or get the first free one, as the keyboard does. A change of seat swaps controllers.
// An unplugged controller stays neutral until it comes back. New controllers fill those places
// before opening more ports.
class SharedPads
{
public:
  static constexpr int PORTS = 4;
  // Every snapshot, as it arrives, so a press shorter than a frame counts too.
  void Observe(const Snapshot& snapshot);
  bool Shared() const { return m_shared; }
  // The ports that have a controller, as bits.
  u8 Ports() const;
  std::array<std::optional<LocalChoice>, PORTS> Read(const Snapshot& snapshot, double age_ms) const;

private:
  // 0-3: the adapter's ports. From 4: the standard pads by index (0-15).
  static constexpr int DEVICES = 20;
  std::array<u32, DEVICES> m_down{};
  std::array<bool, DEVICES> m_used{};
  std::array<std::optional<int>, DEVICES> m_seat{};  // last snapshot, nullopt if unplugged
  std::array<int, PORTS> m_device{-1, -1, -1, -1};
  bool m_shared = false;
};

// The two devices that consented to play together. Missing devices are neutral. A spare
// cannot inherit an unplugged teammate's port, even when the app reorders its list.
class LocalTeamPads
{
public:
  static std::optional<LocalTeamPads> Pin(const SharedPads& shared, const Snapshot& snapshot,
                                           double age_ms);
  LocalChoice Read(const Snapshot& snapshot, double age_ms, int ordinal) const;

private:
  struct Device
  {
    int index;
    std::string id;
  };
  std::array<Device, 2> m_devices{};
};

constexpr int MAX_LOCAL = 2;
// One seat uses the legacy chooser. Multiple seats use explicit assignments only; an empty
// choice means connected neutral input, never fallback to another device or Dolphin's pad.
std::array<std::optional<LocalChoice>, MAX_LOCAL> ChooseLocalPads(const Snapshot& snapshot,
                                                               double age_ms, int n);
}  // namespace Orca::UX
