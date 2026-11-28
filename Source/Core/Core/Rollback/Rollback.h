// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca rollback core: exact whole-machine snapshots, saved and restored at the frame boundary.
//
// A snapshot is RAM (MEM1, MEM2, the locked L1 cache) plus everything else through Dolphin's
// DoState with RAM skipped. In a session RAM is kept copy-on-write (Cow.h); otherwise, or with
// ORCA_TEST_FULL_SNAPSHOTS=1, it is copied whole. Because saves and loads happen at the same
// instruction, CPU, DSP, timing and device state all come back exactly. Subsystems check
// InSnapshotDoState() to skip what a rollback must not touch: RAM inside DoState, JIT clears on
// load, and NAND file contents.

#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "Common/Buffer.h"
#include "Common/CommonTypes.h"
#include "Core/Rollback/Cow.h"
#include "InputCommon/GCPadStatus.h"

namespace Core
{
class CPUThreadGuard;
class System;
}  // namespace Core

namespace Rollback
{
// True while a rollback snapshot is being saved or loaded (CPU thread; single core only).
bool InSnapshotDoState();

// True while frames are re-run after a load: host rendering is skipped and their audio dropped.
bool IsResimulating();
void SetResimulating(bool resimulating);

// Holds InSnapshotDoState() true for its lifetime.
class SnapshotScope
{
public:
  SnapshotScope();
  ~SnapshotScope();
  SnapshotScope(const SnapshotScope&) = delete;
  SnapshotScope& operator=(const SnapshotScope&) = delete;
};

// A full machine image at a frame boundary: the keyframe a host sends to a player joining mid-game.
// NAND contents are sent separately.
struct MachineImage
{
  std::vector<u8> state;
  std::vector<u8> mem1;
  std::vector<u8> mem2;
  std::vector<u8> l1_cache;
};

// Whether a load can keep the JIT's compiled code. It can after a copy-on-write load when nothing
// compiled was lost since the save (JitBaseBlockCache::LossCount is unchanged) and no restored
// 32-byte line holds code: the cache is then the save's cache plus blocks compiled from the same
// words with the same learned facts, which a first run compiles too. Otherwise the load drops
// every block in each restored 4 KB block and forgets their facts.
struct JitKeepVerdict
{
  bool full_load = false;     // a full-copy or keyframe load, which knows only 4 KB blocks
  bool losses_moved = false;  // compiled code or a learned fact was lost since the save
  bool code_changed = false;  // a restored line holds compiled code
  bool Keep() const { return !full_load && !losses_moved && !code_changed; }
};
// A 4 KB block a copy-on-write restore changed, by physical address, and its changed lines.
struct RestoredBlock
{
  u32 physical_address;
  Cow::LineMask lines;
};
// `has_code_at(physical_address, length)` is JitInterface::HasCodeAt.
JitKeepVerdict DecideJitKeep(u64 saved_losses, u64 losses_now,
                             std::span<const RestoredBlock> restored,
                             const std::function<bool(u32, u32)>& has_code_at);
// ORCA_JIT_KEEP=1: a copy-on-write load keeps the compiled code when DecideJitKeep allows; 0 (the
// default) always drops it. Host-only: not in the compatibility key, the state, hashes or
// replays, so an Orca with it on plays one with it off.
bool JitKeepEnabled();
// Overrides ORCA_JIT_KEEP; nullopt goes back to it.
void SetJitKeepForTests(std::optional<bool> enabled);

// A ring of snapshots keyed by frame number. Saving overwrites the oldest slot.
class SnapshotRing
{
public:
  explicit SnapshotRing(std::size_t slots);
  ~SnapshotRing();
  SnapshotRing(const SnapshotRing&) = delete;
  SnapshotRing& operator=(const SnapshotRing&) = delete;

  // Returns true when the save had to allocate (a slot's first use, or a bigger state).
  bool Save(Core::System& system, s64 frame);
  // Restores the snapshot taken at `frame`; false if missing or the state or NAND fails to restore.
  // Only call from the frame-boundary hook: snapshots resume at the hook's pc, so loading elsewhere
  // would run the boundary twice.
  bool Load(Core::System& system, s64 frame);
  bool Has(s64 frame) const;
  // Forgets every snapshot and stops the NAND journal. Call while emulation is still running.
  void Reset(Core::System& system);
  // RamChecksum of the snapshot taken at `frame`, or nullopt if it is not in the ring. With
  // `blocks`, also fills its RAM_BLOCK_SIZE block map (see RamChecksum below).
  std::optional<u64> RamChecksum(s64 frame, std::vector<u16>* blocks = nullptr) const;

  // The non-RAM state from the most recent Save, for hashing and diagnostics.
  std::span<const u8> LastState() const;

  // Keyframes for mid-game joins. Capture writes what Save would into `image`; call it from the
  // frame-boundary hook. `stop_journal` stops the NAND journal the capture
  // started, for callers with no ring to undo to. LoadMachineImage (not LoadImage: windows.h
  // renames that) loads an image from another machine as `frame`; the NAND must already match it.
  static bool Capture(Core::System& system, MachineImage* image, bool stop_journal);
  bool LoadMachineImage(Core::System& system, MachineImage image, s64 frame);

private:
  // `redisplay` shows the snapshot's frame again: true for keyframes, false for rollbacks.
  bool LoadSlot(Core::System& system, s64 frame, bool redisplay);

  struct Slot
  {
    s64 frame = -1;
    std::vector<u8> mem1;
    std::vector<u8> mem2;
    std::vector<u8> l1_cache;
    Common::UniqueBuffer<u8> state;
    std::size_t state_size = 0;
    u64 nand_journal_mark = 0;  // NAND journal position at save time
    // Copy-on-write snapshot id for MEM1/MEM2, or 0 when they are copied into mem1/mem2.
    u64 cow_id = 0;
    // JitBaseBlockCache::LossCount at save time. Host-only: not in the state, hashes or replays.
    u64 jit_losses = 0;
  };

  Slot* Find(s64 frame);
  const Slot* Find(s64 frame) const;
  // Empties a slot; its copy-on-write pages merge into the previous snapshot.
  void Forget(Slot* slot);
  // Whether saves are copy-on-write; decided, and tracking armed, at the first save.
  bool UseCow(Core::System& system, bool* armed_now);

  std::vector<Slot> m_slots;
  std::size_t m_next = 0;
  std::size_t m_last = 0;
  std::optional<bool> m_cow;
};

// XXH3 of MEM1 then MEM2: the checksum players compare to detect a desync. With `blocks`, the same
// pass also fills the block map: per RAM_BLOCK_SIZE block of MEM1 then MEM2, the low 16 bits of its
// XXH3, so two machines that disagree can tell which blocks differ without sending RAM.
constexpr std::size_t RAM_BLOCK_SIZE = 64 * 1024;
u64 RamChecksum(std::span<const u8> mem1, std::span<const u8> mem2,
                std::vector<u16>* blocks = nullptr);

// The pad a GameCube port (0-based) reports to the game this frame: RawInputOverride passed through
// the input gate (InputGate.h). It fully replaces the host controller's status, so nothing local
// leaks into the emulated machine.
std::optional<GCPadStatus> InputOverride(int port);
// The pad before the input gate: the session's, the test harness's, or a neutral pad during boot
// in a session. This is what YG_PADREC records.
std::optional<GCPadStatus> RawInputOverride(int port);

// Called by the game profile's frame-boundary hook once per frame. Runs in the host's
// floating-point mode and restores the guest's (from FPSCR) on exit.
void OnFrameBoundary(const Core::CPUThreadGuard& guard);
// This thread's FPCR (ARM64) or MXCSR (x86-64); for tests.
u64 HostFloatControlForTests();
// At a boundary, on the CPU thread: how long the game itself held the shown frame that just ended
// past one video frame (Events::GameHeldMs; 0 for a re-run), in ms and in video frames.
double LastFrameHeldMs();
int LastFrameHeldFrames();
}  // namespace Rollback
