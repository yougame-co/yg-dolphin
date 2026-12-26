// The OMC Dolphin kit: libomc's driver (omc/driver.h) wired into any Dolphin fork once, for all of them.
//
// What a fork writes (the whole list; kits/dolphin/README.md shows each line):
//   1. CMake: add_subdirectory(Externals/omc), include(.../kits/dolphin/OmcKit.cmake) and
//      omc_kit_attach(core), which adds the kit and the game modules to the core target.
//   2. Core/HLE/HLE.cpp: the os_patches table grows by OMC_KIT_START_SLOTS + OMC_KIT_REPLACE_SLOTS and
//      ends with OMC_KIT_HLE_TABLE. At the end of PatchFixedFunctions:
//        if (OmcKit::Attached()) OmcKit::PatchHooks(system);
//      PatchHooks goes AFTER the fork's own patches: where the fork already hooks one of the module's
//      addresses (Brawl Online at P+'s loop top, frame end, pacing, pad thread, stage), the kit keeps
//      that hook and runs it after its own. At the frame boundary that means the kit's boundary, then
//      the fork's hook, which needs no FrameBoundary() call (one left in it is ignored). This holds on
//      every re-patch, the loader-to-game one included.
//   3. Boot, once the core is up:            OmcKit::Attach({.build = "My Dolphin 1.2"});
//      (with OmcKitFind, also .app_pad = OmcKitFind::AppPad)
//   4. Where the fork has read a GameCube pad for a game port; in Dolphin the start of
//      CSIDevice_GCController::HandleMoviePadStatus, which the adapter's path calls too:
//        if (OmcKit::Pad(device_number, pad_status)) return;   // an OMC match drives this port
//      Skip throttle and CatchUp/TimeTrim when OwnsPacing() is true, then set honours_pacing.
//   5. For rollback use Install(options, ring) in place of Attach. See examples/stock_ring.cpp
//      for ordinary savestates. Detach on boot failure and shutdown before destroying the core.
//   6. Find on YouGame: OmcKitFind (OmcKitFind.h) handles signed receipts automatically.
//      OmcKitFind::Find / Poll, or kits/dolphin-qt's OmcKitQt::AddMenu (one line) for a ready menu.
//      A fork with its own Find passes the ticket and link to OmcKit::Matched instead.
//      A launcher that sets OMC_* works without either; only omc-client does today (the desktop app doesn't).
//   7. Optional: a menu item calling OmcKit::HostCode / OmcKitFind::Join (OmcKitQt::AddMenu has one).
//   8. Only for a game whose online menu is inside the game image: OmcKitMenu (OmcKitMenu.h), the
//      calls for in-game menu logic. Keep the CPU integration calls above at their own hook sites.
//
// What the kit does: picks the profile module from the running game (P+ on RSBE01: profiles/BrawlPPlus,
// ported from Orca and Brawl Online), or a profile file for a game with no module;
// installs the profile's code hooks and its frame boundary in the kit's HLE slots (OMC_KIT_HLE_TABLE); gives the driver (omc/driver.h) the module's
// callbacks, which read and write guest memory for picks, setup, start values, checkpoints and the game
// set; writes the plan's pads where the profile says; and runs the driver's network poll on one thread
// of its own.
//
// Dolphin versions: the kit compiles against both memory APIs (the CPUThreadGuard/System one since 2023
// and the older global PowerPC one), chosen by OMC_KIT_DOLPHIN_GUARD, which the CMake file detects. The
// older one is untested. Calls only some forks have (Orca's ResetThrottleToNow, RunGpuAtFrameBoundary)
// are used when the fork has them and skipped when not.
//
// This header and the kit's own code: MIT OR Apache-2.0. The
// profile modules under profiles/ that port GPL code (BrawlPPlus) are GPL-2.0-or-later, like the Dolphin
// forks they compile into.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "omc/driver.h"
#include "OmcKitGroup.h"

struct GCPadStatus;
#ifndef OMC_KIT_DOLPHIN_GUARD
#define OMC_KIT_DOLPHIN_GUARD 1
#endif
namespace Core
{
class System;
#if OMC_KIT_DOLPHIN_GUARD
class CPUThreadGuard;
#endif
}  // namespace Core

// HLE slots: generic hook functions the kit assigns to the running game's hook addresses (Dolphin's
// JIT doesn't tell a hook its own address, so each address gets a slot of its own).
#define OMC_KIT_START_SLOTS 12
#define OMC_KIT_REPLACE_SLOTS 4

#define OMC_KIT_HAS_FRAME_WAIT 1

namespace OmcKit
{
struct Options
{
  const char* build = "";       // shown to the other player and in records
  const char* data_dir = "";    // absolute UTF-8 root for evidence and replays, default DataDir()
  // The module's fingerprint wins, then this folder ("" = $OMC_GAME_DIR), then $OMC_FINGERPRINT.
  const char* game_dir = "";
  // Added fields go after this line, never before.
  // Override signed receipt delivery. By default only OmcKitFind admissions send to YouGame.
  // Worker thread, after the local save attempt (including failures).
  void* receipt_ctx = nullptr;
  void (*receipt)(void* ctx, const uint8_t* bytes, size_t len) = nullptr;
  // Under OMC_REPLAY (the playback harness, docs/HARNESS.md): end the process once the replay is over, exit 0
  // when its record was saved (OMC_OUT), else 1. false: the fork ends the emulation itself.
  bool replay_exit = true;
  // The YouGame app's controller on a port (0-3), as a GameCube pad: pass OmcKitFind::AppPad. Pad()
  // puts it in place of the fork's pad before recording it, so the app's pad is this computer's input.
  // False or NULL: the fork's own pad. Called on the CPU thread for each pad read.
  bool (*app_pad)(int port, GCPadStatus* out) = nullptr;
  const char* engine_release = nullptr;  // shared netcode release, e.g. "2026.12", independent of build
  bool honours_pacing = false;  // fork bypasses its limiter and catch-up while OwnsPacing()
  bool migrate_udp = false;  // follow authenticated rebinding on libomc sockets
  const omc_archive* archive = nullptr;  // public queue only, see docs/ARCHIVE.md
  // CPU thread, outside driver locks, while a game-owned match waits between frames.
  // Redraw the last image only. Never step the guest or schedule emulated events.
  void (*frame_wait)() = nullptr;
};

// A fork's own rollback engine, which saves and loads whole emulator states. The kit owns the step and
// wait loop: Dolphin runs one frame per return from the boundary hook, so the kit decides at each
// boundary whether to wait, step on, or load and resimulate. It saves per frame inside a resimulation,
// writes remote pads into guest memory through the game's profile, and keeps the profile's own load-wait
// ticks beside each save. The fork gives six calls into its engine. Call before Attach.
struct RollbackPort
{
  void* ctx = nullptr;
  // A match's first frame: hold up to max_prediction + 2 states from here. The kit passes its own value
  // (7, or max_states - 2 when the port says it holds fewer).
  void (*begin)(void* ctx, int max_prediction) = nullptr;
  // The match is over (or left): free every state it held; nothing is resimulating any more.
  void (*end)(void* ctx) = nullptr;
  // Save the whole state as frame `frame`'s, keyed by frame. The kit has set pc and npc to its frame
  // boundary first (the PowerPC pc is stale inside a JIT block), so the port needs no game address.
  void (*save)(void* ctx, uint32_t frame) = nullptr;
  // Load the state saved as frame `frame`'s; false = the engine no longer has it. The port restores its
  // own pacing reference; the profile's load-wait ticks stay with the kit.
  bool (*load)(void* ctx, uint32_t frame) = nullptr;
  // Called before every frame the kit runs: on = a frame already shown (no sound, no picture, no
  // pacing). off also ends the batch a load began. A port may skip a second save of the same frame
  // until the next call.
  void (*resimulating)(void* ctx, bool on) = nullptr;
  // After a load: the engine's frame pacing starts over from now.
  void (*reset_pacing)(void* ctx) = nullptr;
  // How many states the engine can hold at once (a ring of 8 = 8). A port that holds fewer than the
  // kit's 7 + 2 must say so: the kit then asks for no deeper rollback than max_states - 2 (no rollback
  // at all below 3). 0 = as many as begin asks.
  int max_states = 0;
};  // Frozen ABI. Existing callers pass only this much storage.
void UseRollbackPort(const RollbackPort& port);

struct RollbackPort2 : RollbackPort
{
  // Optional per-frame latch, including runs for which the driver requests no save.
  void (*step)(void* ctx, uint32_t frame) = nullptr;
};
// Like Install, refuse to change the binding during a match.
bool UseRollbackPort2(const RollbackPort2& port);

// The usual alternative to a hand-written RollbackPort. Install copies this table at boot.
// begin/end own one match's storage. Detach before tearing down the core. For a tagged
// frames-back ring, supply load_back and slots_back instead of load. The kit saves an
// untagged current state first, then resolves the tag against the ring's actual slot order.
struct StateRing
{
  void (*begin)(int max_prediction) = nullptr;
  void (*end)() = nullptr;
  void (*save)(int64_t frame) = nullptr;
  bool (*load)(uint32_t frame) = nullptr;
  bool (*has)(uint32_t frame) = nullptr;
  int (*slots_back)(uint32_t frame) = nullptr;
  bool (*load_back)(int back) = nullptr;
  int64_t untagged = -1;
  // Once before a batch of restores. resim_set(false) closes it, including on failure.
  void (*resim_begin)() = nullptr;
  void (*resim_set)(bool on) = nullptr;
  void (*reset_pacing)() = nullptr;
  void (*step)(uint32_t frame) = nullptr;
  void (*expand)(int slot_count) = nullptr;  // after begin, max_prediction + 2
  int max_states = 0;  // as in RollbackPort
};
bool Install(const Options& options, const StateRing& ring);
bool Attach(const Options& options);
// For optional installations, gate hooks on the boot decision without probing the launcher again.
bool Attached();
void Detach();

// Saved matches. Before Attach, choose a file from the game's own menu or consume the
// app's --omc-replay <absolute UTF-8 path>. Boot the normal launcher offline on Watch.
// Inspect WatchStatus before Detach. Call Detach even if the boot fails. A normal
// PrepareWatch or live Install also clears a selection that was never attached.
enum class Launch { Normal, Watch, Error };
enum class WatchPhase { Idle, Loading, Playing, Complete, Error, Cancelled };
struct WatchProgress
{
  WatchPhase phase = WatchPhase::Idle;
  uint32_t frame = 0, checkpoints = 0;
  std::string reason;
  bool Done() const
  {
    return phase == WatchPhase::Complete || phase == WatchPhase::Error || phase == WatchPhase::Cancelled;
  }
};
// Direct children of <data_dir>/Replays only. Excludes files downloaded into YouGame Opened.
std::vector<std::filesystem::path> ListReplays(const std::filesystem::path& data_dir);
Launch PlayReplay(const std::filesystem::path& file);
Launch PrepareWatch(int& argc, char** argv);
// Dolphin main, before Qt. File Watch removes only the replay pair. A shared
// launch sets aside game paths until verification. False means abort startup.
bool ParseWatchArgs(int& argc, char** argv);
// On the UI thread, the original UTF-8 paths for file or shared replay boot.
std::vector<std::string> WatchTargets();
WatchProgress WatchStatus();
bool Watching();  // while selected, including completion/error until Detach

// While true, bypass Dolphin's throttle sleep, adaptive speed and any fork CatchUp/TimeTrim.
// The kit runs the normal frame timer and applies libomc's single adjustment after frame work.
// Safe to query from a throttle hook. Leave menus and offline playback alone.
bool OwnsPacing();

// From HLE::PatchFixedFunctions (boot, and each time Dolphin re-patches), as its last line: picks the
// game's module and installs its hooks. A fork hook already at one of those addresses (any name not
// starting "OmcKit") is chained: the kit's hook runs, then the fork's (for a replace hook, only when the
// kit's left npc at the address + 4, i.e. didn't send the game elsewhere).
void PatchHooks(Core::System& system);
// For a fork whose frame boundary is not an HLE hook at the module's boundary address. A fork that
// hooks that address gets the kit's boundary first through the chain; a call from that hook is ignored.
void FrameBoundary();

void OnStartSlot(int slot);
void OnReplaceSlot(int slot);
#if OMC_KIT_DOLPHIN_GUARD
void OnStartSlot(int slot, const Core::CPUThreadGuard& guard);
void OnReplaceSlot(int slot, const Core::CPUThreadGuard& guard);
template <int N>
void HleStart(const Core::CPUThreadGuard& guard)
{
  OnStartSlot(N, guard);
}
template <int N>
void HleReplace(const Core::CPUThreadGuard& guard)
{
  OnReplaceSlot(N, guard);
}
#else
template <int N>
void HleStart()
{
  OnStartSlot(N);
}
template <int N>
void HleReplace()
{
  OnReplaceSlot(N);
}
#endif

// The pad path: records this computer's pad for `port` (the match's pads go into the game's memory through
// the module, not through here). True: the module drives this port's menus for now (Kit::OverridePad),
// so the kit wrote its pad into `out` and the fork uses `out` as it is, ahead of its own overrides.
// False: `out` is the fork's pad, or the YouGame app's pad on that port when Options::app_pad has one.
bool Pad(int port, GCPadStatus* out);

struct Admission
{
  std::string profile, fingerprint, engine_release;
  bool operator==(const Admission&) const = default;
};
// Release an ended match's link and take one snapshot under the driver lock.
// A replacement driver must still match it at handoff.
Admission QueueAdmission();
// Find records only locally formatted events, never search options or status text.
std::string DataDir();

// The admission path is independent of the gameplay mode negotiated with the peer.
enum class MatchSource { Direct, Queue, Private };

// A match found outside the kit (the YouGame library's Find, YG_MATCH_READY): its ticket bytes and its
// link (NULL = none) go to the driver, omc_drv_link then omc_drv_ticket. False = no driver for the
// running game, or refused.
// The link is the kit's from this call on: the caller never calls link->done after Matched. On false
// its done has already run (the kit's or the driver's); on true the driver calls it once, when the
// match lets the link go. Either way the link must stay valid until its done.
bool Matched(const void* ticket, size_t len, const omc_link* link, const Admission* queued = nullptr,
             const std::string& search_log = {}, MatchSource source = MatchSource::Direct);

#if OMC_KIT_V4
// The service owns the supplied buffers through this call. The driver owns the
// multiplexed link until free. A failed handoff also calls done exactly once.
bool MatchedV4(const omc_config_v4&, const omc_callbacks_v4&, const Admission* queued = nullptr,
               MatchSource source = MatchSource::Direct);
GroupStatus RosterStatus();
#endif

// True while a match is on: meeting the other player, choosing, loading or playing. False when idle
// and once the match is over.
bool InMatch();

// The driver's state, so a game can show "connecting" (Meeting) without parsing StatusLine(). Idle
// with no driver. This takes the kit's lock: never from the emulated CPU thread
// (OmcKitMenu::State() carries it there).
enum class DriverState
{
  Idle,
  Meeting,
  Choosing,
  Loading,
  Playing,
  Over,
};
DriverState State();

// True once the running game's driver exists (PatchHooks found its module and made it), so Matched,
// HostCode and JoinCode can take a match. False before the game's code is loaded, for a game with no
// module, and after Detach. A Find that finished before boot waits for this, then calls Matched.
bool HasDriver();
// The gameplay fingerprint the driver offers for every mode (lower-case hex, 64 characters), as
// computed when the game's driver was made; "" before that or when the build has none.
std::string Fingerprint();
// The OMC profile the running game's driver plays (the module's, e.g. "brawl-pplus@0"), the one the
// seat's identity is checked against; "" before the driver exists.
std::string DriverProfile();
// The build name Attach was given (Options::build): what this build's HELLO tells the other player.
std::string Build();

// Menu items (optional).
std::string HostCode();             // "" when one couldn't be made
// The long join code HostCode makes (OmcKitFind::Join also takes a YouGame room code). False: `why`
// (optional) gets the reason in plain words for the player; with $OMC_KIT_LOG the cause is logged,
// never the code.
bool JoinCode(const std::string& code, std::string* why = nullptr);
void Leave();

// Know before you queue: with no opponent, whether this build can play `mode` of the running game's
// profile (module or file found, hook addresses hold the expected code, start values and the checkpoint
// read, fingerprint computed). Empty = fit; else one line per problem, fit to show. It also warns when a
// gameplay text file has CRLF line endings: files are hashed as stored, so that build would split the pool. The docs' first step,
// and the launcher may call it before it queues the player.
// No override: the agreed mode, else the first mode the driver offers.
std::string SelfTest(const char* mode = nullptr);

// One line for an overlay or the status bar: "", "Waiting for the other player", "Match over: you won"...
std::string StatusLine();
}  // namespace OmcKit

// The kit's entries for Dolphin's HLE table (inside Core/HLE/HLE.cpp's os_patches, after the last one).
#define OMC_KIT_HLE_S(n) {"OmcKitS" #n, OmcKit::HleStart<n>, HookType::Start, HookFlag::Fixed}
#define OMC_KIT_HLE_R(n) {"OmcKitR" #n, OmcKit::HleReplace<n>, HookType::Replace, HookFlag::Fixed}
#define OMC_KIT_HLE_TABLE                                                                          \
  OMC_KIT_HLE_S(0), OMC_KIT_HLE_S(1), OMC_KIT_HLE_S(2), OMC_KIT_HLE_S(3), OMC_KIT_HLE_S(4),        \
      OMC_KIT_HLE_S(5), OMC_KIT_HLE_S(6), OMC_KIT_HLE_S(7), OMC_KIT_HLE_S(8), OMC_KIT_HLE_S(9),    \
      OMC_KIT_HLE_S(10), OMC_KIT_HLE_S(11), OMC_KIT_HLE_R(0), OMC_KIT_HLE_R(1), OMC_KIT_HLE_R(2), \
      OMC_KIT_HLE_R(3)
