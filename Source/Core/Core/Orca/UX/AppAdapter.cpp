// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/AppAdapter.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#endif

#include "Common/Logging/Log.h"
#include "Core/Host.h"
#ifdef ORCA_BRAWL_ONLINE
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Orca/BrawlOnline/BoUi.h"
#endif
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/PadKeys.h"
#include "Core/Orca/UX/TextEntry.h"
#include "InputCommon/GCAdapter.h"
#include "InputCommon/GCPadStatus.h"
#include "InputCommon/LocalInput.h"

#include "../../../../../Externals/yougame/yougame_dolphin_adapter.h"

namespace Orca::UX::AppAdapter
{
namespace
{
using Clock = std::chrono::steady_clock;

// The section's layout: "YGPM" version 1, written by the app's controller helper (pad_mirror.hpp).
// `seq` is odd while it is being written.
constexpr size_t SECTION_SIZE = 80;
constexpr size_t VERSION = 4, SEQ = 8, REPORTS = 12, CONNECTED = 28, REPORT = 29, RUMBLE_SEQ = 68,
                 RUMBLE = 72;
static_assert(REPORT + YouGameAdapter::REPORT_SIZE <= RUMBLE_SEQ && RUMBLE + 4 <= SECTION_SIZE);
// The helper writes every read, changed or not. This long without one: it stopped.
constexpr auto STOPPED = std::chrono::milliseconds(500);

struct Section
{
  std::mutex mutex;
  // Under the mutex, all of it.
  u8* map = nullptr;
  s64 source = 0;
  u32 written = 0;
  u64 count = 0;
  Clock::time_point moved_at{};
};
// Never freed: the adapter's threads and the stdin thread may outlive static destruction.
Section& Shared()
{
  static Section* const section = new Section;
  return *section;
}

u32 Load(const u8* map, size_t at)
{
  const u32 value = *reinterpret_cast<const volatile u32*>(map + at);
  std::atomic_thread_fence(std::memory_order_acquire);
  return value;
}

void Unmap(u8* map)
{
#ifdef _WIN32
  UnmapViewOfFile(map);
#else
  munmap(map, SECTION_SIZE);
#endif
}

std::optional<double> Number(const picojson::object& o, const char* name)
{
  const auto it = o.find(name);
  if (it == o.end() || !it->second.is<double>())
    return std::nullopt;
  return it->second.get<double>();
}

// The whole number the app names the section by, within [low, high].
std::optional<s64> Whole(std::optional<double> number, double low, double high)
{
  if (!number || !(*number >= low && *number <= high) ||
      *number != static_cast<double>(static_cast<s64>(*number)))
  {
    return std::nullopt;
  }
  return static_cast<s64>(*number);
}

std::optional<s64> Source(const picojson::object& push)
{
#ifdef _WIN32
  return Whole(Number(push, "handle"), 1, 4294967295.0);
#else
  const auto posix = push.find("posix");
  if (posix == push.end() || !posix->second.is<picojson::object>())
    return std::nullopt;
  const picojson::object& from = posix->second.get<picojson::object>();
  if (Number(from, "version") != 1.0 || Number(from, "size") != double(SECTION_SIZE))
    return std::nullopt;
  return Whole(Number(from, "fd"), 3, 65535);
#endif
}

u8* Map(s64 source)
{
#ifdef _WIN32
  void* const map = MapViewOfFile(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(source)),
                                  FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, SECTION_SIZE);
#else
  const int fd = static_cast<int>(source);
  const int flags = fcntl(fd, F_GETFL);
  struct stat st;
  if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY || fstat(fd, &st) != 0 ||
      !S_ISREG(st.st_mode) || st.st_size != static_cast<off_t>(SECTION_SIZE))
  {
    return nullptr;
  }
  void* map = mmap(nullptr, SECTION_SIZE, PROT_READ, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED)
    map = nullptr;
#endif
  u8* const bytes = static_cast<u8*>(map);
  if (bytes && (std::memcmp(bytes, "YGPM", 4) != 0 || Load(bytes, VERSION) != 1))
  {
    Unmap(bytes);
    return nullptr;
  }
#ifndef _WIN32
  if (bytes)
  {
    const int own = fcntl(fd, F_GETFD);
    if (own < 0 || fcntl(fd, F_SETFD, own | FD_CLOEXEC) != 0)
    {
      Unmap(bytes);
      return nullptr;
    }
  }
#endif
  return bytes;
}

// yg_adapter_latest's contract: 1 a live report, 0 the app has the adapter but nothing to read, -1
// the app shares none.
int Latest(unsigned char* report, uint64_t* reports)
{
  Section& s = Shared();
  std::lock_guard lock(s.mutex);
  int live = s.map ? 0 : -1;
  for (int attempt = 0; s.map && attempt < 8; ++attempt)
  {
    const u32 before = Load(s.map, SEQ);
    if (before & 1)
      continue;
    std::array<u8, YouGameAdapter::REPORT_SIZE> got;
    for (size_t i = 0; i < got.size(); ++i)
      got[i] = static_cast<const volatile u8*>(s.map)[REPORT + i];
    const bool connected = static_cast<const volatile u8*>(s.map)[CONNECTED] != 0;
    const u32 written = Load(s.map, REPORTS);
    // Finish the payload reads before checking the helper's sequence again (also on ARM).
    std::atomic_thread_fence(std::memory_order_acquire);
    if (Load(s.map, SEQ) != before)
      continue;
    const Clock::time_point now = Clock::now();
    if (written != s.written)
    {
      s.count += static_cast<u32>(written - s.written);
      s.written = written;
      s.moved_at = now;
    }
    if (connected && written != 0 && now - s.moved_at < STOPPED && got[0] == 0x21)
    {
      live = 1;
      if (report)
        std::memcpy(report, got.data(), got.size());
    }
    break;
  }
  if (reports)
    *reports = s.count;
  return live;
}

// Each port's motor. The app's share is read-only outside Windows.
int Rumble([[maybe_unused]] const unsigned char* on)
{
#ifdef _WIN32
  Section& s = Shared();
  std::lock_guard lock(s.mutex);
  if (!s.map)
    return 0;
  for (size_t port = 0; port < 4; ++port)
    static_cast<volatile u8*>(s.map)[RUMBLE + port] = on[port] ? 1 : 0;
  MemoryBarrier();
  InterlockedIncrement(reinterpret_cast<volatile LONG*>(s.map + RUMBLE_SEQ));
  return 1;
#else
  return 0;
#endif
}

// GCAdapter's scanning thread only, but for the flag.
Turn s_turn;
std::atomic<bool> s_app_chosen{false};
}  // namespace

bool Take(const picojson::object& push)
{
  const std::optional<s64> source = Source(push);
  if (!source)
    return false;
  Section& s = Shared();
  {
    std::lock_guard lock(s.mutex);
    if (s.map && s.source == *source)
      return true;
    u8* const map = Map(*source);
    if (!map)
    {
      WARN_LOG_FMT(CONTROLLERINTERFACE, "The YouGame app's GameCube adapter could not be read");
      return false;
    }
    if (s.map)
      Unmap(s.map);
    s.map = map;
    s.source = *source;
    s.written = 0;
    s.moved_at = {};
  }
#ifdef ORCA_BRAWL_ONLINE
  YouGameAdapter::UseApp<Latest, Rumble, BoMode::InMatch>();
#else
  YouGameAdapter::UseApp<Latest, Rumble>();
#endif
  NOTICE_LOG_FMT(CONTROLLERINTERFACE, "The YouGame app shares its GameCube adapter");
  return true;
}

bool Turn::Next(std::optional<u16> adapter, std::optional<u16> app, bool locked)
{
  const u16 adapter_now = adapter.value_or(0) & PadKeys::ALL_BUTTONS;
  const u16 app_now = app.value_or(0) & PadKeys::ALL_BUTTONS;
  const bool adapter_pressed = (adapter_now & ~m_adapter) != 0;
  const bool app_pressed = (app_now & ~m_app) != 0;
  m_adapter = adapter_now;
  m_app = app_now;
  if (!locked)
  {
    if (!app || adapter_pressed)
      m_app_chosen = false;
    else if (app_pressed)
      m_app_chosen = true;
  }
  return adapter && !m_app_chosen;
}

bool Plays(std::optional<u16> adapter, bool locked)
{
  const auto app = LatestPad();
  const bool plays =
      s_turn.Next(adapter, app ? std::optional<u16>(app->button) : std::nullopt, locked);
  s_app_chosen.store(s_turn.AppChosen(), std::memory_order_relaxed);
  return plays;
}

bool AppChosen()
{
  return s_app_chosen.load(std::memory_order_relaxed);
}

void ToScreen(int port, GCPadStatus* pad)
{
  static std::array<PadKeys, 4> s_keys;
  if (port < 0 || port >= static_cast<int>(s_keys.size()))
    return;
  bool capturing = TextEntry::PadCaptured();
#ifdef ORCA_BRAWL_ONLINE
  if (capturing && BoMode::ChatHoldsKeyboard())
    return;
#endif
  const auto rest = GCAdapter::Origin(port);
  const bool here = rest && pad->isConnected && !(pad->button & PAD_ERR_STATUS);
  GCPadStatus seen;
  if (here)
  {
    // PadKeys measures from the centre.
    const auto centred = [](u8 value, u8 at_rest, int center) {
      return static_cast<u8>(std::clamp(int{value} - int{at_rest} + center, 0, 255));
    };
    seen = *pad;
    seen.stickX = centred(pad->stickX, rest->stickX, GCPadStatus::MAIN_STICK_CENTER_X);
    seen.stickY = centred(pad->stickY, rest->stickY, GCPadStatus::MAIN_STICK_CENTER_Y);
  }
  const PadKeys::Step step = s_keys[port].Next(seen, capturing);
  if (Host_RendererHasFocus() || InputCommon::VirtualPadOnly())
  {
    for (const TextEntry::Key key : step.keys)
      TextEntry::PressFromPad(key, step.released);
  }
  if (!here)
    return;
  if (capturing)
  {
    // The origin bit stays: it is how the game learns a new controller's centre.
    const u16 origin = pad->button & PAD_GET_ORIGIN;
    *pad = *rest;
    pad->button = origin;
  }
  pad->button &= static_cast<u16>(~step.hidden);
}
}  // namespace Orca::UX::AppAdapter
