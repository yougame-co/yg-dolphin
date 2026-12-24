// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "Core/Orca/UX/Controllers.h"
#include "InputCommon/GCPadStatus.h"

// "Local ports" ("localports" cap): the app's controllers, including friends' pads it relays from
// elsewhere ("Play on my copy": friends without the game watch the owner's stream and play on the
// owner's copy), are the game's GameCube ports directly, never netplay seats. Generic: no game
// module is involved, only Dolphin's SI ports.
//
// Offered in an offline embedded run only: on the app's stdio bridge (YOUGAME_STDIO=1 with --embed,
// Bridge::Ready), with no rollback session (ORCA_SESSION=0), no Orca netplay (ORCA_NETPLAY), no
// hosted pool or mesh, no product replay and no Brawl Online mode. On when the app lists it too
// (Status::Cap).
//
// The app's yg-pads lines (Controllers.h ParsePadsLine) carry each pad's `slot` (0-3); a friend's
// pad also has `"remote":true` and an `id` ([A-Za-z0-9._:-]{1,64}). In this mode:
// - `slot` is the GameCube port (slot 0 = port 1). The owner's pads are on the slots the app gave
//   them (port 1 by default, then the next ones in order). Nothing is re-packed: a pad that leaves
//   or arrives never moves another, so each slot keeps its port for the whole run.
// - A local pad always wins its slot. A remote pad on a slot a local pad holds is refused (it
//   drives nothing) and reported once: `orca localports refused <port> remote:<id>`.
// - A pad missing from the newest line keeps its last state for MISSING_MS (a hotplug or a relay
//   hiccup doesn't blink the port), then the port is neutral: connected, nothing pressed. A port no
//   pad has held yet reports no controller, except port 1, which keeps Dolphin's own mapping until
//   a pad first takes slot 0.
// - `orca seats 1=local:<n> 2=remote:<id> 3=none 4=none`, one word per port, printed when it
//   changes; <n> is the local pad's order among the owner's pads (0 first). A port in its missing
//   grace still names its pad; after it, `none`.
// - SI ports 1-4 are GameCube controllers while the mode is on (the run's own config layer, never
//   saved); the ports' earlier devices come back when the app drops the cap.
// - Local pads follow the window's input gate as the app's pads always have; remote pads don't
//   (their players are on other computers).
// Parsing stays on the stdin thread (Accept); the CPU thread only reads the newest state at the SI
// poll (Pad).
namespace Orca::UX::LocalPorts
{
constexpr int PORTS = 4;
// A pad gone from the app's lines holds its port this long, then the port goes neutral.
constexpr double MISSING_MS = 1000;

// Who drives a port.
struct Holder
{
  enum class Kind
  {
    None,
    Local,
    Remote,
  };
  Kind kind = Kind::None;
  int local = 0;   // Local: its order among the owner's pads, 0 first
  std::string id;  // Remote: the app's id for the friend's pad
  bool operator==(const Holder&) const = default;
};

// The slot-to-port map, pure: times come from the caller (ms on one steady clock), so unit tests
// drive every case. Not thread-safe; the runtime below locks around it.
class PortMap
{
public:
  // One yg-pads line's pads (remote ones included), taken at `now_ms`. Returns the refusals that
  // are new with this line, as "<port> remote:<id>"; none without `report` (nobody listens yet),
  // and a refusal still standing is then new on the first line with it.
  std::vector<std::string> Accept(const Snapshot& snapshot, double now_ms, bool report = true);
  // Port `port` (0-3) at `now_ms`: nullopt while no pad has held it; else the pad's status (its
  // last one during the missing grace) or a connected neutral pad. `remote` (optional) says
  // whether a remote pad drives it.
  std::optional<GCPadStatus> Read(int port, double now_ms, bool* remote = nullptr) const;
  // The port's holder at `now_ms` (None after the missing grace).
  Holder HolderAt(int port, double now_ms) const;
  // `orca seats 1=... 2=... 3=... 4=...` at `now_ms`.
  std::string SeatsLine(double now_ms) const;
  // The seats line if it changed since the last one taken (the first call always gives one).
  std::optional<std::string> TakeSeatsChange(double now_ms);
  // Whether any line has been taken.
  bool Seen() const { return m_seen; }

private:
  struct Port
  {
    bool ever = false;         // some pad has held it
    bool present = false;      // its holder is in the newest line
    double missing_since = 0;  // when its holder left the lines (while !present)
    Holder holder;             // the last pad that held it
    GCPadStatus pad;           // that pad's last status
  };
  std::array<Port, PORTS> m_ports{};
  // Remote pads refused for a slot a local pad holds, as "<port> remote:<id>", while it lasts.
  std::vector<std::string> m_refused;
  std::string m_reported;
  bool m_seen = false;
};

// Launch exclusions, including backends that may be compiled out on this platform.
struct Launch
{
  bool netplay;
  bool rollback;
  bool mesh_or_direct;
  bool pool;
  bool replay;
  bool bo;
};
bool Conflicts(const Launch& launch);

// No online or replay backend, independent of the bridge and session settings.
bool Offline();
// The run qualifies (see above); the cap is offered. Any thread.
bool Offered();
// Offered and the app agreed ("caps ... localports"). Any thread.
bool Active();
// The stdin thread, for each yg-pads line read (before remote pads are dropped for everything
// else). Prints refusals and a changed seats line while Active().
void Accept(const Snapshot& snapshot);
// The CPU thread, at the SI poll (Pad::GetStatus): this port's pad while Active(), else nullopt
// (Dolphin's own input). Port 0's read also prints a seats line that changed with time.
std::optional<GCPadStatus> Pad(int port);
// The host thread, after the app's "caps" line: turns SI ports 1-4 into GameCube controllers when
// the mode came on, and back when it went off.
void OnAppCaps();

// Tests: the runtime's map, cleared.
void ResetForTests();
}  // namespace Orca::UX::LocalPorts
