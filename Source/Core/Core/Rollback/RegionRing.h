// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Gameplay-only ("region mode") rollback snapshots for Brawl Online's core gameplay session
// (BrawlOnline::Engine's BeginRegionMode / SaveFrame / LoadFrame), on Orca's copy-on-write
// tracker (Cow.h).
//
// A slot is the guest RAM of a set of ranges (the session's gp-v29 region set) plus the main
// thread's registers at a loop top. Nothing else goes back on a load: time, devices, the GPU and
// audio keep running forward, and every byte outside the set (or excluded from it, the plugin's
// mailbox included) keeps its live value. That is what her Dolphin's RollbackManager does in
// region mode (RollbackManager.cpp:701-880, 1020-1030, 1539-2093; DeltaSaveSlot.cpp:309-340), so
// the bytes a stock Brawl Online client restores are exactly the bytes this restores.
//
// Cow tracks pages intersecting the set; a load passes Cow a per-granule mask so only set bytes are
// written. The ring has 8 slots (her NUM_SAVE_SLOTS = MAX_ROLLBACK_FRAMES + 1).
//
// CPU thread only.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

namespace Core
{
class System;
}

namespace PowerPC
{
struct PowerPCState;
}

namespace Rollback
{
class RegionRing
{
public:
  static constexpr int SLOTS = 8;
  static constexpr s64 NO_TAG = INT64_MIN;
  // (effective address, size), as BrawlOnline::Engine::Ranges.
  using Ranges = std::vector<std::pair<u32, u32>>;

  // The main thread's registers a slot keeps (her SaveCPURegisters: GPRs, paired singles, CR,
  // FPSCR, XER and 18 SPRs a game changes without MMU or mode side effects).
  struct Cpu
  {
    void Save(const PowerPC::PowerPCState& ppc);
    void Restore(PowerPC::PowerPCState& ppc) const;

    std::array<u32, 32> gpr{};
    std::array<std::array<u64, 2>, 32> ps{};
    std::array<u64, 8> cr{};
    u32 fpscr = 0;
    u8 xer_ca = 0;
    u8 xer_so_ov = 0;
    u16 xer_stringctrl = 0;
    std::array<u32, 18> spr{};
  };

  RegionRing();
  ~RegionRing();
  RegionRing(const RegionRing&) = delete;
  RegionRing& operator=(const RegionRing&) = delete;

  // Arms tracking on the pages of the set and starts region saves of `set` minus
  // `exclude`. The ring starts empty. False (and logged) if tracking could not be armed.
  // With recovery, also watch writes outside the set without rolling them back.
  bool Begin(Core::System& system, const Ranges& set, const Ranges& exclude, bool recovery = false);
  // Stops region saves: the ring empties and RAM is writable again.
  void End();
  bool Active() const { return m_active; }

  // Takes a slot of the set and the registers now, tagged `tag`, as the newest; the oldest goes
  // past SLOTS.
  void Save(Core::System& system, s64 tag);
  // Puts the set (minus excludes) and the registers back as they were `back` slots before the
  // newest (0 <= back < Count()); the newer slots go and the target becomes the newest.
  bool Load(Core::System& system, int back);
  // omc can load before saving the next frame, so a one-frame rollback can target slot 0
  // (the newest snapshot). Return -1 when the tag is absent.
  int SlotsBackForTag(s64 tag) const;
  int Count() const { return static_cast<int>(m_slots.size()); }

  // End-of-session numbers: saves, loads, pages put back (last and total), ms in loads.
  std::vector<std::pair<std::string, double>> Stats() const;
  // Granules of the set that hold excluded bytes, as (granule address, keep-mask of set bytes).
  std::vector<std::pair<u32, u64>> PartialGranules() const;

  // Tests: how a physical byte is classed (0 outside the set, 1 in it).
  bool InSetForTest(u32 physical_address) const;
  // Tests: the mask Load passes Cow for the granule at `physical_address`.
  u64 RestoreMaskForTest(u32 physical_address) const { return MaskOf(physical_address); }
  // Tests: build the classification with given RAM sizes and no tracking.
  void ClassifyForTest(u32 mem1_size, u32 mem2_size, const Ranges& set, const Ranges& exclude);

private:
  struct Slot
  {
    u64 cow_id = 0;
    u64 jit_generation = 0;
    s64 tag = NO_TAG;
    Cpu cpu;
  };

  void Classify(u32 mem1_size, u32 mem2_size, const Ranges& set, const Ranges& exclude);
  // The granule index of a physical address, or SIZE_MAX outside MEM1/MEM2.
  std::size_t GranuleOf(u32 physical_address) const;
  u64 MaskOf(u32 physical_address) const;
  bool WholePage(u32 physical_page) const;
  void DropAll();

  bool m_active = false;
  u32 m_mem1_size = 0;
  u32 m_mem2_size = 0;
  // One bit per byte of each 64-byte granule, MEM1 followed by MEM2.
  std::vector<u64> m_masks;
  // Per host page, in the same order: every byte of it is in the set.
  std::vector<u8> m_whole_pages;
  std::deque<Slot> m_slots;

  u64 m_r1_mismatch = 0;
  u64 m_saves = 0;
  u64 m_loads = 0;
  u64 m_last_load_pages = 0;
  u64 m_total_load_pages = 0;
  double m_load_ms = 0;
};

// The one ring the Brawl Online engine drives.
RegionRing& GameplayRegionRing();
}  // namespace Rollback
