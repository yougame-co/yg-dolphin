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
#include <memory>
#include <optional>
#include <string>
#include <span>
#include <vector>

#include "Common/Buffer.h"
#include "Common/JoinLayout.h"
#include "Common/CommonTypes.h"
#include "InputCommon/GCPadStatus.h"

class JitInterface;
struct VideoPin;

namespace Core
{
class CPUThreadGuard;
class System;
}  // namespace Core

namespace Rollback
{
class RegionRing;

// True while a rollback snapshot is being saved or loaded (CPU thread; single core only).
bool InSnapshotDoState();

// True while frames are re-run after a load: host rendering is skipped and their audio dropped.
bool IsResimulating();
void SetResimulating(bool resimulating);

// Whether the game is holding the frame now running at emulated tick `ticks`: the frame runs for
// the first time in a session and has taken more than three video frames of emulated time (a scene
// load, the results screen's ~317 ms). The throttle then lets the rest of the hold run as fast as
// the host can, and paces again from the next frame. Emulation is unchanged, only host time.
// ORCA_HOLD_UNTHROTTLE=0 turns it off.
bool FrameHeld(s64 ticks);
// The emulated ticks after which a frame counts as held: three video frames at `refresh_rate` Hz
// (59.94 if unknown).
s64 HoldTicks(double refresh_rate, s64 ticks_per_second);

// Holds InSnapshotDoState() true for its lifetime.
class SnapshotScope
{
public:
  SnapshotScope();
  ~SnapshotScope();
  SnapshotScope(const SnapshotScope&) = delete;
  SnapshotScope& operator=(const SnapshotScope&) = delete;
};

enum class CodeKept;

// Decides which compiled JIT blocks a snapshot load keeps.
//
// A load used to drop every block in each restored 4 KB block that differed, and pages with code
// also hold data that changes every frame, so a rollback recompiled dozens of blocks. Now, when
// (1) the JIT's code generation is the one the snapshot saved, so no block or learned fact was
// dropped or added since except by new compiles, the load keeps every block except those compiled
// from a restored word that differs (2), and keeps every learned fact. Without (1) the load drops
// the blocks of every changed 4 KB block and forgets their learned facts, as before.
//
// Why keeping is exact: with (1) the JIT holds what it held at the snapshot plus blocks compiled
// since, and the snapshot's facts. A block depends only on its start address, the CPU flags, the
// words it was compiled from and those facts, so each block whose words the restore leaves alone
// is what the re-run would compile from them, with the facts the first run had. A block over a
// restored word that differs goes, and the re-run compiles it again when it runs there, as the
// first run did. Facts are never mixed: without (1) nothing is kept on this rule. The instruction
// cache emulation is restored by the state load; the JIT never follows its fills, only its
// invalidations (icbi, flash invalidate), and those move the generation.
//
// YG_KEEPJIT picks the rule, for A/B runs (never what the game computes, only what this machine
// recompiles): 0 = the old rule on every load; 2 = with (1), keep everything only when no
// compiled word differs, else the old rule; anything else (the default) = the rule above.
class CodeKeepCheck
{
public:
  // `possible` is condition (1). With it false, Compare does nothing.
  CodeKeepCheck(const JitInterface& jit, bool possible) : m_jit(jit), m_possible(possible) {}
  // `length` bytes at `physical` (a multiple of 4) are about to go from `live` to `saved`.
  void Compare(u32 physical, const u8* live, const u8* saved, u32 length);
  static CodeKeepCheck ForSnapshot(const JitInterface& jit, u64 generation);
  CodeKept Invalidate(Core::System& system, u64 generation,
                      const std::vector<u32>& changed_blocks) const;
  bool Possible() const { return m_possible; }
  // Invalidate needs only the compiled words that differ (Compare), not every changed 4 KB block:
  // pages without compiled code need not be compared.
  bool OnlyCodeMatters() const;
  // Every block survives: possible, and no compiled word differs.
  bool KeepAll() const { return m_possible && m_changed_code.empty(); }
  // With Possible(): the physical addresses of compiled words that differ, in the order compared.
  const std::vector<u32>& ChangedCode() const { return m_changed_code; }

private:
  const JitInterface& m_jit;
  bool m_possible;
  std::vector<u32> m_changed_code;
};

// What a load did with compiled code, for YG_SNAPTIME.
enum class CodeKept
{
  All,          // every block kept
  AllButCode,   // kept all but the blocks over restored words that differ
  NotSince,     // the JIT dropped code or a fact since the snapshot: the old rule
  CodeChanged,  // YG_KEEPJIT=2 and a compiled word differs: the old rule
  Unknown,      // a snapshot from elsewhere (a keyframe), or YG_KEEPJIT=0: the old rule
};

// A full machine image at a frame boundary: the keyframe a host sends to a player joining mid-game.
// NAND contents are sent separately.
struct DeviceSnapshot
{
  Common::UniqueBuffer<u8> state;
  size_t state_size = 0;
  std::vector<u8> l1_cache;
  Common::JoinLayout layout;
  std::shared_ptr<VideoPin> video;
};

struct MachineImage
{
  std::shared_ptr<const DeviceSnapshot> pin;
  Common::JoinLayout layout;
  std::vector<u8> video;
  bool network = false;
  bool prepared = false;
  std::string header;
  u64 nand = 0;
  bool Materialize();
  std::vector<u8> state;
  std::vector<u8> mem1;
  std::vector<u8> mem2;
  std::vector<u8> l1_cache;
};

// A ring of snapshots keyed by frame number. Saving overwrites the oldest slot.
class SnapshotRing
{
public:
  explicit SnapshotRing(std::size_t slots);
  ~SnapshotRing();
  SnapshotRing(const SnapshotRing&) = delete;
  SnapshotRing& operator=(const SnapshotRing&) = delete;

  // A recovery point must survive loss of the active copy-on-write tracker.
  struct RecoveryCopy
  {
    const RegionRing& owner;
    std::size_t bytes = 0;
    bool fail_state_for_test = false;
  };
  enum class SaveResult
  {
    Failed,
    Saved,
    Allocated,  // Successful, but had to arm tracking or grow buffers.
  };
  SaveResult Save(Core::System& system, s64 frame, RecoveryCopy* recovery = nullptr,
                  bool portable = false);
  // Share the immutable device buffer. Only the worker waits for video or copies RAM.
  u64 BeginExport(s64 frame, MachineImage* image) const;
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
  // The same, hashed on a worker thread for a copy-on-write snapshot (Cow::StartChecksum): the
  // first call for `frame` starts it and returns nullopt, later calls return nullopt until it is
  // done, then the checksum (and block map) once. Other snapshots, or when no worker can start,
  // are hashed at once as RamChecksum.
  std::optional<u64> RamChecksumAsync(s64 frame, std::vector<u16>* blocks);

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
    std::shared_ptr<DeviceSnapshot> devices = std::make_shared<DeviceSnapshot>();
    std::vector<u8> imported_video;
    u64 nand_journal_mark = 0;  // NAND journal position at save time
    // Copy-on-write snapshot id for MEM1/MEM2, or 0 when they are copied into mem1/mem2.
    u64 cow_id = 0;
    // The state holds a next-gen dual core stream snapshot (VideoCommon_IsStreamSnapshot) rather
    // than a full state; a load must read it the way it was written.
    bool stream = false;
    // JitInterface::CodeGeneration() when saved (or last loaded); 0 when unknown (an image from
    // elsewhere), which never matches.
    u64 jit_generation = 0;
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
  // The worker checksum in flight (RamChecksumAsync): its snapshot and frame (0, -1: none).
  u64 m_checksum_cow_id = 0;
  s64 m_checksum_frame = -1;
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
void OnFrameBoundary(const Core::CPUThreadGuard& guard, std::optional<u32> hook = std::nullopt);
// This thread's FPCR (ARM64) or MXCSR (x86-64); for tests.
u64 HostFloatControlForTests();
// At a boundary, on the CPU thread: how long the game itself held the shown frame that just ended
// past one video frame (Events::GameHeldMs; 0 for a re-run), in ms and in video frames.
double LastFrameHeldMs();
int LastFrameHeldFrames();
}  // namespace Rollback
