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
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Cow.h"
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

void SaveCpu(const PowerPC::PowerPCState& ppc, RegionRing::Cpu* out)
{
  std::copy(std::begin(ppc.gpr), std::end(ppc.gpr), out->gpr.begin());
  for (std::size_t i = 0; i < out->ps.size(); ++i)
    out->ps[i] = {ppc.ps[i].PS0AsU64(), ppc.ps[i].PS1AsU64()};
  std::copy(std::begin(ppc.cr.fields), std::end(ppc.cr.fields), out->cr.begin());
  out->fpscr = ppc.fpscr.Hex;
  out->xer_ca = ppc.xer_ca;
  out->xer_so_ov = ppc.xer_so_ov;
  out->xer_stringctrl = ppc.xer_stringctrl;
  for (std::size_t i = 0; i < SPRS.size(); ++i)
    out->spr[i] = ppc.spr[SPRS[i]];
}

void RestoreCpu(PowerPC::PowerPCState& ppc, const RegionRing::Cpu& in)
{
  std::copy(in.gpr.begin(), in.gpr.end(), std::begin(ppc.gpr));
  for (std::size_t i = 0; i < in.ps.size(); ++i)
    ppc.ps[i].SetBoth(in.ps[i][0], in.ps[i][1]);
  std::copy(in.cr.begin(), in.cr.end(), std::begin(ppc.cr.fields));
  const bool rounding_changed = ppc.fpscr.Hex != in.fpscr;
  ppc.fpscr.Hex = in.fpscr;
  if (rounding_changed)
    PowerPC::RoundingModeUpdated(ppc);
  ppc.xer_ca = in.xer_ca;
  ppc.xer_so_ov = in.xer_so_ov;
  ppc.xer_stringctrl = in.xer_stringctrl;
  for (std::size_t i = 0; i < SPRS.size(); ++i)
    ppc.spr[SPRS[i]] = in.spr[i];
}
}  // namespace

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
  if (g == NONE || g >= m_class.size())
    return 0;
  switch (m_class[g])
  {
  case 1:
    return ~u64{0};
  case 2:
  {
    const auto it = m_partial.find(g);
    return it == m_partial.end() ? 0 : it->second;
  }
  default:
    return 0;
  }
}

bool RegionRing::InSetForTest(u32 physical_address) const
{
  return (MaskOf(physical_address & ~(GRANULE - 1)) >> (physical_address % GRANULE)) & 1;
}

void RegionRing::Classify(u32 mem1_size, u32 mem2_size, const Ranges& set, const Ranges& exclude)
{
  m_mem1_size = mem1_size;
  m_mem2_size = mem2_size;
  m_class.assign((std::size_t{mem1_size} + mem2_size) / GRANULE, 0);
  m_partial.clear();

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
        u64 cur = m_class[g] == 1 ? ~u64{0} : m_class[g] == 2 ? m_partial[g] : 0;
        cur = add ? (cur | bits) : (cur & ~bits);
        if (cur == ~u64{0} || cur == 0)
        {
          m_class[g] = cur == 0 ? 0 : 1;
          m_partial.erase(g);
        }
        else
        {
          m_class[g] = 2;
          m_partial[g] = cur;
        }
      }
      p = start + GRANULE;
    }
  };
  for (const auto& [address, size] : set)
    apply(address, size, true);
  // Excludes after every add: a byte excluded is out whichever range brought it in.
  for (const auto& [address, size] : exclude)
    apply(address, size, false);
}

void RegionRing::ClassifyForTest(u32 mem1_size, u32 mem2_size, const Ranges& set,
                                 const Ranges& exclude)
{
  Classify(mem1_size, mem2_size, set, exclude);
}

bool RegionRing::Begin(Core::System& system, const Ranges& set, const Ranges& exclude)
{
  End();
  auto& memory = system.GetMemory();
  Classify(memory.GetRamSizeReal(), memory.GetEXRAM() ? memory.GetExRamSizeReal() : 0, set,
           exclude);
  if (!Cow::ArmForSystem(system, this))
  {
    ERROR_LOG_FMT(REGION_RING_LOG,
                  "Region snapshots: copy-on-write tracking could not be armed (another ring "
                  "holds it, or no fault handler); the gameplay session cannot roll back");
    return false;
  }
  std::size_t full = 0;
  for (const u8 c : m_class)
    full += c == 1;
  INFO_LOG_FMT(REGION_RING_LOG,
               "Region snapshots: {} set ranges, {} excludes; {} whole granules, {} partial "
               "({} KB of RAM)",
               set.size(), exclude.size(), full, m_partial.size(),
               (full + m_partial.size()) * GRANULE / 1024);
  m_active = true;
  m_saves = m_loads = m_last_load_granules = m_total_load_granules = 0;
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
  slot.tag = tag;
  SaveCpu(system.GetPPCState(), &slot.cpu);
  m_slots.push_back(slot);
  ++m_saves;
}

bool RegionRing::Load(Core::System& system, int back)
{
  const Common::PictureGap::Scope gap(Common::PictureGap::Work::Rollback);
  if (!m_active || back < 1 || back >= Count())
  {
    ERROR_LOG_FMT(REGION_RING_LOG, "Region snapshots: load {} back with {} slots{}", back, Count(),
                  m_active ? "" : " (not in region mode)");
    return false;
  }
  const auto start = std::chrono::steady_clock::now();
  const std::size_t target = m_slots.size() - 1 - static_cast<std::size_t>(back);
  const Slot& slot = m_slots[target];
  u64 granules = 0;
  const bool ok = Cow::Restore(
      slot.cow_id, [&](u32, u32, const u8*, const u8*) { ++granules; }, {},
      [this](u32 physical) { return MaskOf(physical); });
  if (!ok)
  {
    ERROR_LOG_FMT(REGION_RING_LOG, "Region snapshots: the snapshot {} back (tag {}) is gone", back,
                  slot.tag);
    m_slots.clear();
    return false;
  }
  // Gameplay-only: memory and the main thread's registers at the loop top. Time, devices and the
  // CPU's slice position keep running forward (RollbackManager.cpp:1974-1986).
  auto& ppc = system.GetPPCState();
  if (slot.cpu.gpr[1] != ppc.gpr[1])
  {
    WARN_LOG_FMT(REGION_RING_LOG,
                 "Region load: slot r1 {:08x} differs from the live r1 {:08x} (pc {:08x})",
                 slot.cpu.gpr[1], ppc.gpr[1], ppc.pc);
  }
  RestoreCpu(ppc, slot.cpu);
  // Cow dropped the newer snapshots; the target is the newest now.
  m_slots.resize(target + 1);
  ++m_loads;
  m_last_load_granules = granules;
  m_total_load_granules += granules;
  m_load_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                   .count();
  return true;
}

int RegionRing::SlotsBackForTag(s64 tag) const
{
  if (tag == NO_TAG)
    return -1;
  for (int back = 1; back < Count(); ++back)
  {
    if (m_slots[m_slots.size() - 1 - static_cast<std::size_t>(back)].tag == tag)
      return back;
  }
  return -1;
}

std::vector<std::pair<std::string, double>> RegionRing::Stats() const
{
  return {
      {"saves", static_cast<double>(m_saves)},
      {"loads", static_cast<double>(m_loads)},
      {"last_load_granules", static_cast<double>(m_last_load_granules)},
      {"load_granules", static_cast<double>(m_total_load_granules)},
      {"load_ms", m_load_ms},
  };
}

std::vector<std::pair<u32, u64>> RegionRing::PartialGranules() const
{
  std::vector<std::pair<u32, u64>> out;
  out.reserve(m_partial.size());
  const std::size_t mem1_granules = m_mem1_size / GRANULE;
  for (const auto& [g, bits] : m_partial)
  {
    const u32 physical = g < mem1_granules ?
                             static_cast<u32>(g * GRANULE) :
                             MEM2_PHYSICAL + static_cast<u32>((g - mem1_granules) * GRANULE);
    out.emplace_back(physical | 0x80000000u, bits);
  }
  std::sort(out.begin(), out.end());
  return out;
}

RegionRing& GameplayRegionRing()
{
  static RegionRing ring;
  return ring;
}
}  // namespace Rollback
