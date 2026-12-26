// The YouGame app's GameCube adapter in a Dolphin fork. Only InputCommon/GCAdapter.cpp includes this
// whole; the file that calls yg_init calls UseApp() just before it.
// SPDX-License-Identifier: GPL-2.0-or-later
//
// A game the app starts may not open a USB device itself (the app's sandbox on Windows), and only one
// program can have the adapter open. The app has it open and shares each raw report
// (yg_adapter_latest), so GCAdapter.cpp reads those in place of its USB transfer and everything after
// the read stays Dolphin's. Exactly one program reads the adapter: once the app shares it, this game
// never opens it. Started alone, or by an app that shares none, the game opens it as before.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <thread>

namespace YouGameAdapter
{
constexpr int REPORT_SIZE = 37;

// yg_adapter_latest and yg_adapter_rumble, by pointer: InputCommon is linked before the library.
struct Calls
{
  int (*latest)(unsigned char* report, uint64_t* reports) = nullptr;
  int (*rumble)(const unsigned char* on) = nullptr;
  bool (*in_match)() = nullptr;
};
inline std::atomic<const Calls*> s_calls{nullptr};

// Any thread, once, before yg_init:
//   YouGameAdapter::UseApp<yg_adapter_latest, yg_adapter_rumble, InMatch>();
// InMatch: the game's own "a match is running", for the matches Core::WantsDeterminism() doesn't know
// (it is Dolphin's netplay and movies only). Called on scan, read and SI threads. Must be lock-free.
template <int (*Latest)(unsigned char*, uint64_t*), int (*Rumble)(const unsigned char*),
          bool (*InMatch)() = nullptr>
void UseApp()
{
  static constexpr Calls calls{Latest, Rumble, InMatch};
  s_calls.store(&calls, std::memory_order_release);
}

// The app started this game and hands it the adapter. Not in an Orca session: there the app sends the
// adapter's controllers as "controllers" messages, and one controller must never count twice.
inline bool AppLaunch()
{
  static const bool app = [] {
    const char* const stdio = std::getenv("YOUGAME_STDIO");
    const char* const orca = std::getenv("ORCA_SESSION");
    return stdio && !std::strcmp(stdio, "1") && !(orca && *orca && std::strcmp(orca, "0"));
  }();
  return app;
}

// 1 a live report, 0 the app has the adapter but nothing to read, -1 the app shares none.
inline int Latest(unsigned char* report, uint64_t* reports)
{
  const Calls* const calls = AppLaunch() ? s_calls.load(std::memory_order_acquire) : nullptr;
  return calls ? calls->latest(report, reports) : -1;
}

// In a match the emulated ports stay what they were when it began: another device in one, or one that
// says it is empty, changes this player's machine and not the other's, and the games drift apart. A
// controller pulled out is at rest, and plays on when it is back.
inline std::array<std::atomic<bool>, 4> s_port_seen{};  // what the game last saw in each port

// A game's own online matches, where the file that calls UseApp doesn't know them. At start-up.
inline std::atomic<bool (*)()> s_own_match{nullptr};
inline void SetOwnMatch(bool (*in_match)())
{
  s_own_match.store(in_match, std::memory_order_release);
}

// BO publishes the barrier atomically. SI and the report thread must see it even before
// the scanner's next 50 ms pass.
inline bool InMatch()
{
  const Calls* const calls = s_calls.load(std::memory_order_acquire);
  bool (*const own)() = s_own_match.load(std::memory_order_acquire);
  return calls && calls->in_match ? calls->in_match() : (own && own());
}

// Scanning thread, each pass. connected(port) -> bool: a controller is there now.
template <typename Connected>
void LookForMatch(Connected connected)
{
  // Sample before the barrier. Sampling after it could admit a new controller plugged in
  // between the first match frame and the next scanner pass.
  if (InMatch())
    return;
  for (int port = 0; port < 4; ++port)
  {
    const bool now = connected(port);
    if (InMatch())
      return;
    s_port_seen[port] = now;
  }
}

// What the emulated port says. now: a controller is there now.
inline bool PortConnected(int port, bool now)
{
  if (!InMatch())
    s_port_seen[port] = now;
  return s_port_seen[port].load();
}

// A match is running and this port began it with a controller.
inline bool PortHeld(int port)
{
  return InMatch() && s_port_seen[port].load();
}

enum class Reader
{
  Game,  // this game opens the adapter, as Dolphin does
  Wait,  // just started by the app: its word is still coming
  App,   // the app has it, for the rest of the run
};

inline Reader WhoReads(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
{
  // The app says so within moments of the start; one that doesn't know this says nothing.
  constexpr auto WORD_FROM_APP = std::chrono::seconds(3);
  static std::atomic<bool> s_app{false};
  static const auto s_first = now;
  if (!AppLaunch())
    return Reader::Game;
  if (s_app.load() || Latest(nullptr, nullptr) >= 0)
  {
    s_app.store(true);
    return Reader::App;
  }
  return now - s_first < WORD_FROM_APP ? Reader::Wait : Reader::Game;
}

// Read thread: the next report, waited for as a USB read is. False: none within the timeout, or the
// adapter is not there now.
inline bool Read(unsigned char* report, std::chrono::milliseconds timeout)
{
  static uint64_t s_read = 0;
  const auto until = std::chrono::steady_clock::now() + timeout;
  for (;;)
  {
    uint64_t reports = 0;
    const int live = Latest(report, &reports);
    if (live == 1 && reports != s_read)
    {
      s_read = reports;
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (live != 1 || std::chrono::steady_clock::now() >= until)
      return false;
  }
}

// `payload` is the adapter's own rumble command: 0x11, then each port's motor.
inline void Rumble(const unsigned char* payload)
{
  const Calls* const calls = s_calls.load(std::memory_order_acquire);
  if (calls && calls->rumble)
    calls->rumble(payload + 1);
}

// The app sets the ports before the start, from what it saw then. An adapter it had not opened yet, or
// one plugged in later, has its controllers on ports that read something else. So once a controller is
// on the app's adapter, every port reads the adapter (what the app itself sets when it sees one), and
// each gets its earlier setting back when the adapter has been without a controller for a while. A
// port the player changes in between keeps the player's setting. Scanning thread only.
//   get(port) -> int, set(port, int): the player's own setting. locked: a match is running, where
//   another device in a port would change the emulated machine.
class Ports
{
public:
  template <typename Get, typename Set>
  void Update(bool controller, bool locked, int adapter, Get get, Set set,
              std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
  {
    constexpr auto GONE = std::chrono::seconds(3);
    if (controller)
      m_seen = now;
    if (locked)
      return;
    if (controller && !m_taken)
    {
      m_taken = true;
      for (int port = 0; port < 4; ++port)
      {
        const int device = get(port);
        if (device == adapter)
          continue;
        m_before[port] = device;
        set(port, adapter);
      }
    }
    else if (!controller && m_taken && now - m_seen >= GONE)
    {
      GiveBack(adapter, get, set);
    }
  }

  template <typename Get, typename Set>
  void GiveBack(int adapter, Get get, Set set)
  {
    for (int port = 0; port < 4; ++port)
    {
      if (m_before[port] && get(port) == adapter)
        set(port, *m_before[port]);
      m_before[port].reset();
    }
    m_taken = false;
  }

private:
  std::array<std::optional<int>, 4> m_before;
  bool m_taken = false;
  std::chrono::steady_clock::time_point m_seen{};
};
}  // namespace YouGameAdapter
