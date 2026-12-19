// The OMC Dolphin kit (OmcKit.h): the driver, its thread, the hooks and the frame loop, for any fork.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKit.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <utility>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string_view>
#include <thread>
#include <vector>

#include "Common/FileUtil.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/CPU.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/PowerPC.h"
#include "InputCommon/GCPadStatus.h"
#ifdef OMC_KIT_TEST_EMBED_FOCUS
#include "Core/Host.h"
#include "InputCommon/ControlReference/ControlReference.h"
#endif
#include "OmcKitEvents.h"
#include "OmcKitPacing.h"
#include "OmcKitSession.h"
#include "OmcKitStateRing.h"
#include "OmcProfile.h"
#include "VideoCommon/OnScreenDisplay.h"
#include "omc/playback.h"
#include "../../src/evidence.h"
#ifdef OMC_KIT_TWO_SEAT
#include "../../tools/two_seats.h"
#endif
#if OMC_KIT_DOLPHIN_GUARD
#include "Core/System.h"
#include "VideoCommon/Fifo.h"
#endif

namespace OmcKit
{
// ---- Guest's helpers ----
uint8_t Guest::U8(uint32_t a) const
{
  uint8_t v = 0;
  Read(a, &v, 1);
  return v;
}
uint16_t Guest::U16(uint32_t a) const
{
  uint8_t b[2] = {};
  Read(a, b, 2);
  return uint16_t(b[0] << 8 | b[1]);
}
uint32_t Guest::U32(uint32_t a) const
{
  uint8_t b[4] = {};
  Read(a, b, 4);
  return uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3];
}
void Guest::Set8(uint32_t a, uint8_t v) const
{
  Write(a, &v, 1);
}
void Guest::Set16(uint32_t a, uint16_t v) const
{
  const uint8_t b[2] = {uint8_t(v >> 8), uint8_t(v)};
  Write(a, b, 2);
}
void Guest::Set32(uint32_t a, uint32_t v) const
{
  const uint8_t b[4] = {uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)};
  Write(a, b, 4);
}
bool Guest::Ptr(uint32_t a, uint32_t* out) const
{
  const uint32_t p = U32(a);
  uint8_t probe[4];  // the whole word it points at is in memory (Orca Guest::Ptr)
  if (!Read(p, probe, 4))
    return false;
  *out = p;
  return true;
}
std::string Guest::Str(uint32_t a, uint32_t max) const
{
  std::string s;
  for (uint32_t i = 0; i < max; ++i)
  {
    const uint8_t c = U8(a + i);
    if (!c)
      break;
    s.push_back(char(c));
  }
  return s;
}
int Guest::ReadFn(void* ctx, uint32_t address, void* out, uint32_t size)
{
  return static_cast<const Guest*>(ctx)->Read(address, out, size) ? 0 : -1;
}
int Guest::WriteFn(void* ctx, uint32_t address, const void* in, uint32_t size)
{
  return static_cast<const Guest*>(ctx)->Write(address, in, size) ? 0 : -1;
}

namespace
{
// ---- the two Dolphin APIs, and what differs between forks of the same one ----
#if OMC_KIT_DOLPHIN_GUARD
using Sys = Core::System;
Sys& TheSystem()
{
  return Core::System::GetInstance();
}
auto& Ppc(Sys& s)
{
  return s.GetPPCState();
}
#else
struct Sys
{
};
Sys& TheSystem()
{
  static Sys s;
  return s;
}
auto& Ppc(Sys&)
{
  return PowerPC::ppcState;
}
#endif

template <typename S>
bool InMemory(S& s, uint32_t address, uint32_t size)
{
  const uint64_t end = uint64_t{address} + size;
  uint64_t ram, exram;
#if OMC_KIT_DOLPHIN_GUARD
  ram = s.GetMemory().GetRamSizeReal(), exram = s.GetMemory().GetExRamSizeReal();
#else
  (void)s;
  ram = Memory::GetRamSizeReal(), exram = Memory::GetExRamSizeReal();
#endif
  return (address >= 0x80000000 && end <= 0x80000000 + ram) ||
         (address >= 0x90000000 && end <= 0x90000000 + exram);
}

class DolphinGuest final : public Guest
{
public:
  bool Read(uint32_t address, void* out, uint32_t size) const override
  {
    Sys& s = TheSystem();
    if (!InMemory(s, address, size))
      return false;
#if OMC_KIT_DOLPHIN_GUARD
    s.GetMemory().CopyFromEmu(out, address, size);
#else
    Memory::CopyFromEmu(out, address, size);
#endif
    return true;
  }
  bool Write(uint32_t address, const void* in, uint32_t size) const override
  {
    Sys& s = TheSystem();
    if (!InMemory(s, address, size))
      return false;
#if OMC_KIT_DOLPHIN_GUARD
    s.GetMemory().CopyToEmu(address, in, size);
#else
    Memory::CopyToEmu(address, in, size);
#endif
    return true;
  }
  void CodeChanged(uint32_t address) const override { Invalidate(TheSystem(), address); }

private:
  template <typename S>
  static void Invalidate(S& s, uint32_t address)
  {
#if OMC_KIT_DOLPHIN_GUARD
    auto& cache = s.GetPPCState().iCache;
    if constexpr (requires { cache.Invalidate(s.GetMemory(), s.GetJitInterface(), address); })
      cache.Invalidate(s.GetMemory(), s.GetJitInterface(), address);
    else
      cache.Invalidate(s.GetMemory(), address);
#else
    (void)s;
    PowerPC::ScheduleInvalidateCacheThreadSafe(address);
#endif
  }
};

template <typename S>
int64_t TicksOf(S& s)
{
#if OMC_KIT_DOLPHIN_GUARD
  return s.GetCoreTiming().GetTicks();
#else
  (void)s;
  return CoreTiming::GetTicks();
#endif
}

// After the game was held: the throttle starts over from now, so it doesn't run fast to catch up.
template <typename S>
void ResetThrottle(S& s)
{
#if OMC_KIT_DOLPHIN_GUARD
  auto& ct = s.GetCoreTiming();
  if constexpr (requires { ct.ResetThrottleToNow(); })
    ct.ResetThrottleToNow();
  else if constexpr (requires { ct.ResetThrottle(ct.GetTicks()); })
    ct.ResetThrottle(ct.GetTicks());
#else
  (void)s;
#endif
}

template <typename S>
void SkipTicks(S& s, int64_t ticks)
{
#if OMC_KIT_DOLPHIN_GUARD
  auto& ct = s.GetCoreTiming();
  if constexpr (requires { ct.SkipOnSchedule(ticks); })
    ct.SkipOnSchedule(ticks);
  else if constexpr (requires { ct.SetThrottleReference(ct.GetThrottleReference()); })
  {
    // Orca's CoreTiming (LoadWait::SkipOnSchedule): the reference moves on by the ticks waited.
    auto reference = ct.GetThrottleReference();
    reference.first += ticks;
    ct.SetThrottleReference(reference);
  }
  else
    ResetThrottle(s);
#else
  (void)s, (void)ticks;
#endif
}

template <typename S>
void GpuAtBoundary(S& s)
{
#if OMC_KIT_DOLPHIN_GUARD
  auto& fifo = s.GetFifo();
  if constexpr (requires { fifo.RunGpuAtFrameBoundary(); })
    fifo.RunGpuAtFrameBoundary();
#else
  (void)s;
#endif
}

// Calls whose argument lists differ between Dolphin versions, made dependent so the version a fork
// doesn't have is never compiled.
template <typename... A>
Core::State StateOf(A&... a)
{
  return Core::GetState(a...);
}
template <typename... A>
void RoundingOf(A&... a)
{
  PowerPC::RoundingModeUpdated(a...);
}

template <typename S>
bool Stopping(S& s)
{
#if OMC_KIT_DOLPHIN_GUARD
  if constexpr (requires { Core::GetState(s); })
  {
    if (Core::GetState(s) == Core::State::Stopping)
      return true;
  }
  else if (StateOf() == Core::State::Stopping)
    return true;
  return s.GetCPU().GetState() != CPU::State::Running;
#else
  (void)s;
  return Core::GetState() == Core::State::Stopping || CPU::GetState() != CPU::State::Running;
#endif
}

// Dolphin keeps one HLE hook per address, so the kit chains instead of taking a fork's: a hook already
// at `address` whose name doesn't start "OmcKit" is remembered in `forks` (address -> its HLE index),
// and the kit's slot runs it after its own (RunForkHook). The kit's own hook found there (an earlier
// PatchHooks) keeps whatever fork hook was found then. Returns the fork's index, 0 = none.
uint32_t PatchAt(Sys& s, uint32_t address, const char* name, std::map<uint32_t, uint32_t>& forks)
{
  if (const uint32_t old = HLE::GetHookByAddress(address); !old)
    forks.erase(address);
  else if (std::strncmp(HLE::GetHookNameByIndex(old), "OmcKit", 6))
    forks[address] = old;
#if OMC_KIT_DOLPHIN_GUARD
  HLE::Patch(s, address, name);
#else
  (void)s;
  HLE::Patch(address, name);
#endif
  const auto it = forks.find(address);
  return it == forks.end() ? 0 : it->second;
}

// The fork's hook, from a kit slot. With no guard at hand (a direct OnStartSlot(slot) call) one is made
// here: on the CPU thread that costs nothing.
#if OMC_KIT_DOLPHIN_GUARD
void RunForkHook(const Core::CPUThreadGuard* guard, uint32_t pc, uint32_t index)
{
  if (guard)
    return HLE::Execute(*guard, pc, index);
  Core::CPUThreadGuard own(TheSystem());
  HLE::Execute(own, pc, index);
}
#else
void RunForkHook(const void*, uint32_t pc, uint32_t index)
{
  HLE::Execute(pc, index);  // the pre-2023 HLE: no guard argument
}
#endif

constexpr auto POLL = std::chrono::microseconds(500);
constexpr uint8_t MAX_PREDICTION = 7;

// $OMC_KIT_LOG=1: one line on stderr for each first (module chosen, hooks in, first boundary, each
// hook's first call, every change of At). $OMC_KIT_SELFTEST=<mode>: run SelfTest once the game has
// been loaded for 300 boundaries and print it. For a fork's first bring-up; silent otherwise.
bool Logging()
{
  static const bool on = std::getenv("OMC_KIT_LOG") != nullptr;
  return on;
}
template <typename... A>
void Say(const char* format, A... a)
{
  if (!Logging())
    return;
  std::fprintf(stderr, "[omc-kit] ");
  std::fprintf(stderr, format, a...);
  std::fprintf(stderr, "\n");
  std::fflush(stderr);
}
const char* AtName(At at)
{
  return at == At::Outside ? "Outside" : at == At::Holding ? "Holding" : "Frame";
}

// ---- the kit ----
class TheKit final : public Kit
{
public:
  // Everything below runs on the CPU thread unless it says otherwise.
  mutable std::recursive_mutex lock;  // around every omc_drv_* call (the poll thread is the other caller)
  omc_drv* drv = nullptr;  // boot/legacy driver retains the local admission snapshot
#if OMC_KIT_V4
  std::unique_ptr<omc_drv_v4, decltype(&omc_drv_free_v4)> group{nullptr, omc_drv_free_v4};
  detail::PeerPicks group_picks;
  std::string group_mode;
  omc_status_v4 GroupState() const
  {
    omc_status_v4 st{};
    st.struct_size = sizeof st;
    if (!group || omc_drv_get_status_v4(group.get(), &st))
      st.state = "idle";
    return st;
  }
  GroupStatus Group() const override
  {
    std::lock_guard g(lock);
    GroupStatus snapshot;
    if (group)
      snapshot.Update(GroupState());
    return snapshot;
  }
  size_t PeerPick(uint8_t id, uint8_t* out, size_t cap, bool* final) const override
  {
    std::lock_guard g(lock);
    return group_picks.Read(id, out, cap, final);
  }
#endif
  void PollDriver()
  {
#if OMC_KIT_V4
    if (group)
      return omc_drv_poll_v4(group.get(), omc_now_us());
#endif
    omc_drv_poll(drv);
  }

  void LeaveDriver()
  {
#if OMC_KIT_V4
    if (group)
      return omc_leave_v4(omc_drv_session_v4(group.get()));
#endif
    if (drv)
      omc_drv_leave(drv);
  }

  void ReleaseGroup()
  {
#if OMC_KIT_V4
    group.reset();
    group_ports = 0;
    group_picks = {};
    group_mode.clear();
#endif
  }
  std::unique_ptr<Profile> profile;
  std::string profile_for;  // the game ID it was made for
  std::string drv_profile;  // the OMC profile the driver was made with (c.profile)
  DolphinGuest guest;
  Options options;
  std::string build, data_dir, game_dir, engine_release;
  detail::RingPort ring;
  RollbackPort2 port;
  std::atomic<uint8_t> seat_match{0}, seat_driven{0};
#if OMC_KIT_V4
  std::atomic<uint8_t> group_ports{0};  // immutable remote mask while the group is active
#endif
  uint8_t prediction = 0;  // zero without a usable rollback port
  bool began = false, ended = false;
  std::atomic<bool> menu_ended{false};  // also a drop before the first rollback frame
  Pacing pacing;
  std::atomic<bool> owns_pacing{false};
  bool new_frame = false;
  uint32_t frame_us = 0;
  std::chrono::steady_clock::time_point deadline{};
  bool waiting = false;  // inside WaitFor: the boundary does nothing
  std::deque<std::pair<omc_drv_run, std::vector<uint8_t>>> queue;
  int64_t last_ran = -1;
  int32_t pending_load = -1;
  std::string note_text, evidence_warning;
  // Frozen until omc_drv_free drains this driver's worker. Attach may replace
  // options in the meantime, and teardown holds lock while it drains.
  decltype(Options::receipt) driver_receipt = nullptr;
  void* driver_receipt_ctx = nullptr;
  // OMC_REPLAY (the playback harness): the process ends once the replay's record is saved.
  bool replay_env = false, replay_saved = false;
  // Selected once before Attach and retained across launcher-to-game re-patches.
  std::unique_ptr<omc_record, decltype(&omc_record_free)> watch{nullptr, omc_record_free};
  std::atomic<bool> watching{false};  // Find and its worker must never take the driver lock
  WatchProgress progress;  // protected by lock, including the UI thread's snapshots
  mutable std::mutex pads_lock;
  PadState pads[4];
  std::vector<uint8_t> local_inputs;  // compact driver row, reused across frames
  std::optional<PadState> overrides[4];  // the module's pads in place of these (OverridePad)
  // The boundary at which Dolphin last read each port through Pad() (+1; 0 = never), and whether a port
  // the module drives but Dolphin never reads has been reported (UnreadPort).
  uint64_t polled_at[4] = {};
  uint64_t unread_since[4] = {};  // first boundary (+1) of the current unread stretch; 0 = being read
  bool unread_said[4] = {};
  std::atomic<bool> polling{false};
  std::thread poller;
  // Hooks by slot: index into the profile's Hooks(), or the boundary.
  static constexpr int BOUNDARY = -2;
  int start_slot[OMC_KIT_START_SLOTS];
  int replace_slot[OMC_KIT_REPLACE_SLOTS];
  // The fork's own hook at each slot's address (HLE index, 0 = none), run after the kit's.
  uint32_t start_chain[OMC_KIT_START_SLOTS] = {}, replace_chain[OMC_KIT_REPLACE_SLOTS] = {};
  uint32_t start_at[OMC_KIT_START_SLOTS] = {}, replace_at[OMC_KIT_REPLACE_SLOTS] = {};
  std::map<uint32_t, uint32_t> fork_hooks;
  bool in_fork_boundary = false;  // the fork's hook, chained after the kit's boundary, is running
  std::vector<HookSpec> hooks;

  TheKit()
  {
    std::fill(std::begin(start_slot), std::end(start_slot), -1);
    std::fill(std::begin(replace_slot), std::end(replace_slot), -1);
  }
  // A fork that never calls Detach: the poll thread must not outlive the kit (std::terminate at exit).
  ~TheKit()
  {
    polling = false;
    if (poller.joinable())
      poller.join();
  }

  // ---- Kit, for the module ----
  bool InMatch() const override
  {
    std::lock_guard g(lock);
#if OMC_KIT_V4
    if (group)
      return !Done();
#endif
    if (!drv)
      return false;
    omc_drv_status st;
    omc_drv_get_status(drv, &st);
    return strcmp(st.state, "idle") && strcmp(st.state, "over");
  }
  bool Host() const override
  {
    std::lock_guard g(lock);
#if OMC_KIT_V4
    if (group)
      return GroupState().local_peer == 0;
#endif
    if (!drv)
      return false;
    omc_drv_status st;
    omc_drv_get_status(drv, &st);
    return st.host != 0;
  }
  bool WaitFor(const std::function<bool()>& ready) override
  {
    Sys& s = TheSystem();
    bool held = false;
    const bool was = std::exchange(waiting, true);
    while (!ready())
    {
      held = true;
      if (!Feed() || Stopping(s))
        break;
      std::this_thread::sleep_for(POLL);
    }
    waiting = was;
    if (held)
      ResetThrottle(s);
    return ready();
  }
  void Note(const char* what, const std::string& text) override
  {
    std::lock_guard g(pads_lock);
    if (text != note_text)
      Say("%s: %s", what ? what : "note", text.c_str());
    if (what && !strcmp(what, "meeting"))
      evidence_warning.clear();
    if (what && !strcmp(what, "evidence-error"))
    {
      evidence_warning = text;
      OSD::AddMessage(text, OSD::Duration::VERY_LONG, OSD::Color::YELLOW);
    }
    // Asynchronous path notifications are diagnostics, not match status.
    if (!what || (strcmp(what, "record") && strcmp(what, "receipt") && strcmp(what, "journal")))
      note_text = text;
  }
  std::string Mode() const override
  {
    std::lock_guard g(lock);
#if OMC_KIT_V4
    if (group)
      return group_mode;
#endif
    if (!drv)
      return "";
    omc_drv_status st;
    omc_drv_get_status(drv, &st);
    return st.peer.mode ? st.peer.mode : "";
  }
  std::string Offered() const override
  {
    std::lock_guard g(lock);
#if OMC_KIT_V4
    if (group)
      return group_mode;
#endif
    return drv ? omc_drv_modes(drv) : "";
  }
  std::string TestMode(const char* requested) const
  {
    if (requested && *requested)
      return requested;
    if (const auto agreed = Mode(); !agreed.empty())
      return agreed;
    const auto offered = Offered();
    return offered.empty() ? "1v1" : offered.substr(0, offered.find(','));
  }
  std::string TheirName() const override
  {
    std::lock_guard g(lock);
#if OMC_KIT_V4
    if (group)
    {
      const auto snapshot = Group();
      std::string names;
      for (int i = 0; i < snapshot.roster.n_peers; ++i)
        if (i != snapshot.local && !snapshot.peers[i].name.empty())
          names += (names.empty() ? "" : ", ") + snapshot.peers[i].name;
      return names;
    }
#endif
    if (!drv)
      return "";
    omc_drv_status st;
    omc_drv_get_status(drv, &st);
    return st.peer.name ? st.peer.name : "";
  }
  void Show(const std::string& text) override
  {
    OSD::AddMessage(text, OSD::Duration::VERY_LONG, OSD::Color::YELLOW);
    Note("rules", text);
  }
  int64_t Ticks() const override { return TicksOf(TheSystem()); }
  void SkipOnSchedule(int64_t ticks) override { SkipTicks(TheSystem(), ticks); }
  void FlushGpu() override { GpuAtBoundary(TheSystem()); }
  void Leave(const std::string& why) override
  {
    Note("left", why);
    std::lock_guard g(lock);
    if (watch && !progress.Done())
    {
      progress.phase = WatchPhase::Error;
      progress.reason = why;
    }
    LeaveDriver();
  }
  PadState HostPad(int p) const override
  {
    std::lock_guard g(pads_lock);
    return p >= 0 && p < 4 ? pads[p] : PadState{};
  }
  uint8_t LocalPorts() const override
  {
    std::lock_guard g(lock);
#if OMC_KIT_V4
    if (group)
    {
      const auto st = GroupState();
      return st.roster.port_mask[st.local_peer];
    }
#endif
    if (!drv)
      return 0;
    omc_drv_status st;
    omc_drv_get_status(drv, &st);
    return st.ports;
  }
  void KeepRegisters() override { Keep(Ppc(TheSystem()), &kept); }
  void PutBackRegisters() override { PutBack(kept, Ppc(TheSystem())); }
  bool SharedPicks() const override
  {
    std::lock_guard g(lock);
#if OMC_KIT_V4
    if (group)
      return GroupState().shared_picks != 0;
#endif
    return omc_drv_shared_picks(drv) != 0;
  }
  bool SendPick(const uint8_t* picks, size_t len) override
  {
    std::lock_guard g(lock);
#if OMC_KIT_V4
    if (group)
      return !omc_select_v4(omc_drv_session_v4(group.get()), picks, len);
#endif
    return drv && omc_drv_select(drv, picks, len) == 0;
  }
  size_t TheirPick(uint8_t* out, size_t cap, bool* final) const override
  {
    std::lock_guard g(lock);
#if OMC_KIT_V4
    if (group)
    {
      const auto st = GroupState();
      return PeerPick(st.roster.n_peers == 2 ? 1 - st.local_peer : OMC_NO_PEER, out, cap, final);
    }
#endif
    int committed = 0;
    const size_t n = drv ? omc_drv_their_pick(drv, out, cap, &committed) : 0;
    if (final)
      *final = n && committed;
    return n;
  }
  Stats DriverStats() const override
  {
    Stats out{};
    std::lock_guard g(lock);
#if OMC_KIT_V4
    if (group)
    {
      const auto st = GroupState();
      return {st.stats.frame, st.stats.confirmed, st.stats.wrong_frames};
    }
#endif
    if (!drv)
      return out;
    omc_drv_status st;
    omc_drv_get_status(drv, &st);
    out.frame = st.stats.frame, out.confirmed = st.stats.confirmed;
    out.wrong_frames = st.stats.wrong_frames;
    return out;
  }
  void OverridePad(int p, const PadState* pad) override
  {
    if (p < 0 || p >= 4)
      return;
    bool unread = false;
    {
      std::lock_guard g(pads_lock);
      if (pad)
        overrides[p] = *pad;
      else
        overrides[p].reset(), unread_since[p] = 0;
      unread = pad && UnreadPort(p);
    }
    if (unread)  // after the lock: Note takes it
    {
      const std::string text = "Port " + std::to_string(p + 1) +
                               " must be a Standard Controller for the second player: set it in "
                               "Controllers (the GameCube adapter only reads a pad plugged into it).";
      OSD::AddMessage(text, OSD::Duration::VERY_LONG, OSD::Color::RED);
      Note("port", text);
    }
  }
  // A port the module puts a pad on that Dolphin isn't reading (its device is None, or a GameCube
  // adapter with nothing in that slot, so SI never calls Pad() for it): the module's pad can't reach
  // the game, and its menus wait for a player who never shows. Said once per port, once the game has
  // run a while and Dolphin reads some other port, and only after the port has gone unread for 600
  // boundaries (about 10 s) in a row, so a fork that changes the port's device itself (Dolphin takes
  // a second or more to swap it) isn't told off mid-swap. Under pads_lock.
  bool UnreadPort(int p)
  {
    if (unread_said[p] || loaded_boundaries < 300)
      return false;
    const uint64_t now = boundaries + 1;
    bool others = false;
    for (int q = 0; q < 4; ++q)
      others = others || (q != p && polled_at[q] && now - polled_at[q] < 60);
    if (!others || (polled_at[p] && now - polled_at[p] < 120))
    {
      unread_since[p] = 0;
      return false;
    }
    if (!unread_since[p])
      unread_since[p] = now;
    if (now - unread_since[p] < 600)
      return false;
    return unread_said[p] = true;
  }
  void ClearOverrides()
  {
    std::lock_guard g(pads_lock);
    for (std::optional<PadState>& o : overrides)
      o.reset();
  }

  // ---- the driver's callbacks ----
  static Profile* P(void* ctx) { return static_cast<TheKit*>(ctx)->profile.get(); }
  static omc_drv_host HostCallbacks(TheKit* k)
  {
    omc_drv_host h{};
    h.size = sizeof h;
    h.ctx = k;
    h.picks = [](void* c, uint8_t* out, size_t cap) { return P(c)->Picks(out, cap); };
    h.setup = [](void* c, const uint8_t* m, size_t ml, const uint8_t* t, size_t tl, uint8_t* out,
                 size_t cap) { return P(c)->Setup(m, ml, t, tl, out, cap); };
    h.load = [](void* c, const uint8_t* setup, size_t len) { return P(c)->Load(setup, len); };
    h.hash = [](void* c) { return P(c)->Hash(); };
    h.over = [](void* c, uint32_t frame, omc_result* out) { return P(c)->Over(frame, out); };
    h.note = [](void* c, const char* what, const char* text) {
      TheKit* t = static_cast<TheKit*>(c);
      t->Note(what, text ? text : "");
      if (t->watch)
      {
        if (what && !strcmp(what, "over"))
          t->menu_ended = true;
        return;  // no online menu events or harness exit
      }
      if (what && t->profile)
      {
        if (t->profile->game_owned && !strcmp(what, "over"))
          t->menu_ended = true;
        omc_drv_status status{};
        if (!strcmp(what, "connected") && t->drv)
          omc_drv_get_status(t->drv, &status);
        detail::DriverNote(what, text ? text : "", t->profile->game_owned, status,
                           t->profile->menu_setup);
      }
      if (!t->replay_env || !what)
        return;
      if (!strcmp(what, "record"))
        t->replay_saved = true;
      // HARNESS.md: the adapter exits 0 once the replay ran (its record is saved), else it failed. Dolphin
      // has no headless quit every fork shares, so the kit ends the process here (Options::replay_exit).
      if (!strcmp(what, "over") && t->options.replay_exit)
      {
        std::fflush(nullptr);
        std::_Exit(t->replay_saved ? 0 : 1);
      }
    };
    h.data_dir = k->data_dir.empty() ? nullptr : k->data_dir.c_str();
    h.start = [](void* c, const uint8_t* setup, size_t len) { return P(c)->Start(setup, len); };
    h.barrier = [](void* c, uint8_t* out, size_t cap, size_t* len) {
      return P(c)->Barrier(out, cap, len);
    };
    h.proof = [](void* c, uint32_t frame, uint8_t* out, size_t cap) {
      return P(c)->Proof(static_cast<TheKit*>(c)->guest, frame, out, cap);
    };
    k->driver_receipt = k->options.receipt;
    k->driver_receipt_ctx = k->options.receipt_ctx;
    if (k->driver_receipt)
      h.receipt = [](void* c, const uint8_t* bytes, size_t len) {
        TheKit* t = static_cast<TheKit*>(c);
        t->driver_receipt(t->driver_receipt_ctx, bytes, len);
      };
    return h;
  }

#if OMC_KIT_V4
  omc_drv_host_v4 GroupCallbacks()
  {
    omc_drv_host_v4 h{};
    h.struct_size = sizeof h;
    h.ctx = this;
    h.picks = [](void* ctx, uint8_t* out, size_t cap, size_t* len) {
      *len = P(ctx)->Picks(out, cap);
      return *len ? 1 : 0;
    };
    h.setup = [](void* ctx, const omc_roster_v4* roster, const omc_pick_v4* picks,
                 size_t n, uint8_t* out, size_t cap) {
      return P(ctx)->SetupGroup(*roster, picks, n, out, cap);
    };
    h.load = [](void* ctx, const uint8_t* data, size_t len) {
      TheKit& k = *static_cast<TheKit*>(ctx);
      const int result = P(ctx)->Load(data, len);
      if (!result && P(ctx)->game_owned)
        detail::GroupNote(k.GroupState(), k.TheirName(), &P(ctx)->menu_setup);
      return result;
    };
    h.barrier = [](void* ctx, uint8_t* data, size_t cap, size_t* len) {
      return P(ctx)->Barrier(data, cap, len);
    };
    h.start = [](void* ctx, const uint8_t* data, size_t len) { return P(ctx)->Start(data, len); };
    h.hash = [](void* ctx) { return P(ctx)->Hash(); };
    h.over = [](void* ctx, uint32_t frame, omc_result_v4* out) {
      return P(ctx)->OverGroup(frame, static_cast<TheKit*>(ctx)->GroupState().roster, out);
    };
    h.event = [](void* ctx, const omc_event_v4* event) {
      TheKit& k = *static_cast<TheKit*>(ctx);
      k.group_picks.Receive(*event);
      if (P(ctx)->game_owned &&
          (event->type == OMC_CONNECTED || event->type == OMC_PROPOSAL ||
           event->type == OMC_PEER_READY_V4 || event->type == OMC_START ||
           event->type == OMC_PEER_LINK_V4))
      {
        const auto state = k.GroupState();
        if (strcmp(state.state, "meeting") && strcmp(state.state, "over"))
          detail::GroupNote(state, k.TheirName(), nullptr);
      }
      if (event->type == OMC_RESULT || event->type == OMC_VOID_ALL_V4 ||
          event->type == OMC_LEFT || event->type == OMC_REJECTED)
      {
        k.group_ports = 0;
        k.menu_ended = true;
        detail::DriverNote("over", event->text ? event->text : "", P(ctx)->game_owned, {},
                           P(ctx)->menu_setup);
      }
    };
    if (driver_receipt)
      h.receipt = [](void* ctx, const void* bytes, size_t len) {
        auto& k = *static_cast<TheKit*>(ctx);
        k.driver_receipt(k.driver_receipt_ctx, static_cast<const uint8_t*>(bytes), len);
      };
    return h;
  }
#endif

  void SetPort(const RollbackPort2& p)
  {
    // A ring needs two spare states. Rebuild an idle driver on the CPU thread
    // just as Attach does when another part of its configuration changes.
    const int depth = p.max_states > 0 ? std::clamp<int>(p.max_states - 2, 0, MAX_PREDICTION) :
                                         MAX_PREDICTION;
    const uint8_t limit = p.save && p.load ? uint8_t(depth) : 0;
    if (drv && prediction != limit)
      profile_for.clear();
    prediction = limit;
    port = p;
  }

  void EndPort()
  {
    if (began && !watch && prediction && port.end)
      port.end(port.ctx);
    began = false;
  }

  // A menu selection can be abandoned before a core exists to call Detach.
  void ClearPendingWatch()
  {
    if (!polling && !drv)
    {
      watching = false;
      watch.reset();
      progress = {};
    }
  }

  // The running game picks the module, and the module makes the driver. CPU thread (boot).
  void Choose(Sys& s)
  {
    const std::string game = SConfig::GetInstance().GetGameID();
    if (profile && profile_for == game)
      return;
    std::lock_guard g(lock);
    if (owns_pacing.exchange(false))
      ResetThrottle(s);
    EndPort();
    new_frame = false;
    queue.clear(), pending_load = -1, last_ran = -1;
    ReleaseGroup();
    if (drv)
      omc_drv_free(drv), drv = nullptr;
    profile.reset();
    menu_ended = false;
    ClearOverrides();
    hooks.clear();
    for (int i = 0; i < omc_kit_profile_count; ++i)
    {
      std::unique_ptr<Profile> p(omc_kit_profiles[i].make());
      p->kit = this, p->guest = &guest;
      if (p->Plays(game, guest))
      {
        profile = std::move(p);
        break;
      }
    }
    profile_for = game;
    if (!profile || (watch && progress.Done()))
      return;
    omc_drv_config c{};
    c.size = sizeof c;
    profile->Configure(&c);
    c.watch = watch.get();
    c.export_replays = 1;
    c.migrate_udp = options.migrate_udp;
    c.profile = c.profile ? c.profile : profile->Name();
    drv_profile = c.profile;
    c.build = build.c_str();
    if (!game_dir.empty())
      c.game_dir = game_dir.c_str();
    c.max_prediction = watch ? 0 : prediction;
    pad_bytes = c.pad_bytes;
    local_players = c.local_players ? c.local_players : 1;
    frame_us = c.frame_us ? c.frame_us : 16683;
    if (pacing.Configure(options, c))
      std::fprintf(stderr, "[omc-kit] Kit pacing disabled: fork has not set honours_pacing. "
                           "The fork keeps its limiter.\n");
    c.fingerprint_rules = profile->FingerprintRules();
    if (options.engine_release)
      c.engine_release = engine_release.c_str();
    omc_drv_host h = HostCallbacks(this);
    if (!watch && !replay_env)
      h.archive = options.archive;
#ifdef OMC_KIT_TWO_SEAT
    if (!watch && TwoSeats::enabled)
    {
      options.app_pad = TwoSeats::Read;
      h.receipt = nullptr;
      h.archive = nullptr;
      h.over = [](void* ctx, uint32_t f, omc_result* out) { return f >= 3720 ? 1 : P(ctx)->Over(f, out); };
    }
#endif
    const char* why = nullptr;
    drv = omc_drv_new(&c, &h, &why);
#ifdef OMC_KIT_TWO_SEAT
    if (drv && !watch && TwoSeats::enabled)
      omc_drv_set_delay(drv, 0);
#endif
    fp_hex = drv ? omc_drv_fingerprint(drv) : "";
    if (!drv)
    {
      if (watch)
        progress = {WatchPhase::Error, 0, 0, why ? why : "This game can't play the replay."};
      Note("refused", std::string("OMC: ") + (why ? why : "the driver refused this game"));
      return;
    }
    if (profile->OfferSharedPicks())
      omc_drv_offer_shared_picks(drv);
    hooks = profile->Hooks();
    (void)s;
  }

  // ---- the driver, fed from the CPU thread ----
  // One omc_drv_frame: this computer's pads in, the plan's frames into the queue (nothing the driver
  // hands out is dropped, whoever called). False: no match any more.
  bool Feed()
  {
    std::lock_guard g(lock);
    if (!drv)
      return false;
    const uint8_t* mine = nullptr;
    if (!watch && profile)
    {
      // SETUP assigns game ports. Before it arrives a profile may still sample its local controls.
      const int count = std::popcount(LocalPorts());
      local_inputs.resize(size_t(count ? count : local_players) * pad_bytes);
      if (profile->LocalPads(guest, local_inputs.data(), local_inputs.size()))
        mine = local_inputs.data();
    }
    const omc_drv_plan* plan;
    size_t bytes = size_t(pad_bytes) * OMC_MAX_PORTS;
#if OMC_KIT_V4
    if (group)
    {
      bytes = size_t(pad_bytes) * GroupState().roster.n_ports;
      plan = omc_drv_frame_v4(group.get(), omc_now_us(), mine, mine ? local_inputs.size() : 0);
    }
    else
#endif
      plan = omc_drv_frame(drv, mine);
    if (!plan)
      return false;
    // WaitFor may feed several corrections before the next boundary. Restore
    // only the earliest one. A frame still queued has not run or been saved yet.
    if (plan->load >= 0 && (pending_load < 0 || plan->load < pending_load) &&
        (queue.empty() || uint32_t(plan->load) < queue.front().first.frame))
      pending_load = plan->load;
    // Keep the union in frame order, with the newest inputs for overlapping
    // rows. A second load assumes its target was saved by the first plan.
    for (int i = 0; i < plan->n; ++i)
    {
      const auto& run = plan->run[i];
      auto at = std::lower_bound(queue.begin(), queue.end(), run.frame,
                                 [](const auto& row, uint32_t f) { return row.first.frame < f; });
      if (at != queue.end() && at->first.frame == run.frame)
      {
        const bool save = at->first.save || run.save;
        at->first = run;
        at->first.save = save;
        at->second.assign(run.inputs, run.inputs + bytes);
      }
      else
        queue.emplace(at, run, std::vector<uint8_t>(run.inputs, run.inputs + bytes));
    }
    return plan->active && !Done();
  }
  bool Done() const
  {
#if OMC_KIT_V4
    if (group)
    {
      const auto st = GroupState();
      return !strcmp(st.state, "over") || !strcmp(st.state, "idle");
    }
#endif
    omc_drv_status st;
    omc_drv_get_status(drv, &st);
    return !strcmp(st.state, "over") || !strcmp(st.state, "idle");
  }
  bool Playing() const
  {
#if OMC_KIT_V4
    if (group)
      return !strcmp(GroupState().state, "playing");
#endif
    omc_drv_status st;
    omc_drv_get_status(drv, &st);
    return !strcmp(st.state, "playing");
  }

  // ---- the frame boundary ----
  uint64_t boundaries = 0, loaded_boundaries = 0;
  int last_at = -1;
  bool self_tested = false;
  std::vector<uint64_t> hook_calls;
  void Boundary()
  {
    if (profile && !waiting && boundaries++ == 0)
      Say("first frame boundary (game loaded: %s)", profile->Loaded(guest) ? "yes" : "not yet");
    if (!profile || !drv || waiting)
      return;
    if (!profile->Loaded(guest))
    {
      ClearOverrides();  // the game code went away: no way-out pad left held for when it's back
      return;
    }
    if (loaded_boundaries++ == 0)
      Say("game code loaded at boundary %llu", (unsigned long long)boundaries);
    if (const char* mode = std::getenv("OMC_KIT_SELFTEST"); mode && !self_tested && loaded_boundaries >= 300)
    {
      self_tested = true;
      const std::string selected = TestMode(mode);
      const std::string r = SelfTest(selected.c_str());
      std::fprintf(stderr, "[omc-kit] SelfTest(%s): %s%s", selected.c_str(),
                   r.empty() ? "clean" : "\n", r.c_str());
      if (r.empty())
        std::fprintf(stderr, "\n");
      std::fflush(stderr);
    }
    Sys& s = TheSystem();
    if (!replace_patched)
      PatchReplace(s);
#ifdef OMC_KIT_TWO_SEAT
    if (!watch && TwoSeats::enabled)
      TwoSeats::Step(guest, last_ran);
#endif
    if (last_ran >= 0)
    {
      int32_t adjustment = 0;
      {
        std::lock_guard g(lock);
#if OMC_KIT_V4
        if (group)
        {
          omc_drv_after_v4(group.get(), uint32_t(last_ran));
          if (new_frame)
            adjustment = omc_take_pacing_us_at_v4(omc_drv_session_v4(group.get()), omc_now_us());
        }
        else
#endif
        {
          omc_drv_after(drv, uint32_t(last_ran));
          if (new_frame)
            adjustment = omc_drv_take_pacing_us(drv);
        }
        last_ran = -1;
      }
      // Leave the network thread free. Never charge a sleep to replay or normal CPU cost.
      if (new_frame)
      {
        deadline += std::chrono::microseconds(int64_t(frame_us) + adjustment);
        const auto now = std::chrono::steady_clock::now();
        if (now < deadline)
          std::this_thread::sleep_until(deadline);
        else
          deadline = now;  // never catch up after a missed deadline
        new_frame = false;
      }
    }
    CheckEnded();
    if (watch && !InMatch())
      return;
    const At at = profile->Boundary(guest);
    if (int(at) != last_at)
      Say("Boundary() = %s at boundary %llu", AtName(at), (unsigned long long)boundaries), last_at = int(at);
    if (at == At::Outside)
    {
      Feed();  // meeting and picks go on while the game is in its menus
      return;
    }
    if (at == At::Holding)
    {
      // Hold the start (countdown) until both sides are ready; then it runs on the module's pads.
      bool playing;
      {
        std::lock_guard g(lock);
        playing = Playing();
        PollDriver();
      }
      if (!playing)
        WaitFor([this] {
          std::lock_guard g(lock);
          return Playing() || Done();
        });
      return;
    }
    // At::Frame: the next frame takes the plan's inputs.
    if (!began)
    {
      began = true, ended = false;
      {
        std::lock_guard g(lock);
        owns_pacing = pacing.Owns(
#if OMC_KIT_V4
            group ||
#endif
            omc_drv_session(drv) != nullptr);
      }
      if (owns_pacing)
        deadline = std::chrono::steady_clock::now();
      if (!watch && prediction && port.begin)
        port.begin(port.ctx, prediction);
    }
    bool held = false;
    while (queue.empty() && pending_load < 0)
    {
      if (!Feed())
      {
        CheckEnded();
        return;
      }
      if (!queue.empty() || pending_load >= 0)
        break;
      if (Stopping(s))
        return;
      held = true;
      std::this_thread::sleep_for(POLL);
    }
    if (held)
    {
      ResetThrottle(s);
      deadline = std::chrono::steady_clock::now();
    }
    if (pending_load >= 0)
    {
      const uint32_t frame = uint32_t(pending_load);
      pending_load = -1;
      if (!prediction || !detail::LoadAtBoundary(port, frame))
      {
        Leave("This build could not go back to an earlier frame");
        CheckEnded();
        return;
      }
      profile->Restored(frame);
      if (port.reset_pacing)
        port.reset_pacing(port.ctx);
    }
    if (queue.empty())
      return;
    auto [run, inputs] = std::move(queue.front());
    queue.pop_front();
    if (run.save && prediction && port.save)
    {
      auto& ppc = Ppc(s);
      ppc.pc = ppc.npc = profile->BoundaryAddress();
      port.save(port.ctx, run.frame);
      profile->Saved(run.frame);
    }
    if (!watch && prediction && port.resimulating)
      port.resimulating(port.ctx, run.rolling_back != 0);
    if (!watch && prediction && port.step)
      port.step(port.ctx, run.frame);
    const uint32_t expected = profile->NextFrame(guest);
    if (watch && expected != run.frame)
    {
      Leave("Replay stopped at frame " + std::to_string(run.frame) + ". The game is at frame " +
            std::to_string(expected) + ".");
      CheckEnded();
      return;
    }
    if (expected != run.frame)
      Note("frame", "OMC: the game is at frame " + std::to_string(expected) + ", the plan at " +
                        std::to_string(run.frame));
    profile->SetInputs(guest, run.frame, inputs.data(), run.rolling_back != 0);
    new_frame = owns_pacing && !run.rolling_back;
    last_ran = run.frame;
  }

  uint16_t pad_bytes = 0;
  uint8_t local_players = 1;

  std::string fp_hex;  // the driver's snapshot, for diagnostics and playback

  // Attach can invalidate a driver made during boot. Pad rebuilds it on the CPU thread.
  bool Ready() const { return !watch && drv && !profile_for.empty(); }

  Admission Keys() const
  {
    return Ready() ? Admission{drv_profile, fp_hex, omc_drv_engine_release(drv)} : Admission{};
  }

  void CheckEnded()
  {
    // In-game menus may already have loaded a setup when a link
    // ends before rollback begins. Retire it on the CPU even on immediate requeue.
    const bool menu_end = menu_ended.exchange(false);
    if (!menu_end && (!began || ended))
      return;
    std::string reason;
    {
      std::lock_guard g(lock);
      if (!drv)
        return;
      omc_drv_status st{};
#if OMC_KIT_V4
      if (group)
      {
        const auto state = GroupState();
        st.state = state.state;
        st.over = state.reason;
      }
      else
#endif
        omc_drv_get_status(drv, &st);
      if (!menu_end && strcmp(st.state, "over") && strcmp(st.state, "idle"))
        return;
      if (watch)
        progress = WatchStatus();  // Keep the final result if Choose replaces the driver before Detach.
      if (st.over)
        reason = st.over;  // requeue can release the session before the callbacks run
    }
    ended = true;
    if (owns_pacing.exchange(false))
      ResetThrottle(TheSystem());
    new_frame = false;
    queue.clear(), pending_load = -1, last_ran = -1;
    EndPort();
    profile->Ended(reason.c_str());
  }

  // ---- hooks ----
  void OnSlot(int index)
  {
    if (!profile)
      return;
    if (index == BOUNDARY)
      return Boundary();
    if (index < 0)
      return;
    if (!profile->Loaded(guest))
      return;
    Sys& s = TheSystem();
    auto& ppc = Ppc(s);
    const HookSpec& h = hooks[size_t(index)];
    if (h.replace)
      ppc.npc = h.address + 4;
    Cpu cpu{reinterpret_cast<uint32_t*>(ppc.gpr), &ppc.pc, &ppc.npc, &ppc.spr[SPR_LR], &ppc.spr[SPR_CTR]};
    if (hook_calls.size() < hooks.size())
      hook_calls.resize(hooks.size());
    if (hook_calls[size_t(index)]++ == 0)
      Say("hook %d (%08x%s) first call", h.id, h.address, h.replace ? ", replace" : "");
    profile->OnHook(h.id, guest, cpu);
  }

  // Start hooks at boot: they do nothing until the module's code is loaded. Replace hooks only once it
  // is (a launcher may run other code at the same address first): from the first boundary after.
  void Patch(Sys& s)
  {
    Choose(s);
    Say("PatchHooks: game %s, module %s", profile_for.c_str(), profile ? profile->Name() : "none");
    std::fill(std::begin(start_slot), std::end(start_slot), -1);
    std::fill(std::begin(replace_slot), std::end(replace_slot), -1);
    std::fill(std::begin(start_chain), std::end(start_chain), 0u);
    std::fill(std::begin(replace_chain), std::end(replace_chain), 0u);
    replace_patched = false;
    if (!profile || !drv)
      return;
    int starts = 0;
    char name[32];
    for (size_t i = 0; i < hooks.size(); ++i)
    {
      if (hooks[i].replace)
        continue;
      if (starts == OMC_KIT_START_SLOTS)
      {
        Note("refused", "OMC: the game's module has more hooks than the kit's table");
        break;
      }
      start_slot[starts] = int(i);
      snprintf(name, sizeof name, "OmcKitS%d", starts);
      PatchStart(s, starts++, hooks[i].address, name);
    }
    if (const uint32_t b = profile->BoundaryAddress(); b && starts < OMC_KIT_START_SLOTS)
    {
      start_slot[starts] = BOUNDARY;
      snprintf(name, sizeof name, "OmcKitS%d", starts);
      PatchStart(s, starts, b, name);
    }
    Say("module %s for %s: %d start hooks, boundary at %08x, fingerprint %s", profile->Name(),
        profile_for.c_str(), starts, profile->BoundaryAddress(), fp_hex.empty() ? "none" : fp_hex.c_str());
    if (!profile->BoundaryAddress())
      PatchReplace(s);  // no boundary of ours to wait for: the fork's own boundary is the module's
  }

  void PatchStart(Sys& s, int slot, uint32_t address, const char* name)
  {
    start_at[slot] = address;
    start_chain[slot] = PatchAt(s, address, name, fork_hooks);
    if (!start_chain[slot])
      return;
    Say("%08x: the fork's %s runs after the kit's", address, HLE::GetHookNameByIndex(start_chain[slot]));
    // A start slot continues at the instruction whatever npc says: a fork replace hook here would lose
    // its jump. No game module has a start hook where a fork replaces today.
    if (HLE::GetHookTypeByIndex(start_chain[slot]) == HLE::HookType::Replace)
      Note("hook", std::string("OMC: the fork's replace hook ") +
                       HLE::GetHookNameByIndex(start_chain[slot]) + " shares a start hook's address");
  }

  void PatchReplace(Sys& s)
  {
    replace_patched = true;
    std::fill(std::begin(replace_chain), std::end(replace_chain), 0u);
    int replaces = 0;
    char name[32];
    for (size_t i = 0; i < hooks.size(); ++i)
    {
      if (!hooks[i].replace)
        continue;
      if (replaces == OMC_KIT_REPLACE_SLOTS)
      {
        Note("refused", "OMC: the game's module has more hooks than the kit's table");
        break;
      }
      replace_slot[replaces] = int(i);
      snprintf(name, sizeof name, "OmcKitR%d", replaces);
      replace_at[replaces] = hooks[i].address;
      replace_chain[replaces] = PatchAt(s, hooks[i].address, name, fork_hooks);
      if (replace_chain[replaces])
        Say("%08x: the fork's %s runs after the kit's when the kit's leaves npc", hooks[i].address,
            HLE::GetHookNameByIndex(replace_chain[replaces]));
      ++replaces;
    }
    Say("%d replace hooks in", replaces);
  }
  bool replace_patched = false;

  // ---- registers kept aside (KeepRegisters) ----
  struct Registers
  {
    uint32_t gpr[32];
    uint64_t ps[32][2];
    uint8_t cr[8][8];
    uint32_t fpscr, lr, ctr;
    uint8_t xer_ca, xer_so_ov;
    uint16_t xer_stringctrl;
  } kept{};
  template <typename P>
  static void Keep(const P& ppc, Registers* out)
  {
    std::memcpy(out->gpr, ppc.gpr, sizeof out->gpr);
    for (int i = 0; i < 32; ++i)
      out->ps[i][0] = ppc.ps[i].PS0AsU64(), out->ps[i][1] = ppc.ps[i].PS1AsU64();
    static_assert(sizeof ppc.cr.fields <= sizeof out->cr);
    std::memcpy(out->cr, ppc.cr.fields, sizeof ppc.cr.fields);
    out->fpscr = ppc.fpscr.Hex;
    out->xer_ca = ppc.xer_ca, out->xer_so_ov = ppc.xer_so_ov, out->xer_stringctrl = ppc.xer_stringctrl;
    out->lr = ppc.spr[SPR_LR], out->ctr = ppc.spr[SPR_CTR];
  }
  template <typename P>
  static void PutBack(const Registers& in, P& ppc)
  {
    std::memcpy(ppc.gpr, in.gpr, sizeof in.gpr);
    for (int i = 0; i < 32; ++i)
      ppc.ps[i].SetBoth(in.ps[i][0], in.ps[i][1]);
    std::memcpy(ppc.cr.fields, in.cr, sizeof ppc.cr.fields);
    ppc.fpscr.Hex = in.fpscr;
    if constexpr (requires { PowerPC::RoundingModeUpdated(ppc); })
      PowerPC::RoundingModeUpdated(ppc);
    else
      RoundingOf();
    ppc.xer_ca = in.xer_ca, ppc.xer_so_ov = in.xer_so_ov, ppc.xer_stringctrl = in.xer_stringctrl;
    ppc.spr[SPR_LR] = in.lr, ppc.spr[SPR_CTR] = in.ctr;
  }
};

TheKit& K()
{
  static TheKit k;
  return k;
}
}  // namespace

// ---- the fork's calls ----
std::vector<std::filesystem::path> ListReplays(const std::filesystem::path& data_dir)
{
  namespace fs = std::filesystem;
  std::vector<fs::path> files;
  std::error_code ec;
  if (data_dir.empty())
    return files;
  const auto dir = fs::absolute(data_dir / "Replays", ec);
  if (ec || !fs::is_directory(fs::symlink_status(dir, ec)))
    return files;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
  {
    std::error_code error;
    if (it->path().extension() == ".omr" && fs::is_regular_file(it->symlink_status(error)))
      files.emplace_back(it->path());
  }
  std::sort(files.begin(), files.end());
  return files;
}

Launch PlayReplay(const std::filesystem::path& file)
{
  TheKit& k = K();
  std::lock_guard g(k.lock);
  if (k.polling || k.drv)
    return Launch::Error;  // never replace a running game
  k.watching = false;
  k.watch.reset();
  k.progress = {WatchPhase::Error, 0, 0, "Choose a replay file to watch."};
  std::error_code ec;
  if (!file.is_absolute() || !std::filesystem::is_regular_file(file, ec))
    return Launch::Error;
  k.progress.reason = "This replay is damaged or incomplete.";
  std::ifstream stream(file, std::ios::binary | std::ios::ate);
  const auto size = stream.tellg();
  if (size <= 0)
    return Launch::Error;
  std::vector<char> bytes(static_cast<size_t>(size));
  if (!stream.seekg(0).read(bytes.data(), size))
    return Launch::Error;
  k.watch.reset(omc_record_load(bytes.data(), bytes.size()));
  if (!k.watch)
    return Launch::Error;
  k.progress = {WatchPhase::Loading, 0, 0, {}};
  k.watching = true;
  return Launch::Watch;
}

Launch PrepareWatch(int& argc, char** argv)
{
  int flag = 0;
  for (int i = 1; i < argc; ++i)
  {
    if (std::strcmp(argv[i], "--omc-replay"))
      continue;
    if (flag || i + 1 == argc)
      return PlayReplay({});
    flag = i;
  }
  if (!flag)
  {
    TheKit& k = K();
    std::lock_guard g(k.lock);
    k.ClearPendingWatch();
    return Launch::Normal;
  }
  const std::string_view path = argv[flag + 1];
  const std::filesystem::path file(std::u8string(path.begin(), path.end()));
  for (int i = flag; i + 2 < argc; ++i)
    argv[i] = argv[i + 2];
  argc -= 2;
  argv[argc] = nullptr;
  return PlayReplay(file);
}

bool Watching()
{
  return K().watching;
}

WatchProgress WatchStatus()
{
  TheKit& k = K();
  std::lock_guard g(k.lock);
  auto out = k.progress;
  if (k.watch && k.drv)
  {
    omc_drv_status st{};
    omc_drv_get_status(k.drv, &st);
    out.frame = st.stats.frame;
    out.checkpoints = st.stats.checks_equal;
    if (!out.Done())
    {
      if (st.over)
      {
        out.phase = omc_drv_watch_complete(k.drv) ? WatchPhase::Complete : WatchPhase::Error;
        out.reason = st.over;
      }
      else if (!std::strcmp(st.state, "playing"))
        out.phase = WatchPhase::Playing;
    }
  }
  return out;
}

void UseRollbackPort(const RollbackPort& p)
{
  UseRollbackPort2(RollbackPort2{p});
}

bool UseRollbackPort2(const RollbackPort2& p)
{
  TheKit& k = K();
  std::lock_guard g(k.lock);
  if (k.began || k.InMatch())
    return false;
  k.SetPort(p);
  return true;
}

bool Install(const Options& options, const StateRing& ring)
{
  if (!ring.save || bool(ring.load) == bool(ring.load_back) ||
      (ring.load_back && !ring.slots_back) || (ring.resim_begin && !ring.resim_set))
    return false;
  TheKit& k = K();
  // Check before Bind mutates the current ring, under the same lock as Matched.
  std::lock_guard g(k.lock);
  if (k.began || k.InMatch())
    return false;
  k.ClearPendingWatch();  // Install is the live rollback boot path.
  k.SetPort(k.ring.Bind(ring));
  return Attach(options);
}

bool Attach(const Options& o)
{
  TheKit& k = K();
  {
    std::lock_guard g(k.lock);
    const char* dir = o.game_dir && *o.game_dir ? o.game_dir : std::getenv("OMC_GAME_DIR");
    const std::string game_dir = dir ? dir : "";
    const std::string release = o.engine_release ? o.engine_release : "";
    std::string data_dir = o.data_dir && *o.data_dir ? o.data_dir : File::GetUserPath(D_USER_IDX) + "Online/";
    if (!data_dir.empty() && data_dir.back() != '/')
      data_dir += '/';
    if (k.drv && (data_dir != k.data_dir || game_dir != k.game_dir || o.receipt != k.options.receipt ||
                  o.receipt_ctx != k.options.receipt_ctx || o.archive != k.options.archive ||
                  o.honours_pacing != k.options.honours_pacing || o.migrate_udp != k.options.migrate_udp ||
                  bool(o.engine_release) != bool(k.options.engine_release) || release != k.engine_release))
      k.profile_for.clear();
    k.build = o.build ? o.build : "";
    k.data_dir = std::move(data_dir);
    if (!k.watch)
      File::CreateFullPath(k.data_dir);  // the driver creates Matches/ and Replays/ underneath
    k.game_dir = game_dir;
    k.engine_release = release;
    k.options = o;
    k.options.engine_release = o.engine_release ? k.engine_release.c_str() : nullptr;
  }
  {
    const char* replay = std::getenv("OMC_REPLAY");
    k.replay_env = !k.watch && replay && *replay;  // the driver plays it from its first frame (omc_drv_new)
  }
  if (!k.polling.exchange(true) && !k.watch)
  {
    k.poller = std::thread([&k] {
      while (k.polling)
      {
        {
          std::lock_guard g(k.lock);
          if (k.drv)
            k.PollDriver();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
    });
  }
  return true;
}

bool Attached()
{
  return K().polling;
}

bool OwnsPacing()
{
  return K().owns_pacing;
}

void Detach()
{
  TheKit& k = K();
  if (k.polling.exchange(false) && k.poller.joinable())
    k.poller.join();
  std::lock_guard g(k.lock);
  k.owns_pacing = false;
  k.EndPort();
  k.SetPort({});
  k.ring = {};
  k.new_frame = false;
  k.seat_match = false;
  k.seat_driven = false;
  k.queue.clear(), k.pending_load = -1, k.last_ran = -1;
  k.ReleaseGroup();
  if (k.drv)
    omc_drv_free(k.drv), k.drv = nullptr;
  k.watching = false;
  k.watch.reset();
  k.progress = {};
  k.profile.reset();
  k.menu_ended = false;
  {
    std::lock_guard guard(detail::event_lock);
    detail::game = {};
    detail::owner = {};
  }
  k.ClearOverrides();
  k.profile_for.clear();
}

namespace GameSession
{
bool Claim()
{
  std::lock_guard guard(detail::event_lock);
  if (detail::owner.claimed || detail::owner.leave ||
      detail::game.phase != OmcKitMenu::Phase::Connected)
    return false;
  detail::owner.claimed = true;
  return true;
}

bool Owned()
{
  std::lock_guard guard(detail::event_lock);
  return detail::owner.claimed;
}

bool Active()
{
  std::lock_guard guard(detail::event_lock);
  return detail::owner.claimed && !detail::owner.finished &&
         detail::game.phase == OmcKitMenu::Phase::Connected;
}

std::optional<OmcKitMenu::Status> Read()
{
  std::lock_guard guard(detail::event_lock);
  if (!detail::owner.claimed)
    return std::nullopt;
  return detail::owner.finished ? *detail::owner.finished : detail::game;
}

void Release()
{
  std::lock_guard guard(detail::event_lock);
  auto& owner = detail::owner;
  if (!owner.claimed)
    return;
  owner.claimed = false;
  owner.leave = !owner.finished && detail::game.phase == OmcKitMenu::Phase::Connected;
  owner.finished.reset();
}

bool Service()
{
  {
    std::lock_guard guard(detail::event_lock);
    if (!detail::owner.leave)
      return detail::owner.claimed;
  }
  // Serialize the recheck with meeting/over/detach. Never hold event_lock
  // across leave, which can synchronously report the end through DriverNote.
  TheKit& k = K();
  std::lock_guard g(k.lock);
  {
    std::lock_guard guard(detail::event_lock);
    if (!detail::owner.leave)
      return detail::owner.claimed;
  }
  k.LeaveDriver();
  std::lock_guard guard(detail::event_lock);
  detail::owner.leave = false;
  return false;
}
}  // namespace GameSession

void PatchHooks(Core::System& system)
{
#if OMC_KIT_DOLPHIN_GUARD
  K().Patch(system);
#else
  (void)system;
  K().Patch(TheSystem());
#endif
}

void FrameBoundary()
{
  if (!K().in_fork_boundary)
    K().OnSlot(TheKit::BOUNDARY);
}

namespace
{
// A slot: the kit's hook, then the fork's that was at the same address (PatchAt).
template <typename G>
void StartSlot(int slot, G guard)
{
  if (slot < 0 || slot >= OMC_KIT_START_SLOTS)
    return;
  TheKit& k = K();
  const uint32_t fork = k.start_chain[slot], at = k.start_at[slot];
  const bool boundary = k.start_slot[slot] == TheKit::BOUNDARY;
  k.OnSlot(k.start_slot[slot]);
  if (!fork)
    return;
  // A fork boundary hook written for the old order still calls FrameBoundary(): the kit's already ran.
  const bool was = std::exchange(k.in_fork_boundary, boundary);
  RunForkHook(guard, at, fork);
  k.in_fork_boundary = was;
}
template <typename G>
void ReplaceSlot(int slot, G guard)
{
  if (slot < 0 || slot >= OMC_KIT_REPLACE_SLOTS)
    return;
  TheKit& k = K();
  const uint32_t fork = k.replace_chain[slot], at = k.replace_at[slot];
  auto& ppc = Ppc(TheSystem());
  if (fork)
    ppc.npc = at + 4;  // the kit's default for a replace hook; anything else is the kit's jump
  k.OnSlot(k.replace_slot[slot]);
  if (fork && ppc.npc == at + 4)
    RunForkHook(guard, at, fork);
}
}  // namespace

#if OMC_KIT_DOLPHIN_GUARD
void OnStartSlot(int slot, const Core::CPUThreadGuard& guard)
{
  StartSlot(slot, &guard);
}
void OnReplaceSlot(int slot, const Core::CPUThreadGuard& guard)
{
  ReplaceSlot(slot, &guard);
}
using NoGuard = const Core::CPUThreadGuard*;
#else
using NoGuard = const void*;
#endif
void OnStartSlot(int slot)
{
  StartSlot(slot, NoGuard{});
}
void OnReplaceSlot(int slot)
{
  ReplaceSlot(slot, NoGuard{});
}

namespace detail
{
// SI must never wait for the driver's mutex or inspect the UI's mutable search.
uint8_t RemoteSeatMask()
{
  TheKit& k = K();
  const uint8_t driven = k.seat_driven.exchange(0);
#if OMC_KIT_V4
  if (const uint8_t mask = k.group_ports.load())
    return mask;
#endif
  std::unique_lock lock(k.lock, std::try_to_lock);
  if (!lock)
    return k.seat_match | driven;
#if OMC_KIT_V4
  if (k.group)
    return k.group_ports;
#endif
  // Legacy singles need the other menu pad before setup.
  return k.seat_match = driven | ((OmcKitFind::Searching() || (k.drv && !k.Done())) ? 2 : 0);
}
}  // namespace detail

bool Pad(int port, GCPadStatus* status)
{
  if (!status || port < 0 || port >= 4)
    return false;
  TheKit& k = K();
  // A game a launcher boots (P+'s loader) gets its game ID after Dolphin patched the loader, and
  // Dolphin doesn't patch again: the pad path (CPU thread) notices the new game and installs its hooks.
  // Only on the CPU thread (where Dolphin reads pads for SI): patching and remaking the driver from
  // another thread would race the JIT. A fork that reads pads elsewhere gets the new game's hooks at
  // Dolphin's next re-patch instead.
  if (port == 0 && k.polling && Core::IsCPUThread())
  {
    if (const std::string id = SConfig::GetInstance().GetGameID(); id != k.profile_for)
      k.Patch(TheSystem());
  }
#ifdef OMC_KIT_TEST_EMBED_FOCUS
  // windows_embed.py sends X to the game window. Sample on the SI thread:
  // the input gate is thread-local, and an app pad would bypass Dolphin's mapping.
  if (port == 0 && Core::IsCPUThread() && Logging() && std::getenv("OMC_KIT_TEST_EMBED_FOCUS"))
  {
    static unsigned polls = 0;
    if (++polls % 12 == 0)
      Say("embed probe focus=%d gate=%d connected=%d mapped=%d", int(Host_RendererHasFocus()),
          int(ControlReference::GetInputGate()), int(status->isConnected),
          int((status->button & PAD_BUTTON_A) != 0));
  }
#endif
  // The YouGame app's controller on this port, when it has one: in place of the fork's pad, before
  // the pad is recorded below, so the app's pad is this computer's input. No pad there: the fork's stays.
  const bool watching = Watching();
  if (watching)
  {
    *status = {};
    status->stickX = status->stickY = status->substickX = status->substickY = 128;
    status->isConnected = true;  // neutral unless the profile is driving this menu
  }
  else if (GCPadStatus app; k.options.app_pad && k.options.app_pad(port, &app))
    *status = app;
  {
    std::lock_guard g(k.pads_lock);
    PadState& p = k.pads[port];
    p.button = status->button;
    p.stick_x = status->stickX, p.stick_y = status->stickY;
    p.substick_x = status->substickX, p.substick_y = status->substickY;
    p.trigger_l = status->triggerLeft, p.trigger_r = status->triggerRight;
    p.analog_a = status->analogA, p.analog_b = status->analogB;
    p.connected = status->isConnected;
    k.polled_at[port] = k.boundaries + 1;
    // A menu the module drives: its pad in place of this one (recorded above all the same).
    if (const std::optional<PadState>& o = k.overrides[port])
    {
      k.seat_driven.fetch_or(uint8_t(1u << port));
      status->button = o->button;
      status->stickX = o->stick_x, status->stickY = o->stick_y;
      status->substickX = o->substick_x, status->substickY = o->substick_y;
      status->triggerLeft = o->trigger_l, status->triggerRight = o->trigger_r;
      status->analogA = o->analog_a, status->analogB = o->analog_b;
      status->isConnected = o->connected;
      return true;
    }
  }
  // During Watch no downstream fork hook may substitute a live pad.
  return watching;
}

namespace
{
// Why a code match couldn't start. Logged by cause only: never the code, its secret or an address.
enum class CodeFail
{
  None,
  NoGame,
  InMatch,
  NotACode,
  Start
};
const char* CodeCause(CodeFail f)
{
  switch (f)
  {
  case CodeFail::NoGame:
    return "no game loaded that this build plays online";
  case CodeFail::InMatch:
    return "a match is already on";
  case CodeFail::NotACode:
    return "not a code for this build";
  default:
    return "the driver couldn't open the match (network or the game refused it)";
  }
}
const char* CodeReason(CodeFail f)
{
  switch (f)
  {
  case CodeFail::NoGame:
    return "Start a game this build plays online first.";
  case CodeFail::InMatch:
    return "A match is already on.";
  case CodeFail::NotACode:
    return "That code isn't one this game can join: check it and try again.";
  default:
    return "Couldn't start the match. Try again.";
  }
}
}  // namespace

std::string HostCode()
{
  TheKit& k = K();
  char code[64] = {};
  CodeFail fail = CodeFail::None;
  {
    std::lock_guard g(k.lock);
    if (!k.Ready())
      fail = CodeFail::NoGame;
    else if (k.InMatch())
      fail = CodeFail::InMatch;
    else
    {
      k.ReleaseGroup();
      if (omc_drv_host_code(k.drv, code))
        fail = CodeFail::Start;
    }
  }
  if (fail == CodeFail::None)
    return std::string(code);
  k.Note("code", std::string("OMC: couldn't make a code: ") + CodeCause(fail));
  return std::string();
}

bool JoinCode(const std::string& code, std::string* why)
{
  TheKit& k = K();
  CodeFail fail = CodeFail::None;
  {
    std::lock_guard g(k.lock);
    if (!k.Ready())
      fail = CodeFail::NoGame;
    else if (k.InMatch())
      fail = CodeFail::InMatch;
    else if (!omc_code_valid(code.c_str()))
      fail = CodeFail::NotACode;
    else
    {
      k.ReleaseGroup();
      if (omc_drv_join_code(k.drv, code.c_str()))
        fail = CodeFail::Start;
    }
  }
  if (fail == CodeFail::None)
    return true;
  // After the lock: Note takes pads_lock.
  k.Note("code", std::string("OMC: couldn't join by code: ") + CodeCause(fail));
  if (why)
    *why = CodeReason(fail);
  return false;
}

Admission QueueAdmission()
{
  TheKit& k = K();
  std::lock_guard g(k.lock);
  // The online library can refuse find() until the previous ticket's done runs.
  if (k.drv && !k.InMatch())
  {
    k.ReleaseGroup();
    omc_drv_unlink(k.drv);
  }
  return k.Keys();
}

std::string DataDir()
{
  TheKit& k = K();
  std::lock_guard g(k.lock);
  return k.data_dir;
}

bool Matched(const void* ticket, size_t len, const omc_link* link, const Admission* queued,
             const std::string& search_log)
{
  TheKit& k = K();
  {
    std::lock_guard g(k.lock);
    if (k.Ready() && !k.InMatch())
      k.ReleaseGroup();
    if (k.Ready() && !k.InMatch() && (!queued || *queued == k.Keys()) &&
        !(link && omc_drv_link(k.drv, link)))
    {
      if (!omc_drv_ticket(k.drv, ticket, len))
      {
        if (!search_log.empty())
          omc_session_search_log(omc_drv_session(k.drv), search_log.c_str());
        return true;
      }
      if (link)
        omc_drv_unlink(k.drv);  // a refused ticket leaves the link with the driver: done runs now
      return false;
    }
  }
  if (link && link->done)  // the driver never took it
    link->done(link->ctx);
  return false;
}

#if OMC_KIT_V4
GroupStatus RosterStatus()
{
  return K().Group();
}

bool MatchedV4(const omc_config_v4& config, const omc_callbacks_v4& links, const Admission* queued)
{
  TheKit& k = K();
  std::lock_guard g(k.lock);
  if (links.struct_size != sizeof links)
    return false;
  if (config.struct_size == sizeof config && config.roster.struct_size == sizeof config.roster &&
      k.Ready() && !k.InMatch() && (!queued || *queued == k.Keys()) && config.mode &&
      config.profile && config.profile == k.drv_profile && config.input_bytes == k.pad_bytes &&
      config.frame_us == k.frame_us && config.max_prediction <= k.prediction &&
      config.roster.n_ports <= 4 && config.roster.n_ports &&
      config.roster.ports[config.roster.n_ports - 1].port < 4)
  {
    const auto keys = k.Keys();
    std::string fp;
    constexpr char hex[] = "0123456789abcdef";
    for (auto b : config.fingerprint)
      fp += hex[b >> 4], fp += hex[b & 15];
    if ((keys.fingerprint.empty() || keys.fingerprint == fp) &&
        keys.engine_release == (config.engine_release ? config.engine_release : ""))
    {
      k.ReleaseGroup();
      auto host = k.GroupCallbacks();
      if (config.picks_schema && !strcmp(config.picks_schema, "no-picks"))
        host.picks = nullptr;
      auto c = config;
      c.pacing = k.pacing.Owns(true);
      k.group.reset(omc_drv_new_v4(&c, &links, &host));
      if (k.group)
      {
        k.group_mode = config.mode;
        k.seat_match = 0;
        k.group_ports = k.Group().RemotePorts();
        detail::DriverNote("meeting", "", k.profile->game_owned, {}, k.profile->menu_setup);
        return true;
      }
    }
  }
  if (links.done)
    links.done(links.ctx);
  return false;
}
#endif

bool InMatch()
{
  return K().InMatch();
}

DriverState State()
{
  TheKit& k = K();
  std::lock_guard g(k.lock);
  if (!k.drv)
    return DriverState::Idle;
  omc_drv_status st;
  omc_drv_get_status(k.drv, &st);
#if OMC_KIT_V4
  if (k.group)
    st.state = k.GroupState().state;
#endif
  static constexpr std::pair<const char*, DriverState> NAMES[] = {
      {"meeting", DriverState::Meeting}, {"choosing", DriverState::Choosing},
      {"loading", DriverState::Loading}, {"playing", DriverState::Playing},
      {"over", DriverState::Over}};
  for (const auto& [name, state] : NAMES)
  {
    if (!strcmp(st.state, name))
      return state;
  }
  return DriverState::Idle;
}

bool HasDriver()
{
  TheKit& k = K();
  std::lock_guard g(k.lock);
  return k.Ready();
}

std::string Fingerprint()
{
  TheKit& k = K();
  std::lock_guard g(k.lock);
  return k.Ready() ? k.fp_hex : std::string();
}

std::string DriverProfile()
{
  TheKit& k = K();
  std::lock_guard g(k.lock);
  return k.Ready() ? k.drv_profile : std::string();
}

std::string Build()
{
  TheKit& k = K();
  std::lock_guard g(k.lock);
  return k.build;
}

void Leave()
{
  TheKit& k = K();
  std::lock_guard g(k.lock);
  if (k.watch && !WatchStatus().Done())
    k.progress = {WatchPhase::Cancelled, 0, 0, "You left the replay."};
  k.LeaveDriver();
}

std::string SelfTest(const char* mode)
{
  TheKit& k = K();
  std::ostringstream out;
  if (!k.profile)
  {
    out << "No OMC module plays this game (" << SConfig::GetInstance().GetGameID() << ")\n";
    return out.str();
  }
  if (!k.drv)
    out << "The OMC driver refused this game's module (" << k.profile->Name() << ")\n";
  const std::string selected = k.TestMode(mode);
  for (const std::string& line : k.profile->SelfTest(k.guest, selected.c_str()))
    out << line << "\n";
  // The playback check (docs/PLAYBACK.md): `omc kit <adapter> --playback <data>/Playback` writes it.
  if (k.drv && k.fp_hex.empty())
    out << "No gameplay fingerprint (give Attach a game_dir, or set OMC_FINGERPRINT)\n";
  const std::string path = k.data_dir + "Playback/playback.json";
  std::ifstream f(path, std::ios::binary);
  if (f)
  {
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string json = ss.str();
    char why[256] = {};
    if (!omc_playback_check(json.data(), json.size(), k.fp_hex.c_str(), why, sizeof why))
      out << why << "\n";
  }
  return out.str();
}

std::string StatusLine()
{
  TheKit& k = K();
  std::string note;
  {
    std::lock_guard g(k.pads_lock);
    if (!k.evidence_warning.empty())
      return k.evidence_warning;
    note = k.note_text;
  }
  std::lock_guard g(k.lock);
  if (!k.drv)
    return note;
  omc_drv_status st;
  omc_drv_get_status(k.drv, &st);
#if OMC_KIT_V4
  if (k.group)
  {
    const auto group = k.GroupState();
    st.state = group.state;
    st.over = group.reason;
    if (!strcmp(st.state, "meeting") || !strcmp(st.state, "choosing"))
    {
      const auto names = k.TheirName();
      return names.empty() ? "Connecting players" : names;
    }
  }
#endif
  if (!strcmp(st.state, "idle"))
    return "";
  if (!strcmp(st.state, "meeting"))
    return "Waiting for the other player";
  if (!strcmp(st.state, "choosing"))
    return note.empty() ? "Choosing" : note;
  if (!strcmp(st.state, "loading"))
    return "Loading the match";
  if (!strcmp(st.state, "over"))
  {
    // The other side left: their reason as a plain line (omc_left_text), never "left:picks".
    if (st.over && !strncmp(st.over, "left:", 5))
      return omc_left_text(st.over + 5);
    return note.empty() ? "Match over" : note;
  }
  return note;
}
}  // namespace OmcKit
