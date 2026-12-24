// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Copy-on-write rollback snapshots of guest RAM (MEM1 and MEM2).
//
// A snapshot write-protects guest RAM in every host mapping of it (host views and the JIT's fastmem
// views). The first write to a page afterwards faults; the fault handler saves the page's old
// contents in the newest snapshot's undo log, makes the page writable, and the write is retried.
// So a snapshot costs only the pages that change after it, not all of RAM.
//
// Invariant: every page is either read-only in every view or already saved in the newest log.
// Pages that change every frame stay writable and are copied up front at each snapshot ("hot
// pages"), because a fault costs far more than a page copy.
//
// Saves and restores go through a private, never-protected mapping of RAM. Pages are host pages
// (4 KB on x86-64, 16 KB on Apple Silicon).
//
// Kernel writes into guest RAM (e.g. read() into an IOS buffer) fail instead of faulting, so such
// code must call PrepareHostWrite first.
//
// Threading: the CPU thread drives this, but faults can arrive on any thread (the Mach exception
// thread on macOS), so all state is behind a lock. One snapshot ring owns the tracker at a time.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "Common/CommonTypes.h"

namespace Core
{
class System;
}

namespace Rollback::Cow
{
// A tracked region of guest physical memory and its private, never-protected mapping.
struct Area
{
  u8* alias;
  u32 physical_address;
  u32 size;
};

// One host mapping of guest physical memory. Non-writeable views are ignored: Dolphin's own fault
// handling owns writes through them.
struct View
{
  u8* base;
  u32 physical_address;
  u32 size;
  bool writeable;
};

// The host page size, which is the granularity of protection and of the undo logs.
std::size_t PageSize();

// Starts tracking `areas` through `views` for `owner` (a snapshot ring) and write-protects them.
// False if another owner is tracking, the platform has no fault handler, or the layout is unaligned
// or has more than 64 views.
// For Region with Whole recovery, areas are the full RAM banks and only undo_areas enter
// per-frame logs. Other pages are watched solely for the next recovery copy.
bool Arm(const void* owner, const std::vector<Area>& areas, const std::vector<View>& views,
         std::span<const Area> undo_areas = {});
// Arm over MEM1 and MEM2 of the running machine.
bool ArmForSystem(Core::System& system, const void* owner, std::span<const Area> undo_areas = {});
// Update the same independent RAM buffers after an initial full copy, while the GPU is synced.
// Returns bytes copied, or nullopt if the caller must take a full copy.
std::optional<std::size_t> RefreshRecovery(const void* owner, std::span<u8> mem1,
                                           std::span<u8> mem2);
// Stops tracking if `owner` holds it: RAM is writable again and every log is dropped.
void Disarm(const void* owner);
bool IsArmedFor(const void* owner);

// Opens an empty undo log. Returns its id, or 0 if tracking stopped or re-protection failed.
u64 Snapshot();
bool Has(u64 id);
// Puts RAM back as it was at snapshot `id`, calling changed() once for each granule
// (UndoLog::GRANULE bytes, or the page if smaller) written since that differs, just before it is
// overwritten: `live` holds its current bytes and `saved` the ones it gets back. Granules that
// already match are neither reported nor written. Calls come in no particular address order.
// Newer snapshots are dropped and `id` becomes the newest, with an empty log. False if `id` is
// not held or re-protection failed after writing RAM.
using ChangedBlock =
    std::function<void(u32 physical_address, u32 length, const u8* live, const u8* saved)>;
// `alongside`, if set, runs once during the restore, on a helper thread when one is free; it must
// not touch tracked RAM (the L1 cache, for one). It runs even when the restore fails.
//
// `mask`, if set, picks per granule which of its bytes go back (bit b = byte b; 64-byte granules
// only): ~0 all of it, 0 none, else those bytes alone. The rest keep their live bytes, and the
// snapshot becomes RAM as restored. `changed` sees a granule only if a byte that goes back differs.
// For a restore of part of RAM (a gameplay region set): Brawl Online's region mode.
using RestoreMask = std::function<u64(u32 physical_address)>;
bool Restore(u64 id, const ChangedBlock& changed, const std::function<void()>& alongside = {},
             const RestoreMask& mask = {});
// Forgets snapshot `id`; its saved pages merge into the next older snapshot's log. While a worker
// checksum hashes `id`, the drop waits until it ends.
void Drop(u64 id);
// RamChecksum (Rollback.h) of RAM as it was at snapshot `id`, rebuilt from live RAM and the logs.
// With `blocks`, also its block map, the same as RamChecksum's.
std::optional<u64> Checksum(u64 id, std::vector<u16>* blocks = nullptr);

// Worker only. A full copy yields to faults and restores between batches. Eviction, rewind
// or disarm cancels the copy rather than delaying the CPU or using a newer snapshot.
bool CopyRam(u64 id, std::vector<u8>* mem1, std::vector<u8>* mem2);

// The same checksum and block map, hashed on a worker thread so the caller's frame doesn't pay
// for all of RAM. The worker takes the lock for one batch of pages at a time, so writes, restores
// and drops can land between batches; each batch reads each page as it was at `id` then. False
// if `id` is not held or another worker checksum is running.
bool StartChecksum(u64 id);
struct ChecksumResult
{
  u64 hash = 0;
  std::vector<u16> blocks;
};
enum class ChecksumProgress
{
  None,     // no worker checksum of `id` started (or its result was already taken)
  Running,  // not done yet
  Done,     // *result filled, handed out once
  Abandoned,  // `id` was rewound away or tracking stopped before the worker finished
};
ChecksumProgress TakeChecksum(u64 id, ChecksumResult* result);
// Tests: pages per worker batch (0: the default), and a call on the worker between batches.
void SetChecksumBatchForTest(std::size_t pages, std::function<void()> between_batches);
// Tests: the fewest open pages whose shadow compares are shared with helper threads (0: the
// default), when there are helpers (YG_COW_DIFF_THREADS).
void SetParallelDiffPagesForTest(std::size_t pages);
// Tests: granule saves on or off (YG_COW_GRANULES=1 sets the default). Only while disarmed.
void SetGranuleSavesForTest(bool on);
// Fail the next re-protection of an open page, even if all open pages are hot.
void FailNextReprotectForTest();

// Called first by the fault handlers. True if `address` is a protected page of tracked RAM; the
// page is then saved and made writable so the faulting write can be retried.
bool HandleFault(uintptr_t address);
// Call before a system call writes [ptr, ptr + size) of guest RAM (the kernel fails on a protected
// page instead of faulting). Saves and unprotects those pages.
void PrepareHostWrite(const void* ptr, std::size_t size);

// Memmap calls this when the host mappings of guest RAM change.
void OnMappingsChanged(Core::System& system);
// Stops tracking regardless of owner. Must run before the mappings are removed and before the CPU
// thread (and its fault handler) exits.
void StopTracking();

struct Counters
{
  u64 faults = 0;
  u64 fault_ns = 0;  // in the handler, after the OS delivered the fault (rig trace)
  u64 pages_recorded = 0;  // saved by faults
  u64 pages_copied = 0;    // hot pages copied up front (with granule saves: shadows made)
  u64 pages_diffed = 0;    // shadowed pages compared with their shadows (granule saves)
  u64 granules_logged = 0;  // granules those comparisons logged
  u64 pages_reprotected = 0;
  u64 remaps = 0;  // mapping changes while armed
};
Counters GetCounters();
}  // namespace Rollback::Cow
