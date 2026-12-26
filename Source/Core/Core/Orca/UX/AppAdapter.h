// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>

#include <picojson.h>

#include "Common/CommonTypes.h"

struct GCPadStatus;

// The GameCube adapter of the YouGame app, for a game that reads the app's lines itself (Orca/Bridge.h)
// and not through the YouGame library. The app has the adapter open and shares its raw reports in a
// small memory section. InputCommon/GCAdapter.cpp reads them in place of its USB transfer
// (Externals/yougame/yougame_dolphin_adapter.h).
namespace Orca::UX::AppAdapter
{
// The app's message on the bridge: {"type":"pads","handle":N} on Windows, {"type":"pads","posix":
// {"version":1,"fd":N,"size":80}} elsewhere. False: not a section that can be read, and nothing
// changes. A restarted helper sends a new one. Any thread.
bool Take(const picojson::object& push);

// Which one plays when the player has both: the adapter, or the app's other controllers (its
// yg-pads lines). Never both. A connected controller on the adapter plays, until a button is pressed
// on the other, and then back. Only a new press counts, so a button that stays down can't hold on.
class Turn
{
public:
  // One look at the buttons down now; nullopt without a controller there. True: the adapter plays.
  // `locked`: a match is running, where nothing changes hands.
  bool Next(std::optional<u16> adapter, std::optional<u16> app, bool locked);
  // The player pressed a button on another controller last.
  bool AppChosen() const { return m_app_chosen; }

private:
  u16 m_adapter = 0;
  u16 m_app = 0;
  bool m_app_chosen = false;
};

// GCAdapter's scanning thread: Turn, with the app's newest controllers.
bool Plays(std::optional<u16> adapter, bool locked);
bool AppChosen();

// CPU thread, a port's read outside a match: a screen that holds the keyboard gets the controller's
// presses as its keys (PadKeys.h) and the game sees the controller at rest.
void ToScreen(int port, GCPadStatus* pad);
}  // namespace Orca::UX::AppAdapter
