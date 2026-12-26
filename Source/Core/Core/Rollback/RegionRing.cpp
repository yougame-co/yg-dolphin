// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/RegionRing.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iterator>

#include "Common/Logging/Log.h"
#include "Common/PictureGap.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

// BRAWLBACK exists only when the Brawl Online core is built in; plain Orca logs these as ROLLBACK.
#ifdef ORCA_BRAWL_ONLINE
#define REGION_RING_LOG BRAWLBACK
#else
#define REGION_RING_LOG ROLLBACK
#endif

namespace Rollback
{
namespace
{
constexpr u32 GRANULE = 64;
constexpr u32 PHYSICAL_MASK = 0x1FFFFFFFu;
constexpr u32 MEM2_PHYSICAL = 0x10000000u;
constexpr std::size_t NONE = SIZE_MAX;

// Her kRollbackSPRs (DeltaSaveSlot.cpp:309-313).
constexpr std::array<u32, 18> SPRS{
    SPR_LR,       SPR_CTR,       SPR_DSISR,     SPR_DAR,       SPR_SRR0,     SPR_SRR0 + 1,
    SPR_SPRG0,    SPR_SPRG0 + 1, SPR_SPRG0 + 2, SPR_SPRG0 + 3, SPR_GQR0,     SPR_GQR0 + 1,
    SPR_GQR0 + 2, SPR_GQR0 + 3,  SPR_GQR0 + 4,  SPR_GQR0 + 5,  SPR_GQR0 + 6, SPR_GQR0 + 7,
};

// Bytes [lo, hi) of a granule as a mask.
u64 Bits(u32 lo, u32 hi)
{
  const u32 n = hi - lo;
  return n >= 64 ? ~u64{0} : ((u64{1} << n) - 1) << lo;
}
}  // namespace

void RegionRing::Cpu::Save(const PowerPC::PowerPCState& ppc)
{
  std::copy(std::begin(ppc.gpr), std::end(ppc.gpr), gpr.begin());
  for (std::size_t i = 0; i < ps.size(); ++i)
    ps[i] = {ppc.ps[i].PS0AsU64(), ppc.ps[i].PS1AsU64()};
  std::copy(std::begin(ppc.cr.fields), std::end(ppc.cr.fields), cr.begin());
  fpscr = ppc.fpscr.Hex;
  xer_ca = ppc.xer_ca;
  xer_so_ov = ppc.xer_so_ov;
  xer_stringctrl = ppc.xer_stringctrl;
  for (std::size_t i = 0; i < SPRS.size(); ++i)
    spr[i] = ppc.spr[SPRS[i]];
}

void RegionRing::Cpu::Restore(PowerPC::PowerPCState& ppc) const
{
  std::copy(gpr.begin(), gpr.end(), std::begin(ppc.gpr));
  for (std::size_t i = 0; i < ps.size(); ++i)
    ppc.ps[i].SetBoth(ps[i][0], ps[i][1]);
  std::copy(cr.begin(), cr.end(), std::begin(ppc.cr.fields));
  const bool rounding_changed = ppc.fpscr.Hex != fpscr;
  ppc.fpscr.Hex = fpscr;
  if (rounding_changed)
    PowerPC::RoundingModeUpdated(ppc);
  ppc.xer_ca = xer_ca;
  ppc.xer_so_ov = xer_so_ov;
  ppc.xer_stringctrl = xer_stringctrl;
  for (std::size_t i = 0; i < SPRS.size(); ++i)
    ppc.spr[SPRS[i]] = spr[i];
}

RegionRing::RegionRing() = default;

RegionRing::~RegionRing()
{
  End();
}

std::size_t RegionRing::GranuleOf(u32 physical_address) const
{
  if (physical_address < m_mem1_size)
    return physical_address / GRANULE;
  if (physical_address >= MEM2_PHYSICAL && physical_address - MEM2_PHYSICAL < m_mem2_size)
    return m_mem1_size / GRANULE + (physical_address - MEM2_PHYSICAL) / GRANULE;
  return NONE;
}

u64 RegionRing::MaskOf(u32 physical_address) const
{
  const std::size_t g = GranuleOf(physical_address);
  return g < m_masks.size() ? m_masks[g] : 0;
}

bool RegionRing::WholePage(u32 physical_page) const
{
  const std::size_t page = GranuleOf(physical_page) / (Cow::PageSize() / GRANULE);
  return page < m_whole_pages.size() && m_whole_pages[page];
}

bool RegionRing::InSetForTest(u32 physical_address) const
{
  return (MaskOf(physical_address & ~(GRANULE - 1)) >> (physical_address % GRANULE)) & 1;
}

void RegionRing::Classify(u32 mem1_size, u32 mem2_size, const Ranges& set, const Ranges& exclude)
{
  m_mem1_size = mem1_size;
  m_mem2_size = mem2_size;
  m_masks.assign((std::size_t{mem1_size} + mem2_size) / GRANULE, 0);

  const auto apply = [&](u32 effective, u32 size, bool add) {
    u64 p = effective & PHYSICAL_MASK;
    const u64 end = p + size;
    while (p < end)
    {
      const u64 start = p & ~u64{GRANULE - 1};
      const std::size_t g = GranuleOf(static_cast<u32>(p));
      if (g != NONE)
      {
        const u64 bits = Bits(static_cast<u32>(p - start),
                              static_cast<u32>(std::min<u64>(end, start + GRANULE) - start));
        u64& mask = m_masks[g];
        mask = add ? (mask | bits) : (mask & ~bits);
      }
      p = start + GRANULE;
    }
  };
  for (const auto& [address, size] : set)
    apply(address, size, true);
  // Excludes after every add: a byte excluded is out whichever range brought it in.
  for (const auto& [address, size] : exclude)
    apply(address, size, false);

  const std::size_t per_page = Cow::PageSize() / GRANULE;
  m_whole_pages.assign(m_masks.size() / per_page, 0);
  for (std::size_t page = 0; page < m_whole_pages.size(); ++page)
  {
    const auto first = m_masks.begin() + static_cast<std::ptrdiff_t>(page * per_page);
    m_whole_pages[page] = std::all_of(first, first + static_cast<std::ptrdiff_t>(per_page),
                                      [](u64 mask) { return mask == ~u64{0}; });
  }
}

void RegionRing::ClassifyForTest(u32 mem1_size, u32 mem2_size, const Ranges& set,
                                 const Ranges& exclude)
{
  Classify(mem1_size, mem2_size, set, exclude);
}

bool RegionRing::Begin(Core::System& system, const Ranges& set, const Ranges& exclude, bool recovery)
{
  End();
  auto& memory = system.GetMemory();
  Classify(memory.GetRamSizeReal(), memory.GetEXRAM() ? memory.GetExRamSizeReal() : 0, set,
           exclude);
  if (memory.HasPageTableMappings())
    return false;

  // Round after exclusions, coalescing adjacent pages separately in each bank. The last page
  // can contain live bytes outside the set; Cow's restore mask leaves those untouched.
  const u32 page = static_cast<u32>(Cow::PageSize());
  std::vector<Cow::Area> areas;
  std::size_t full = 0, partial = 0, pages = 0;
  const auto bank = [&](u32 base, u32 size) {
    if (!size)
      return true;
    u8* alias = memory.GetRollbackAlias(base != 0);
    if (!alias)
      return false;
    for (u32 offset = 0; offset < size; offset += page)
    {
      const auto before = full + partial;
      for (u32 i = 0; i < page; i += GRANULE)
      {
        const u64 mask = MaskOf(base + offset + i);
        full += mask == ~u64{0};
        partial += mask != 0 && mask != ~u64{0};
      }
      if (full + partial == before)
        continue;
      ++pages;
      if (offset && !areas.empty() &&
          areas.back().physical_address + areas.back().size == base + offset)
        areas.back().size += page;
      else
        areas.push_back({alias + offset, base + offset, page});
    }
    return true;
  };
  if (!bank(0, m_mem1_size) || !bank(MEM2_PHYSICAL, m_mem2_size))
    return false;
  if (areas.empty())
    return false;
  bool armed;
  if (recovery)
  {
    armed = Cow::ArmForSystem(system, this, areas);
  }
  else
  {
    std::vector<Cow::View> views;
    for (const auto& view : memory.GetGuestRamViews())
      views.push_back({view.base, view.physical_address, view.size, view.writeable});
    armed = Cow::Arm(this, areas, views);
  }
  if (!armed)
  {
    ERROR_LOG_FMT(REGION_RING_LOG, "Region snapshots: could not arm copy-on-write tracking");
    return false;
  }
  INFO_LOG_FMT(REGION_RING_LOG,
               "Region snapshots: {} set ranges, {} excludes; {} whole granules, {} partial, "
               "{} pages in {} runs",
               set.size(), exclude.size(), full, partial, pages, areas.size());
  m_r1_mismatch = 0;
  m_active = true;
  m_saves = m_loads = m_last_load_pages = m_total_load_pages = 0;
  m_load_ms = 0;
  return true;
}

void RegionRing::DropAll()
{
  for (const Slot& slot : m_slots)
    Cow::Drop(slot.cow_id);
  m_slots.clear();
}

void RegionRing::End()
{
  if (!m_active)
    return;
  DropAll();
  Cow::Disarm(this);
  m_active = false;
}

void RegionRing::Save(Core::System& system, s64 tag)
{
  const Common::PictureGap::Scope gap(Common::PictureGap::Work::Rollback);
  if (!m_active || !Cow::IsArmedFor(this))
  {
    // Tracking stopped under us (emulation stopping, a RAM remap): nothing to roll back to.
    m_slots.clear();
    return;
  }
  if (static_cast<int>(m_slots.size()) >= SLOTS)
  {
    Cow::Drop(m_slots.front().cow_id);
    m_slots.pop_front();
  }
  Slot slot;
  slot.cow_id = Cow::Snapshot();
  if (!slot.cow_id)
  {
    m_slots.clear();
    return;
  }
  slot.tag = tag;
  slot.jit_generation = JitInterface::CodeGeneration();
  slot.cpu.Save(system.GetPPCState());
  m_slots.push_back(slot);
  ++m_saves;
}

bool RegionRing::Load(Core::System& system, int back)
{
  const Common::PictureGap::Scope gap(Common::PictureGap::Work::Rollback);
  if (!Cow::IsArmedFor(this))
  {
    m_slots.clear();
    return false;
  }
  if (!m_active || back < 0 || back >= Count())
  {
    ERROR_LOG_FMT(REGION_RING_LOG, "Region snapshots: load {} back with {} slots{}", back, Count(),
                  m_active ? "" : " (not in region mode)");
    return false;
  }
  const auto start = std::chrono::steady_clock::now();
  const std::size_t target = m_slots.size() - 1 - static_cast<std::size_t>(back);
  Slot& slot = m_slots[target];
  auto& ppc = system.GetPPCState();
  if (slot.cpu.gpr[1] != ppc.gpr[1])
  {
    ++m_r1_mismatch;
    ERROR_LOG_FMT(REGION_RING_LOG, "Region load: slot r1 {:08x} differs from live r1 {:08x}",
                  slot.cpu.gpr[1], ppc.gpr[1]);
    return false;
  }
  auto code = CodeKeepCheck::ForSnapshot(system.GetJitInterface(), slot.jit_generation);
  std::vector<u32> blocks;
  const u64 put_back_before = Cow::GetCounters().pages_put_back;
  Cow::RestoreHints hints;
  hints.whole_page = [this](u32 physical_page) { return WholePage(physical_page); };
  if (code.OnlyCodeMatters())
  {
    hints.report_page = [&jit = system.GetJitInterface(),
                         size = static_cast<u32>(Cow::PageSize())](u32 physical_page) {
      return jit.MayHaveCompiledCodeInPageRange(physical_page, size);
    };
  }
  const bool ok = Cow::Restore(
      slot.cow_id,
      [&](u32 physical, u32 length, const u8* live, const u8* saved) {
        code.Compare(physical, live, saved, length);
        const u32 block = physical & ~4095u;
        if (blocks.empty() || blocks.back() != block)
          blocks.push_back(block);
      },
      {}, [this](u32 physical) { return MaskOf(physical); }, hints);
  // A re-protection failure can come after RAM changed. Whole recovery must not reuse
  // compiled code for words that already match its image because of this restore.
  std::sort(blocks.begin(), blocks.end());
  blocks.erase(std::unique(blocks.begin(), blocks.end()), blocks.end());
  code.Invalidate(system, slot.jit_generation, blocks);
  if (!ok)
  {
    ERROR_LOG_FMT(REGION_RING_LOG, "Region snapshots: the snapshot {} back (tag {}) is gone", back,
                  slot.tag);
    m_slots.clear();
    return false;
  }
  slot.jit_generation = JitInterface::CodeGeneration();
  // Only restore the loop-top registers. Keep the live slice, interrupts and devices.
  slot.cpu.Restore(ppc);
  // Cow dropped the newer snapshots; the target is the newest now.
  m_slots.resize(target + 1);
  ++m_loads;
  m_last_load_pages = Cow::GetCounters().pages_put_back - put_back_before;
  m_total_load_pages += m_last_load_pages;
  m_load_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                   .count();
  return true;
}

int RegionRing::SlotsBackForTag(s64 tag) const
{
  if (tag == NO_TAG)
    return -1;
  for (int back = 0; back < Count(); ++back)
  {
    if (m_slots[m_slots.size() - 1 - static_cast<std::size_t>(back)].tag == tag)
      return back;
  }
  return -1;
}

std::vector<std::pair<std::string, double>> RegionRing::Stats() const
{
  return {
      {"r1_mismatch", static_cast<double>(m_r1_mismatch)},
      {"saves", static_cast<double>(m_saves)},
      {"loads", static_cast<double>(m_loads)},
      {"last_load_pages", static_cast<double>(m_last_load_pages)},
      {"load_pages", static_cast<double>(m_total_load_pages)},
      {"load_ms", m_load_ms},
  };
}

std::vector<std::pair<u32, u64>> RegionRing::PartialGranules() const
{
  std::vector<std::pair<u32, u64>> out;
  const std::size_t mem1_granules = m_mem1_size / GRANULE;
  for (std::size_t g = 0; g < m_masks.size(); ++g)
  {
    const u64 bits = m_masks[g];
    if (!bits || bits == ~u64{0})
      continue;
    const u32 physical = g < mem1_granules ?
                             static_cast<u32>(g * GRANULE) :
                             MEM2_PHYSICAL + static_cast<u32>((g - mem1_granules) * GRANULE);
    out.emplace_back(physical | 0x80000000u, bits);
  }
  return out;
}

RegionRing& GameplayRegionRing()
{
  static RegionRing ring;
  return ring;
}
}  // namespace Rollback
