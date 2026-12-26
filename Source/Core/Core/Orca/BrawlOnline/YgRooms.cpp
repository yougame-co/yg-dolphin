// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// ORCA_BO_SERVERS=yougame (the default): Online::Rooms (the core's Online/Rooms.h, unchanged) with
// no network. The core's rooms keep an ENet connection to its matchmaking server for the whole
// run; this build has no such server, so there is no connection, no thread and no launcher
// hand-off files. An ORCA_BO_SERVERS=hers build compiles the core's own Rooms.cpp instead.
//
// - Create and Join put ROOMS_OFF on the room line, as an error; the room stays None.
// - Leave clears the line. Any other room op says the player is not in a room.
// - The snapshot's phase is always None, with no view. RulesetList is Failed.
// - SetScreen, SetLocalLock, GetScreen and Status keep and report local state only.
// - The emissary update is always empty.
// Every function is thread-safe (one mutex).

#include "BrawlOnline/Online/Rooms.h"

#include <algorithm>
#include <deque>
#include <mutex>
#include <string>
#include <utility>

#include <fmt/format.h>

#include "Common/Logging/Log.h"

namespace Online::Rooms
{
namespace
{
constexpr char ROOMS_OFF[] = "Rooms aren't in this test build";
constexpr char NOT_IN_ROOM[] = "You are not in a room.";

struct State
{
  bool started = false;
  std::string error;  // the room line, shown until the next request
  u32 serial = 1;
  std::string shown;  // text + error of the last snapshot
  u8 screen = 0;
  bool reached_menus = false;
  bool lock_ready = false;
  u32 lock_game = 0;
  u8 lock_char = 0xFF, lock_costume = 0, lock_stocks = 0;
  u16 lock_hp = 0;
  bool harness_lock = false;
  bool harness_screen = false;
  bool set_session = false;
  std::deque<std::string> log;
};

std::mutex s_mutex;
State s;

void Log(std::string line)
{
  // under s_mutex
  NOTICE_LOG_FMT(NETPLAY, "Rooms: {}", line);
  s.log.push_back(std::move(line));
  while (s.log.size() > 40)
    s.log.pop_front();
}

void SetError(std::string text)
{
  // under s_mutex
  s.error = std::move(text);
  ++s.serial;
}

// under s_mutex
void SetScreenLocked(u8 screen)
{
  const u8 v = screen <= static_cast<u8>(Screen::Other) ? screen : static_cast<u8>(Screen::Other);
  if (v == static_cast<u8>(Screen::Menus) || v == static_cast<u8>(Screen::OnlineCss) ||
      v == static_cast<u8>(Screen::Room))
  {
    s.reached_menus = true;
  }
  s.screen = v;
}

// The whole request under s_mutex; Submit and HarnessRequest share it.
void SubmitLocked(const Request& request)
{
  if (request.op == Op::Poll)
    return;
  // A new request: the last error goes.
  s.error.clear();
  ++s.serial;
  switch (request.op)
  {
  case Op::Create:
  case Op::Join:
    Log(fmt::format("game asks to {} {}: {}", OpName(request.op), request.code, ROOMS_OFF));
    SetError(ROOMS_OFF);
    return;
  case Op::Leave:
    return;
  default:
    SetError(NOT_IN_ROOM);
    return;
  }
}
}  // namespace

void Start()
{
  std::lock_guard lk(s_mutex);
  if (s.started)
    return;
  s.started = true;
  Log("no rooms in this build (YouGame network): no connection");
}

void OnBoot()
{
  std::lock_guard lk(s_mutex);
  s.reached_menus = false;
  s.screen = static_cast<u8>(Screen::Unknown);
}

void Shutdown()
{
  std::lock_guard lk(s_mutex);
  s.started = false;
}

void Submit(const Request& request)
{
  std::lock_guard lk(s_mutex);
  SubmitLocked(request);
}

void SetSetSession(bool set)
{
  std::lock_guard lk(s_mutex);
  s.set_session = set;
}

void ReportSetGame(u32, u8, u16)
{
  // No room, so no room set to report to.
}

void SetScene(const std::string&)
{
}

void SetGame(const std::string&)
{
}

RulesetListSnapshot RulesetList()
{
  RulesetListSnapshot snap;
  snap.state = ListState::Failed;
  return snap;
}

void SetScreen(u8 screen)
{
  std::lock_guard lk(s_mutex);
  if (s.harness_screen)
    return;
  SetScreenLocked(screen);
}

void SetLocalLock(bool ready, u32 game, u8 char_kind, u8 costume, u8 stocks, u16 hp,
                  const std::string&)
{
  std::lock_guard lk(s_mutex);
  if (s.harness_lock)
    return;
  s.lock_ready = ready;
  s.lock_game = game;
  s.lock_char = char_kind;
  s.lock_costume = costume;
  s.lock_stocks = stocks;
  s.lock_hp = hp;
}

Snapshot GetSnapshot()
{
  std::lock_guard lk(s_mutex);
  Snapshot snap;
  snap.phase = Phase::None;
  const bool error = !s.error.empty();
  const std::string shown = s.error + (error ? "\x01" : "\x02");
  if (shown != s.shown)
  {
    s.shown = shown;
    ++s.serial;
  }
  snap.text = s.error;
  snap.error = error;
  snap.serial = s.serial;
  return snap;
}

Screen GetScreen()
{
  std::lock_guard lk(s_mutex);
  return static_cast<Screen>(s.screen);
}

EmissaryUpdate GetEmissaryUpdate()
{
  return {};
}

void RequestEmissaryUpdate()
{
}

picojson::object Status()
{
  std::lock_guard lk(s_mutex);
  picojson::object o;
  o["running"] = picojson::value(s.started);
  o["network"] = picojson::value("yougame");
  o["connection"] = picojson::value("down");
  o["connection_error"] = picojson::value(std::string(ROOMS_OFF));
  o["phase"] = picojson::value(static_cast<double>(Phase::None));
  o["pending"] = picojson::value();
  o["text"] = picojson::value(s.error);
  o["error"] = picojson::value(!s.error.empty());
  o["serial"] = picojson::value(static_cast<double>(s.serial));
  o["screen"] = picojson::value(static_cast<double>(s.screen));
  o["reached_menus"] = picojson::value(s.reached_menus);
  o["set_session"] = picojson::value(s.set_session);
  picojson::object lock;
  lock["ready"] = picojson::value(s.lock_ready);
  lock["game"] = picojson::value(static_cast<double>(s.lock_game));
  lock["char_kind"] = picojson::value(static_cast<double>(s.lock_char));
  lock["costume"] = picojson::value(static_cast<double>(s.lock_costume));
  lock["stocks"] = picojson::value(static_cast<double>(s.lock_stocks));
  lock["hp"] = picojson::value(static_cast<double>(s.lock_hp));
  lock["harness"] = picojson::value(s.harness_lock);
  o["screen_harness"] = picojson::value(s.harness_screen);
  o["lock"] = picojson::value(lock);
  o["view"] = picojson::value();
  picojson::array log;
  for (const auto& l : s.log)
    log.emplace_back(l);
  o["log"] = picojson::value(log);
  return o;
}

std::optional<std::string> HarnessRequest(const picojson::object& args)
{
  const auto str = [&](const char* k) -> std::string {
    const auto it = args.find(k);
    return it != args.end() && it->second.is<std::string>() ? it->second.get<std::string>() : "";
  };
  const auto num = [&](const char* k, double def) -> double {
    const auto it = args.find(k);
    return it != args.end() && it->second.is<double>() ? it->second.get<double>() : def;
  };
  const auto flag = [&](const char* k, bool def) -> bool {
    const auto it = args.find(k);
    return it != args.end() && it->second.is<bool>() ? it->second.get<bool>() : def;
  };
  const std::string op = str("op");
  std::lock_guard lk(s_mutex);
  Request r;
  if (op == "create")
  {
    r.op = Op::Create;
    r.flag = flag("public", true);
  }
  else if (op == "join")
  {
    r.op = Op::Join;
    r.code = str("code");
  }
  else if (op == "leave")
  {
    r.op = Op::Leave;
  }
  else if (op == "ready")
  {
    s.harness_lock = true;
    s.lock_ready = flag("ready", true);
    s.lock_game = 1;
    s.lock_char = static_cast<u8>(num("character", s.lock_ready ? 0 : 0xFF));
    s.lock_costume = static_cast<u8>(num("costume", 0));
    s.lock_stocks = static_cast<u8>(num("stocks", 0));
    s.lock_hp = static_cast<u16>(num("hp", 0));
    return std::nullopt;
  }
  else if (op == "release_lock")
  {
    s.harness_lock = false;
    return std::nullopt;
  }
  else if (op == "screen")
  {
    s.harness_screen = true;
    SetScreenLocked(static_cast<u8>(num("screen", 0)));
    return std::nullopt;
  }
  else if (op == "release_screen")
  {
    s.harness_screen = false;
    return std::nullopt;
  }
  else if (op == "slot" || op == "teams" || op == "public" || op == "team" || op == "sit_out" ||
           op == "watch_leave" || op == "watch_hold" || op == "emissary_update")
  {
    return std::string(ROOMS_OFF);
  }
  else
  {
    return "op must be create, join, leave, slot, teams, public, team, ready, sit_out, "
           "watch_leave, release_lock, screen, release_screen or emissary_update";
  }
  SubmitLocked(r);
  return std::nullopt;
}
}  // namespace Online::Rooms
