// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Store-time write marks (DESIGN-write-marks).
//
// One byte per 64-byte granule of guest physical memory (0x00000000-0x1FFFFFFF, 8 MB, touched
// sparsely), and one page byte per 4 KB of it (PageMap(), 128 KB): a writer marks the granules first,
// then their page, so a save only looks at the granule marks of pages whose page byte is set. Every
// guest store marks the granules it writes: JIT stores (Jit64 emits the mark next
// to each store, compiled in from a match's setup), the interpreter and JIT slow paths
// (MMU::WriteToHardware) and host writers that announce themselves (Cow::PrepareHostWrite,
// MemoryManager::GetWritePointerForRange). Marks are compiled into JIT code only once a match is
// set up, so offline play and every non-online game run the code they ran before.
//
// Modes (YG_WRITE_MARKS):
//   2 (default)  step 2: a save or load finds a hot page's changed granules from its marks, comparing
//                only the marked granules with the shadow. A rolling audit (YG_WM_AUDIT=N, default
//                32) still compares every granule of 1/N of the hot pages each time and checks the
//                marks against it; one change without a mark puts the session back on the full
//                compare for good (logged with the writer's address range).
//   1            step 1: the full compare, every page audited against the marks (A/B, measuring).
//   0            off: no marks anywhere (the kill switch). BO builds default to this
//                (WriteMarks.cpp EnvMode).
// Marks drive only while JIT code is compiled with them (JitMarks()); otherwise the full compare
// runs as before.
//
// Not covered (each shows up as an audit miss, and the session falls back): JitArm64 (marks stay
// off there), the data cache emulation's write-back, and host writers that write through a raw
// pointer without announcing themselves.

#pragma once

#include <cstddef>
#include <string>

#include "Common/CommonTypes.h"

namespace Core
{
class System;
}

namespace Rollback::WriteMarks
{
constexpr u32 GRANULE_SHIFT = 6;
constexpr u32 GRANULE = 1u << GRANULE_SHIFT;
constexpr u32 PHYSICAL_MASK = 0x1FFFFFFF;
constexpr std::size_t ENTRIES = (std::size_t{PHYSICAL_MASK} + 1) >> GRANULE_SHIFT;
// Page bytes: one per 4 KB of physical memory, whatever the host page size.
constexpr u32 MARK_PAGE_SHIFT = 12;
constexpr std::size_t GRANULES_PER_PAGE = std::size_t{1} << (MARK_PAGE_SHIFT - GRANULE_SHIFT);
constexpr std::size_t PAGE_ENTRIES = ENTRIES >> (MARK_PAGE_SHIFT - GRANULE_SHIFT);
// The page bytes sit after the granule marks (and their slack), in the same allocation. A multiple
// of 64, like the map's start, so PageBias() works.
constexpr std::size_t PAGE_MAP_OFFSET = ENTRIES + 64;
// Sweeps are spread over this many snapshots: each sweeps 1/SWEEP_SLICES of every tracked area.
constexpr u64 SWEEP_SLICES = 64;

// Whether this build can emit marks at all (Jit64 only; JitArm64 and the interpreter-only
// builds keep them off, so the audit never reports a JIT it does not cover).
bool Supported();
// Tests whose subject is not the marks (e.g. JIT blocks kept across loads) turn them off, since
// arming a session clears the JIT's block cache to compile the marks in.
void SetSupportedForTest(bool supported);
void ResetSupportedForTest();

// The map (ENTRIES bytes plus slack, then the page bytes), allocated on first use, zero pages until
// written. 64-byte aligned.
u8* Map();
// The page bytes: PageMap()[PageIndexOf(physical)] is set once any granule of that 4 KB was marked.
inline u8* PageMap()
{
  return Map() + PAGE_MAP_OFFSET;
}

inline std::size_t IndexOf(u32 physical)
{
  return (physical & PHYSICAL_MASK) >> GRANULE_SHIFT;
}
inline std::size_t PageIndexOf(u32 physical)
{
  return (physical & PHYSICAL_MASK) >> MARK_PAGE_SHIFT;
}
// For JIT code: with t = Map() + IndexOf(physical) (a granule mark's address), (t >> 6) + PageBias()
// is PageMap() + PageIndexOf(physical), the page byte's address (the map is 64-byte aligned).
u64 PageBias();

// True while a session's marks are on (the audit runs, host writers mark).
bool Active();
// True while marks drive saves and loads: mode 2, a session on, JIT code compiled with marks, and
// no miss yet this session.
bool Driving();
// Mode 2's rolling audit: each compare (a save or a load) gets a number, and a page is compared in
// full when (page + number) % AuditEvery() == 0, so every hot page is audited every N compares.
u64 NextCompare();
std::size_t AuditEvery();
inline bool AuditsPage(u64 compare, std::size_t page, std::size_t every)
{
  return (page + compare) % every == 0;
}
// Mode 2's marks-driven pages, counted by Cow: pages whose marks gave the changed granules, and
// the granules found changed that way.
void NoteDriven(u64 pages, u64 changed);
// Tests: the mode (0-2) and the audit's N, and whether JIT code counts as compiled with marks.
void SetModeForTest(int mode);
void SetAuditEveryForTest(std::size_t every);
void SetJitMarksForTest(bool on);
// True once JIT code is compiled with marks: from a match's setup (EnableForSystem) or, late, from
// arming. Stays on for the rest of the process (no second block-cache clear at session end).
bool JitMarks();
// True while marks are on and YG_WM_COUNT=1: JIT stores also count themselves.
bool CountStores();

// Session start and end. Start/End toggle Active() and reset the counters; the System variants
// also set the PowerPC state fields the JIT reads and clear the JIT's block cache so blocks are
// compiled with (or without) marks. Safe from the CPU thread only (End skips the flush elsewhere).
void Start();
void End();
void StartForSystem(Core::System& system);
// Compiles marks into JIT code from now on: sets the PowerPC state fields the JIT reads and clears
// the block cache once. Called at a match's setup, before the match loads (Omc::Match), so JIT
// warm-up compiles the match with marks and the session's first frames recompile nothing.
void EnableForSystem(Core::System& system);
void EndForSystem(Core::System& system);

// Host and slow-path writers: marks [physical, physical + size). Relaxed atomic byte stores, so
// writers on other threads (GPU, DSP, IOS) are fine.
void MarkPhysical(u32 physical, std::size_t size);

// Mark kinds, a counter for YG_SNAPTIME=1 runs: why marked granules turn out unchanged. Beside the
// marks, one byte per granule says what wrote it since its marks were last taken: a JIT or
// slow-path store that wrote the bytes already there (KIND_SAME), one that changed them
// (KIND_CHANGED), dcbz (KIND_DCBZ), or a host writer (KIND_HOST, MarkPhysical). Each compare that
// takes a granule's mark classes it (KindClass) and clears its byte. Nothing a save or load does
// depends on them; with YG_SNAPTIME off no JIT code reads or writes them.
constexpr u8 KIND_SAME = 1;
constexpr u8 KIND_CHANGED = 2;
constexpr u8 KIND_DCBZ = 4;
constexpr u8 KIND_HOST = 8;
// Classes, most telling first: a value-changing store (on an unchanged granule: changed, then
// restored before the save), only same-value stores, dcbz, a host writer, nothing recorded.
enum KindClass : std::size_t
{
  CLASS_CHANGING,
  CLASS_SAME,
  CLASS_DCBZ,
  CLASS_HOST,
  CLASS_NONE,
  KIND_CLASSES
};
inline std::size_t ClassOf(u8 kind)
{
  return (kind & KIND_CHANGED) ? CLASS_CHANGING :
         (kind & KIND_SAME)    ? CLASS_SAME :
         (kind & KIND_DCBZ)    ? CLASS_DCBZ :
         (kind & KIND_HOST)    ? CLASS_HOST :
                                 CLASS_NONE;
}
// Whether this process counts kinds (YG_SNAPTIME=1 and marks supported); JIT code is compiled
// with the kind stores only then.
bool CountKinds();
void SetCountKindsForTest(bool on);
// The kind bytes (ENTRIES plus slack, indexed like the marks), or null when not counting.
u8* KindMap();
// A slow-path store of `size` bytes at `physical` that did (same) or did not write what was there.
void NoteStoreKind(u32 physical, std::size_t size, bool same);
// For JIT stores: where guest RAM is (the physical view) and which physical addresses it may read
// there (below ram_end, or 0x10000000 + below exram_end; 0 when absent), refreshed at every
// match's setup (EnableForSystem), so code compiled once reads it at run time.
struct KindRam
{
  u8* base = nullptr;
  u32 ram_end = 0;
  u32 exram_end = 0;
};
KindRam* KindRamForJit();
// Marked granules taken by a compare, by class: [0] unchanged, [1] changed.
struct KindCounts
{
  u64 n[2][KIND_CLASSES]{};
};
void AddKindCounts(const KindCounts& counts);
KindCounts GetKindCounts();
// One line for the session's end, or empty when not counting.
std::string KindSummary();

// The audit. For one compared page at `physical` with `granules` granules, where `changed(g)`
// says whether granule g changed since the newest snapshot: counts misses and extras, notes the
// missed ranges, and clears the page's marks. `restore` says whether this compare ran for a load.
template <typename Changed>
void AuditPage(u32 physical, std::size_t granules, bool restore, Changed&& changed);

// Marks left on pages no compare looked at (cleared by Sweep, with their page bytes). Cow sweeps
// one slice of each tracked area per snapshot (SweepSlice), so every mark is looked at within
// SWEEP_SLICES snapshots and no single snapshot pays for all of RAM.
void Sweep(u32 physical, std::size_t size);
// Slice `slice` (of SWEEP_SLICES) of [physical, physical + size): 4 KB aligned pieces.
void SweepSlice(u32 physical, std::size_t size, u64 slice);
void NoteSnapshot();
u64 Snapshots();
// Clears one page's marks (and page bytes) without auditing it (a page with nothing to compare
// against).
void ClearPage(u32 physical, std::size_t granules);
// Clears the page bytes covering `granules` granules from `physical`. True if any was set. Done
// before reading the granule marks they cover: a writer marks granules then the page, so a mark
// landing after the read sets the page byte again and is seen next time.
bool TakePageBytes(u32 physical, std::size_t granules);

struct Stats
{
  int mode = 0;          // 1 audit only, 2 marks drive (0 never on)
  u64 snapshots = 0;
  u64 compares = 0;      // mode 2: saves and loads
  u64 driven_pages = 0;  // mode 2: page compares answered by marks
  u64 driven_changed = 0;
  u64 pages_audited = 0;
  u64 changed = 0;       // granules the shadow compare found changed (snapshots and loads)
  u64 marked_changed = 0;  // of those, marked
  u64 missed = 0;        // changed, not marked
  u64 extra = 0;         // marked, not changed
  u64 restore_changed = 0;
  u64 restore_missed = 0;
  u64 stray = 0;         // marks on pages no compare looked at
  u64 stores = 0;        // JIT stores counted (YG_WM_COUNT=1)
  bool fallback = false;  // a miss happened: the session is (mode 2) or would be (mode 1) on the full compare
  u64 fallback_snapshot = 0;
};
Stats GetStats();

// One summary line, or empty when marks were never on.
std::string Summary();

// Internal: shared by AuditPage.
void NoteAudit(u32 physical, std::size_t granules, bool restore, u64 changed, u64 marked_changed,
               u64 missed, u64 extra, const u64* missed_words, std::size_t words);

template <typename Changed>
void AuditPage(u32 physical, std::size_t granules, bool restore, Changed&& changed)
{
  u8* const map = Map();
  if (!map)
    return;
  TakePageBytes(physical, granules);
  u8* const marks = map + IndexOf(physical);
  // Mark kinds: tallied for saves (loads only clear them).
  if (u8* const kind_map = KindMap())
  {
    u8* const kinds = kind_map + IndexOf(physical);
    KindCounts counts;
    for (std::size_t g = 0; g < granules; ++g)
    {
      if (marks[g] && !restore)
        ++counts.n[changed(g) ? 1 : 0][ClassOf(kinds[g])];
      kinds[g] = 0;
    }
    AddKindCounts(counts);
  }
  u64 n_changed = 0, n_marked_changed = 0, n_missed = 0, n_extra = 0;
  u64 missed_words[4]{};  // up to 256 granules (16 KB pages)
  for (std::size_t g = 0; g < granules; ++g)
  {
    const bool mark = marks[g] != 0;
    const bool moved = changed(g);
    if (moved)
    {
      ++n_changed;
      if (mark)
        ++n_marked_changed;
      else
      {
        ++n_missed;
        if (g < 256)
          missed_words[g / 64] |= u64{1} << (g % 64);
      }
    }
    else if (mark)
    {
      ++n_extra;
    }
    marks[g] = 0;
  }
  NoteAudit(physical, granules, restore, n_changed, n_marked_changed, n_missed, n_extra,
            missed_words, 4);
}
}  // namespace Rollback::WriteMarks
