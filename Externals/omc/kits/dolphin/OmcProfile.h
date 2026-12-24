// What a game module gives the OMC Dolphin kit (OmcKit.h): the game's side of an OMC match, as code that
// reads and writes the emulated game. The kit owns everything else: the driver (omc/driver.h), its
// thread, the step and wait loop, rollback (a fork's RollbackPort, else delay-based), the pad path and
// the hooks' installation. A module is one class in kits/dolphin/profiles/, registered with
// OMC_KIT_PROFILE; a module that ports GPL code is GPL itself, like the forks it compiles into.
//
// Threads: every call here comes on the CPU thread (hooks, the frame boundary) or, for the driver's
// callbacks, from inside a kit call the module made on the CPU thread (Kit::WaitFor) or from the kit's
// own call at a boundary. So a module needs no lock.
//
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <any>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "omc/driver.h"
#include "OmcKitGroup.h"

namespace OmcKit
{
// The emulated machine's memory (MEM1 and MEM2, guest addresses, big-endian values), for both Dolphin
// memory APIs. Reads and writes outside memory do nothing and return false.
class Guest
{
public:
  virtual ~Guest() = default;
  virtual bool Read(uint32_t address, void* out, uint32_t size) const = 0;
  virtual bool Write(uint32_t address, const void* in, uint32_t size) const = 0;
  // After writing code: the instruction cache and the JIT forget that word.
  virtual void CodeChanged(uint32_t address) const = 0;

  uint8_t U8(uint32_t a) const;
  uint16_t U16(uint32_t a) const;
  uint32_t U32(uint32_t a) const;
  void Set8(uint32_t a, uint8_t v) const;
  void Set16(uint32_t a, uint16_t v) const;
  void Set32(uint32_t a, uint32_t v) const;
  bool Ptr(uint32_t a, uint32_t* out) const;  // a pointer stored at a, when it points into memory
  std::string Str(uint32_t a, uint32_t max) const;

  // libomc's omc_read_fn / omc_write_fn; ctx is a const Guest*.
  static int ReadFn(void* ctx, uint32_t address, void* out, uint32_t size);
  static int WriteFn(void* ctx, uint32_t address, const void* in, uint32_t size);
};

// The CPU at a hook: the module may change registers; pc/npc as Dolphin's HLE gives them.
// A Replace hook continues at *npc, which the kit sets to the hook's address + 4 before OnHook.
struct Cpu
{
  uint32_t* gpr;  // r0..r31
  uint32_t* pc;   // the JIT doesn't keep it up to date inside a hook: use the hook's own address
  uint32_t* npc;
  uint32_t* lr;
  uint32_t* ctr;
};

// A GameCube controller as this computer's player holds it (Dolphin's GCPadStatus, unchanged).
struct PadState
{
  uint16_t button = 0;  // PAD_BUTTON_* and PAD_TRIGGER_* bits
  uint8_t stick_x = 0x80, stick_y = 0x80, substick_x = 0x80, substick_y = 0x80;
  uint8_t trigger_l = 0, trigger_r = 0, analog_a = 0, analog_b = 0;
  bool connected = false;
};

// What the kit does for a module.
class Kit
{
public:
  virtual ~Kit() = default;
  // An OMC match is meeting, choosing, loading or playing (not idle, not over).
  virtual bool InMatch() const = 0;
  virtual bool Host() const = 0;
  // Holds the game (no frame runs) and keeps the driver going at the frame rate until ready() is true.
  // False: it won't be (the match ended, the player left, the emulator is stopping). The driver's
  // callbacks into the module come from inside this.
  virtual bool WaitFor(const std::function<bool()>& ready) = 0;
  // One driver update at the start barrier, without sampling gameplay inputs.
  // A profile that can yield to the guest calls again after each retrace until GO.
  enum class StartState { Waiting, Playing, Ended };
  virtual StartState PollStart() = 0;
  virtual void Note(const char* what, const std::string& text) = 0;
  // Emulated time: the CPU's tick count, and taking ticks off the throttle's schedule (a module that
  // makes the game wait in its own time, so this side doesn't fall behind the other).
  virtual int64_t Ticks() const = 0;
  virtual void SkipOnSchedule(int64_t ticks) = 0;
  // Sends the GPU what the frame drew before the state is saved (a profile whose match draws every
  // frame). Does nothing on a fork without it.
  virtual void FlushGpu() = 0;
  // Leaves the match (the game quit it, or can't play it); `why` is shown.
  virtual void Leave(const std::string& why) = 0;
  // The last pad the fork read for `port` on this computer (OmcKit::Pad), for LocalPads and menus.
  virtual PadState HostPad(int port) const = 0;
  // The ports this computer plays in the match (bit n = port n; 0 before the setup).
  virtual uint8_t LocalPorts() const = 0;
  // Pack physical controllers 0, 1, ... into the driver's compact row in owned game-port
  // order. A single player may have locked in on a different physical controller.
  template <typename Encode>
  bool PackLocalPads(uint8_t ports, size_t width, uint8_t* out, size_t cap, Encode encode,
                     int single_pad = 0) const
  {
    int seat = 0;
    const bool single = ports && !(ports & (ports - 1));
    for (int port = 0; ports; ++port, ports >>= 1)
    {
      if (!(ports & 1))
        continue;
      if (cap < width || seat >= 4)
        return false;
      encode(port, HostPad(single ? single_pad : seat), out);
      ++seat;
      out += width;
      cap -= width;
    }
    return seat > 0;
  }
  // For a module that calls the game's own functions from a hook: keeps every register (gprs, paired
  // singles, cr, fpscr, xer, lr, ctr) aside, and puts them back. One set.
  virtual void KeepRegisters() = 0;
  virtual void PutBackRegisters() = 0;
  // The driver's frame counts (omc_stats), read under the kit's lock: the next frame to run, every
  // input before `confirmed` known, and the frames the next update rolls back. All 0 with no match.
  struct Stats
  {
    uint32_t frame, confirmed, wrong_frames;
  };
  virtual Stats DriverStats() const = 0;
  // From the next read on, the game reads `pad` for `port` in place of this computer's controller
  // (OmcKit::Pad returns true), until a NULL stops it: menus the module drives (a second seat for the
  // other player, the way out of a select the other player left). HostPad stays the real pad.
  virtual void OverridePad(int port, const PadState* pad) = 0;
  // True after HELLO only if both profiles offered a shared screen.
  virtual bool SharedPicks() const { return false; }
  // While choosing (omc_drv_select): this player's pick as it changes, in the profile's picks format, for
  // the other side to show. Never binding; the same pick again sends nothing. False = not choosing now.
  virtual bool SendPick(const uint8_t* picks, size_t len) = 0;
  // While choosing (omc_drv_their_pick): the other player's newest pick into `out`, its length (0 = none
  // yet, or it doesn't fit). *final = it is their committed pick. Show it only: the host's setup decides.
  virtual size_t TheirPick(uint8_t* out, size_t cap, bool* final) const = 0;
  // Snapshot by peer ID. A committed empty proposal still sets final.
  virtual GroupStatus Group() const { return {}; }
  virtual size_t PeerPick(uint8_t, uint8_t*, size_t, bool* final) const
  {
    if (final)
      *final = false;
    return 0;
  }
  // The mode this match plays, as both sides agreed it (omc_drv_get_status().peer.mode): "" before they
  // meet. A match by code may play a mode the module offered in Configure's code_modes, not config.mode.
  virtual std::string Mode() const = 0;
  // The modes this side offered for the match, a comma list in order (omc_drv_modes).
  virtual std::string Offered() const = 0;
  // The other player's name as their game sent it ("" before they meet).
  virtual std::string TheirName() const = 0;
  // A line for this computer's player on the game's screen now (Dolphin's on-screen messages, shown for a
  // while, menus included); also the status line's note. For what the player has to know before a match.
  virtual void Show(const std::string& text) = 0;
};

// One hook: where, and whether it replaces the instruction there (the module sets *npc) or runs
// before it.
struct HookSpec
{
  uint32_t address;
  bool replace;
  int id;  // passed back to OnHook
};

// The state of the match as the module sees it at a frame boundary.
enum class At
{
  Outside,  // menus or loading: the game runs as it always does
  Holding,  // in the match but before its inputs (start, countdown): one step per loop, the module's pads
  Frame,    // the next frame takes the driver's inputs: call SetInputs first
};

class Profile
{
public:
  virtual ~Profile() = default;
  // On shared guest attempts and handoff, on the UI thread under the kit lock.
  // Read only thread-safe game state. Leave account empty for games without accounts.
  virtual std::string GuestName(std::string& /*account*/) const { return {}; }
  // The profile's name ("brawl-pplus@0") and whether it plays the running game (its game ID and code).
  virtual const char* Name() const = 0;
  virtual bool Plays(const std::string& game_id, const Guest& g) const = 0;
  // pad_bytes, first_frame, frame_us, hash_every, clean, check; and mode/game_dir when it knows them.
  virtual void Configure(omc_drv_config* config) = 0;
  // The gameplay fingerprint's rules (omc/fingerprint.h) for the kit's game_dir; "" hashes every file.
  virtual const char* FingerprintRules() const { return ""; }

  virtual std::vector<HookSpec> Hooks() const = 0;
  // The frame boundary: a hook address where one frame has ended and the next hasn't begun, which the
  // kit installs as its own (0 = the fork calls OmcKit::FrameBoundary itself).
  virtual uint32_t BoundaryAddress() const = 0;
  // The game's code is in memory (a launcher may load it after boot): until then no hook does anything.
  virtual bool Loaded(const Guest& g) const = 0;
  virtual void OnHook(int id, const Guest& g, Cpu& cpu) = 0;

  // ---- at the frame boundary ----
  virtual At Boundary(const Guest& g) = 0;
  // The frame the next step runs (At::Frame): the driver's frame number, the game's frame counter.
  virtual uint32_t NextFrame(const Guest& g) const = 0;
  // Before that frame: every playing port's input, ports ascending, pad_bytes each.
  virtual void SetInputs(const Guest& g, uint32_t frame, const uint8_t* inputs, bool rolling_back) = 0;
  // This computer's players' pads for the driver, in the profile's format, one per local player.
  virtual bool LocalPads(const Guest& g, uint8_t* out, size_t cap) = 0;
  // Same compact row between frame reads. Never advance hold counters or consume an input.
  virtual bool PreviewPads(const Guest&, uint8_t*, size_t) { return false; }
  // A rollback loaded the state before `frame`: whatever the module keeps beside the emulator's state
  // (wait ticks...) goes back too. The module saves it at Saved.
  virtual void Saved(uint32_t frame) = 0;
  virtual void Restored(uint32_t frame) = 0;

  // ---- the driver's callbacks (omc_drv_host), as the profile implements them ----
  // OMC0 only. Offer optional behavior before HELLO and latch the answer per connection.
  virtual void OfferFeatures(omc_session*) const {}       // every match: a ticket, a code, the environment
  virtual void OfferQueueFeatures(omc_session*) const {}  // a shared queue's, as well
  virtual void Connected(const omc_session*, bool /*from_queue*/) {}
  // The recording's no_pause key (docs/OMR.md): "1", "0" or null for none. Asked as play starts.
  virtual const char* PauseRule() const { return nullptr; }
  // A recording is about to play, before its Load.
  virtual void Recorded(const omc_record&) {}
  virtual bool OfferSharedPicks() const { return false; }
  // Return the local lock-in independently of the peer in either screen mode.
  virtual size_t Picks(uint8_t* out, size_t cap) = 0;
  virtual size_t Setup(const uint8_t* mine, size_t mine_len, const uint8_t* theirs, size_t theirs_len,
                       uint8_t* out, size_t cap) = 0;
  // Native hands over only identity, roster and transport. The profile supplies
  // the gameplay contract without replacing the link context.
  virtual bool ConfigureGroup(omc_config_v4&, omc_callbacks_v4&) { return true; }
  // Independent lock-ins in peer order. Never silently drop additional peers.
  virtual size_t SetupGroup(const omc_roster_v4&, const omc_pick_v4* picks, size_t n,
                            uint8_t* out, size_t cap)
  {
    return n == 2 ? Setup(picks[0].data, picks[0].len, picks[1].data, picks[1].len, out, cap) : 0;
  }
  virtual int OverGroup(uint32_t frame, const omc_roster_v4& roster, omc_result_v4* out)
  {
    omc_result result{};
    const int ended = Over(frame, &result);
    if (ended <= 0)
      return ended;
    if (result.n_ports != roster.n_ports)
      return -1;
    out->n_ports = result.n_ports;
    for (size_t i = 0; i < roster.n_ports; ++i)
    {
      const auto& r = result.ports[i];
      if (r.port != roster.ports[i].port)
        return -1;
      out->ports[i] = {roster.ports[i], r.placement, r.stocks, r.damage_bits};
    }
    return 1;
  }
  virtual int Load(const uint8_t* setup, size_t len) = 0;
  virtual int Barrier(uint8_t* out, size_t cap, size_t* len) = 0;
  virtual int Start(const uint8_t* setup, size_t len) = 0;
  virtual uint64_t Hash() = 0;
  // Agreed OMC0 diagnostic only. At this frame fill out the live standings even mid-game.
  uint32_t test_end_frame = 0;
  virtual int Over(uint32_t frame, omc_result* out) = 0;
  // Who pressed the game's quit buttons, by the pads both sides ran on. Whose game closed first
  // says nothing. Any thread.
  enum class Quit { None, Here, There, Someone };
  virtual Quit WhoQuit() const { return Quit::None; }
  // The match ended (any way): the game goes back to its menus as the module sees fit.
  virtual void Ended(const char* how) = 0;
  // CPU thread only. A queued void can take several guest frames to exit.
  // Synchronous profiles finish in Ended. Others confirm their menu at a boundary.
  bool returning_to_menu = false;
  virtual bool MenuReady(const Guest&) const { return true; }
  // Proof mode: after `frame` ran, one row of the game's state for the record's proof columns (the
  // profile's own layout), at most cap bytes. 0 = none (the default: a module without proof rows).
  virtual size_t Proof(const Guest&, uint32_t frame, uint8_t* out, size_t cap)
  {
    (void)frame, (void)out, (void)cap;
    return 0;
  }

  // Know before you queue (OmcKit::SelfTest): with no opponent, what this build can't do. Empty = fit.
  virtual std::vector<std::string> SelfTest(const Guest& g, const char* mode) = 0;

  // A game with its own online screens consumes the connected peer via OmcKitMenu::State.
  // Load puts its native setup here for the same event. The game starts its own transition.
  bool game_owned = false;
  // Opt in when private matches use ordinary select screens instead of the
  // game's search lock. Admission is on the UI thread, selection on the CPU.
  bool kit_private_setup = false;
  void SetPrivateMatch(bool enabled) { private_setup = enabled && game_owned && kit_private_setup; }
  bool GameOwnsSetup() const { return game_owned && !private_setup; }
  std::any menu_setup;

  // Where the module finds the kit and the memory it works on. Set by the kit before any call.
  Kit* kit = nullptr;
  const Guest* guest = nullptr;

private:
  std::atomic<bool> private_setup{false};
};

// A module names itself at file scope: OMC_KIT_PROFILE(BrawlPPlus). The kit's CMake (OmcKit.cmake)
// lists every file in profiles/ by its name (BrawlPPlus.cpp → BrawlPPlus), so a module's class has its
// file's name, and the linker keeps it even when the core is a static library.
using ProfileMaker = Profile* (*)();
struct ProfileEntry
{
  const char* name;
  ProfileMaker make;
};
// Written by OmcKit.cmake (OmcKitProfiles.cpp): every module, ending with {nullptr, nullptr}.
extern const ProfileEntry omc_kit_profiles[];
extern const int omc_kit_profile_count;
#define OMC_KIT_PROFILE(Class)                                                                      \
  ::OmcKit::Profile* omc_kit_make_##Class()                                                         \
  {                                                                                                 \
    return new Class();                                                                             \
  }
}  // namespace OmcKit
