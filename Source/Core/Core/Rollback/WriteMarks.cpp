// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/WriteMarks.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

namespace Rollback::WriteMarks
{
namespace
{
// Slack past the last entry: a mark computed from the last granule plus a straddle stays inside.
constexpr std::size_t SLACK = 64;
static_assert(PAGE_MAP_OFFSET == ENTRIES + SLACK && PAGE_MAP_OFFSET % 64 == 0);
// The whole allocation: granule marks, slack, page bytes, slack.
constexpr std::size_t MAP_BYTES = PAGE_MAP_OFFSET + PAGE_ENTRIES + SLACK;
// Missed ranges kept for the summary (the first ones; later misses only count).
constexpr std::size_t MAX_RANGES = 16;

struct Range
{
  u32 start;
  u32 end;
  u64 granules;
};

std::atomic<bool> s_active{false};
std::atomic<bool> s_jit_on{false};
std::atomic<u8*> s_map{nullptr};
std::atomic<u8*> s_kinds{nullptr};
int s_test_kinds = -1;  // -1: as YG_SNAPTIME says
KindCounts s_kind_counts;
KindRam s_kind_ram;
Stats s_stats;
std::vector<Range> s_ranges;
bool s_ever_on = false;
int s_test_supported = -1;  // -1: as the build and YG_WRITE_MARKS say
int s_test_mode = -1;       // -1: as YG_WRITE_MARKS says
std::size_t s_test_every = 0;  // 0: as YG_WM_AUDIT says
int s_mode = 0;             // the session's, set at Start
std::size_t s_every = 32;   // the session's, set at Start
u64 s_compare = 0;

// YG_WRITE_MARKS: 0 off, 1 step 1 (audit only), anything else step 2. Unset: step 2, except in BO
// builds, which run without marks: the marks the JIT adds to every store slowed BO's deep re-runs
// more than they sped its saves (a test PC r120: p99 28.4 ms and 3-5 frames over 33 ms a minute
// without, 30 ms and 8.5-11.4 with). Copy-on-write saves stay, with one compare helper (Cow.cpp).
int EnvMode()
{
  const char* v = std::getenv("YG_WRITE_MARKS");
  if (v && v[0] == '0')
    return 0;
  if (v && v[0] == '1')
    return 1;
  if (v && *v)
    return 2;
#ifdef ORCA_BRAWL_ONLINE
  return 0;
#else
  return 2;
#endif
}

std::size_t EnvEvery()
{
  const char* v = std::getenv("YG_WM_AUDIT");
  if (!v || !*v)
    return 32;
  return static_cast<std::size_t>(std::clamp(std::atoi(v), 1, 1 << 20));
}

// Mark kinds count in YG_SNAPTIME=1 runs (read once: JIT code is compiled by it).
const bool s_env_kinds = [] {
  const char* v = std::getenv("YG_SNAPTIME");
  return v && *v && v[0] != '0';
}();

bool EnvCount()
{
  const char* v = std::getenv("YG_WM_COUNT");
  return v && v[0] == '1';
}

void NoteRange(u32 start, u32 end)
{
  for (Range& r : s_ranges)
  {
    if (start <= r.end && end >= r.start)  // touching or overlapping: widen
    {
      r.start = std::min(r.start, start);
      r.end = std::max(r.end, end);
      r.granules += (end - start) / GRANULE;
      return;
    }
  }
  if (s_ranges.size() < MAX_RANGES)
    s_ranges.push_back({start, end, (end - start) / GRANULE});
}
}  // namespace

bool Supported()
{
  if (s_test_supported >= 0)
    return s_test_supported != 0;
#if defined(_M_X86_64)
  return EnvMode() != 0;
#else
  return false;
#endif
}

void SetSupportedForTest(bool supported)
{
  s_test_supported = supported ? 1 : 0;
}

void ResetSupportedForTest()
{
  s_test_supported = -1;
  s_test_kinds = -1;
  s_test_mode = -1;
  s_test_every = 0;
}

void SetModeForTest(int mode)
{
  s_test_mode = mode;
}

void SetAuditEveryForTest(std::size_t every)
{
  s_test_every = every;
}

void SetJitMarksForTest(bool on)
{
  s_jit_on.store(on, std::memory_order_release);
}

u8* Map()
{
  u8* map = s_map.load(std::memory_order_acquire);
  if (map)
    return map;
  // calloc: the pages stay untouched (zero) until a mark lands on them. Aligned to 64 bytes for
  // PageBias (never freed once published).
  u8* const raw = static_cast<u8*>(std::calloc(MAP_BYTES + 64, 1));
  if (!raw)
    return nullptr;
  u8* const fresh = raw + ((64 - reinterpret_cast<uintptr_t>(raw) % 64) % 64);
  u8* expected = nullptr;
  if (!s_map.compare_exchange_strong(expected, fresh, std::memory_order_acq_rel))
  {
    std::free(raw);
    return expected;
  }
  return fresh;
}

namespace
{
// A counter: a writer on another thread racing this one may lose a bit, nothing worse.
void AddKind(u8& kind, u8 bit)
{
  std::atomic_ref<u8> ref(kind);
  ref.store(static_cast<u8>(ref.load(std::memory_order_relaxed) | bit), std::memory_order_relaxed);
}
}  // namespace

bool CountKinds()
{
  if (s_test_kinds >= 0)
    return s_test_kinds != 0;
  static const bool on = s_env_kinds && Supported();
  return on;
}

void SetCountKindsForTest(bool on)
{
  s_test_kinds = on ? 1 : 0;
}

u8* KindMap()
{
  if (!CountKinds())
    return nullptr;
  u8* kinds = s_kinds.load(std::memory_order_acquire);
  if (kinds)
    return kinds;
  u8* const fresh = static_cast<u8*>(std::calloc(ENTRIES + SLACK, 1));
  if (!fresh)
    return nullptr;
  u8* expected = nullptr;
  if (!s_kinds.compare_exchange_strong(expected, fresh, std::memory_order_acq_rel))
  {
    std::free(fresh);
    return expected;
  }
  return fresh;
}

void NoteStoreKind(u32 physical, std::size_t size, bool same)
{
  u8* const kinds = KindMap();
  if (!kinds || size == 0 || !Active())
    return;
  const std::size_t first = IndexOf(physical);
  std::size_t last = IndexOf(physical + static_cast<u32>(size - 1));
  if (last < first)
    last = ENTRIES - 1;
  for (std::size_t i = first; i <= last; ++i)
    AddKind(kinds[i], same ? KIND_SAME : KIND_CHANGED);
}

void AddKindCounts(const KindCounts& counts)
{
  for (std::size_t c = 0; c < 2; ++c)
  {
    for (std::size_t k = 0; k < KIND_CLASSES; ++k)
      s_kind_counts.n[c][k] += counts.n[c][k];
  }
}

KindRam* KindRamForJit()
{
  return &s_kind_ram;
}

KindCounts GetKindCounts()
{
  return s_kind_counts;
}

std::string KindSummary()
{
  if (!KindMap())
    return {};
  const KindCounts& k = s_kind_counts;
  const auto line = [&](std::size_t c) {
    u64 total = 0;
    for (const u64 n : k.n[c])
      total += n;
    const auto pct = [&](u64 n) {
      return total ? 100.0 * static_cast<double>(n) / static_cast<double>(total) : 0.0;
    };
    const double per =
        s_stats.snapshots ? static_cast<double>(total) / static_cast<double>(s_stats.snapshots) : 0.0;
    return fmt::format("{} ({:.0f} per snapshot): value-changing store {} ({:.1f}%), same-value "
                       "stores only {} ({:.1f}%), dcbz {} ({:.1f}%), host writer {} ({:.1f}%), "
                       "nothing recorded {} ({:.1f}%)",
                       total, per, k.n[c][CLASS_CHANGING], pct(k.n[c][CLASS_CHANGING]),
                       k.n[c][CLASS_SAME], pct(k.n[c][CLASS_SAME]), k.n[c][CLASS_DCBZ],
                       pct(k.n[c][CLASS_DCBZ]), k.n[c][CLASS_HOST], pct(k.n[c][CLASS_HOST]),
                       k.n[c][CLASS_NONE], pct(k.n[c][CLASS_NONE]));
  };
  return fmt::format("write mark kinds (marked granules taken by compares, by what wrote them): "
                     "UNCHANGED {}; changed {}",
                     line(0), line(1));
}

u64 PageBias()
{
  const uintptr_t map = reinterpret_cast<uintptr_t>(Map());
  return static_cast<u64>(map + PAGE_MAP_OFFSET - (map >> GRANULE_SHIFT));
}

bool Active()
{
  return s_active.load(std::memory_order_relaxed);
}

bool JitMarks()
{
  return s_jit_on.load(std::memory_order_relaxed);
}

bool Driving()
{
  return s_mode == 2 && !s_stats.fallback && Active() && JitMarks();
}

u64 NextCompare()
{
  ++s_stats.compares;
  return s_compare++;
}

std::size_t AuditEvery()
{
  return s_every;
}

void NoteDriven(u64 pages, u64 changed)
{
  s_stats.driven_pages += pages;
  s_stats.driven_changed += changed;
}

void Start()
{
  if (!Supported() || !Map())
    return;
  s_stats = {};
  s_ranges.clear();
  s_mode = s_test_mode >= 0 ? s_test_mode : EnvMode();
  if (s_mode == 0)
    s_mode = 1;  // a test that turned support on without a mode
  s_every = s_test_every > 0 ? s_test_every : EnvEvery();
  s_compare = 0;
  s_stats.mode = s_mode;
  // Marks left from before (a previous session, offline host writes) would read as extras.
  std::memset(Map(), 0, MAP_BYTES);
  if (u8* const kinds = KindMap())
    std::memset(kinds, 0, ENTRIES + SLACK);
  s_kind_counts = {};
  s_ever_on = true;
  s_active.store(true, std::memory_order_release);
}

void End()
{
  s_active.store(false, std::memory_order_release);
}

void EnableForSystem(Core::System& system)
{
  if (CountKinds())
  {
    // Reads of up to 8 bytes from below these never leave the views.
    auto& memory = system.GetMemory();
    const u32 ram = memory.GetRAM() ? memory.GetRamSizeReal() : 0;
    const u32 exram = memory.GetEXRAM() ? memory.GetExRamSizeReal() : 0;
    s_kind_ram.base = memory.GetPhysicalBase();
    s_kind_ram.ram_end = s_kind_ram.base && ram >= 8 ? ram - 7 : 0;
    s_kind_ram.exram_end = s_kind_ram.base && exram >= 8 ? exram - 7 : 0;
  }
  if (!Supported() || JitMarks() || !Map())
    return;
  PowerPC::PowerPCState& ppc = system.GetPPCState();
  ppc.write_mark_map = Map();
  ppc.write_mark_page_bias = PageBias();
  ppc.write_mark_count = 0;
  ppc.write_marks_on = 1;
  s_jit_on.store(true, std::memory_order_release);
  // Recompile with marks. ClearSafe is fine from inside a JIT block.
  system.GetJitInterface().ClearSafe();
  NOTICE_LOG_FMT(ROLLBACK, "Rollback: write marks compiled in from here{}",
                 Active() ? " (late: at arming, so the session's first frame recompiles)" : "");
}

void StartForSystem(Core::System& system)
{
  Start();
  if (!Active())
    return;
  // Normally done at the match's setup; arming without one (a harness, a test) does it now.
  EnableForSystem(system);
  system.GetPPCState().write_mark_count = 0;
  if (s_mode == 2)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Rollback: write marks on (step 2: marks drive saves and loads, "
                   "audit 1/{}{})", s_every, EnvCount() ? ", counting stores" : "");
  }
  else
  {
    NOTICE_LOG_FMT(ROLLBACK, "Rollback: write marks on (step 1: audit only{})",
                   EnvCount() ? ", counting stores" : "");
  }
}

void EndForSystem(Core::System& system)
{
  if (!Active())
    return;
  s_stats.stores = system.GetPPCState().write_mark_count;
  NOTICE_LOG_FMT(ROLLBACK, "Rollback: {}", Summary());
  if (const std::string kinds = KindSummary(); !kinds.empty())
    NOTICE_LOG_FMT(ROLLBACK, "Rollback: {}", kinds);
  End();
  // The compiled marks stay: clearing the block cache again would cost another recompile (and the
  // next match's warm-up). Without an armed session they only write the map, which nothing reads.
}

bool CountStores()
{
  return JitMarks() && EnvCount();
}

void MarkPhysical(u32 physical, std::size_t size)
{
  if (size == 0 || !Active())
    return;
  u8* const map = Map();
  u8* const pages = map + PAGE_MAP_OFFSET;
  const std::size_t first = IndexOf(physical);
  std::size_t last = IndexOf(physical + static_cast<u32>(size - 1));
  if (last < first)  // wrapped past the physical window: mark to its end
    last = ENTRIES - 1;
  for (std::size_t i = first; i <= last; ++i)
    std::atomic_ref<u8>(map[i]).store(1, std::memory_order_relaxed);
  if (u8* const kinds = KindMap())
  {
    for (std::size_t i = first; i <= last; ++i)
      AddKind(kinds[i], KIND_HOST);
  }
  // Then their pages (release: after the granule marks, see TakePageBytes).
  constexpr u32 PER_PAGE = MARK_PAGE_SHIFT - GRANULE_SHIFT;
  for (std::size_t p = first >> PER_PAGE; p <= last >> PER_PAGE; ++p)
    std::atomic_ref<u8>(pages[p]).store(1, std::memory_order_release);
}

bool TakePageBytes(u32 physical, std::size_t granules)
{
  u8* const map = Map();
  if (!map || granules == 0)
    return false;
  u8* const pages = map + PAGE_MAP_OFFSET;
  const std::size_t first = PageIndexOf(physical);
  const std::size_t count = (granules + GRANULES_PER_PAGE - 1) / GRANULES_PER_PAGE;
  bool any = false;
  for (std::size_t p = first; p < first + count; ++p)
  {
    if (std::atomic_ref<u8>(pages[p]).load(std::memory_order_relaxed))
    {
      any = true;
      std::atomic_ref<u8>(pages[p]).store(0, std::memory_order_relaxed);
    }
  }
  return any;
}

void NoteAudit(u32 physical, std::size_t granules, bool restore, u64 changed, u64 marked_changed,
               u64 missed, u64 extra, const u64* missed_words, std::size_t words)
{
  ++s_stats.pages_audited;
  s_stats.changed += changed;
  s_stats.marked_changed += marked_changed;
  s_stats.missed += missed;
  s_stats.extra += extra;
  if (restore)
  {
    s_stats.restore_changed += changed;
    s_stats.restore_missed += missed;
  }
  if (missed == 0)
    return;
  if (!s_stats.fallback)
  {
    s_stats.fallback = true;
    s_stats.fallback_snapshot = s_stats.snapshots;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Rollback: write marks missed a change at {:#010x} (snapshot {}, {}): this "
                   "session {} the full compare (missed ranges in the session's summary)",
                   physical, s_stats.snapshots, restore ? "a load" : "a save",
                   s_mode == 2 ? "falls back to" : "would fall back to");
  }
  // Coalesce the missed granules of this page into ranges.
  std::size_t g = 0;
  const std::size_t limit = std::min(granules, words * 64);
  while (g < limit)
  {
    if (!((missed_words[g / 64] >> (g % 64)) & 1))
    {
      ++g;
      continue;
    }
    std::size_t end = g;
    while (end < limit && ((missed_words[end / 64] >> (end % 64)) & 1))
      ++end;
    NoteRange(physical + static_cast<u32>(g * GRANULE), physical + static_cast<u32>(end * GRANULE));
    g = end;
  }
}

void Sweep(u32 physical, std::size_t size)
{
  u8* const map = Map();
  if (!map || size == 0)
    return;
  const std::size_t n = size >> GRANULE_SHIFT;
  TakePageBytes(physical, n);
  u8* const first = map + IndexOf(physical);
  u8* const kinds = KindMap();
  u8* const first_kind = kinds ? kinds + IndexOf(physical) : nullptr;
  // Eight marks at a time: almost all are zero.
  std::size_t i = 0;
  for (; i + 8 <= n; i += 8)
  {
    u64 word;
    std::memcpy(&word, first + i, sizeof(word));
    if (word == 0)
      continue;
    for (std::size_t b = 0; b < 8; ++b)
    {
      if (first[i + b])
        ++s_stats.stray;
    }
    std::memset(first + i, 0, 8);
    if (first_kind)
      std::memset(first_kind + i, 0, 8);
  }
  for (; i < n; ++i)
  {
    if (first[i])
    {
      ++s_stats.stray;
      first[i] = 0;
      if (first_kind)
        first_kind[i] = 0;
    }
  }
}

void SweepSlice(u32 physical, std::size_t size, u64 slice)
{
  constexpr std::size_t PAGE = std::size_t{1} << MARK_PAGE_SHIFT;
  const std::size_t pages = (size + PAGE - 1) / PAGE;
  const std::size_t per_slice = (pages + SWEEP_SLICES - 1) / SWEEP_SLICES;
  const std::size_t start = static_cast<std::size_t>(slice % SWEEP_SLICES) * per_slice * PAGE;
  if (start >= size)
    return;
  Sweep(physical + static_cast<u32>(start), std::min(per_slice * PAGE, size - start));
}

void NoteSnapshot()
{
  ++s_stats.snapshots;
}

u64 Snapshots()
{
  return s_stats.snapshots;
}

void ClearPage(u32 physical, std::size_t granules)
{
  if (u8* const map = Map())
  {
    TakePageBytes(physical, granules);
    std::memset(map + IndexOf(physical), 0, granules);
    if (u8* const kinds = KindMap())
      std::memset(kinds + IndexOf(physical), 0, granules);
  }
}

Stats GetStats()
{
  Stats s = s_stats;
  if (Active())
    s.stores = Core::System::GetInstance().GetPPCState().write_mark_count;
  return s;
}

std::string Summary()
{
  if (!s_ever_on)
    return {};
  const Stats s = GetStats();
  std::string ranges;
  for (const Range& r : s_ranges)
    ranges += fmt::format(" {:#010x}-{:#010x} ({} granules)", r.start, r.end, r.granules);
  const double per_snapshot =
      s.snapshots ? static_cast<double>(s.stores) / static_cast<double>(s.snapshots) : 0.0;
  const std::string mode =
      s.mode == 2 ? fmt::format("step 2, marks drive, audit 1/{}: {} compares, {} pages by marks "
                                "({} granules changed)",
                                s_every, s.compares, s.driven_pages, s.driven_changed) :
                    std::string("step 1, audit only");
  return fmt::format(
      "write marks ({}): {} snapshots, {} pages audited; changed granules {}: marked {}, "
      "MISSED {}, extra {} (marked, unchanged); on loads: changed {}, missed {}; stray marks {}; "
      "stores {} ({:.0f} per snapshot{}); fallback {}{}{}",
      mode, s.snapshots, s.pages_audited, s.changed, s.marked_changed, s.missed, s.extra,
      s.restore_changed, s.restore_missed, s.stray, s.stores, per_snapshot,
      EnvCount() ? "" : ", YG_WM_COUNT=1 counts them",
      s.fallback ? (s.mode == 2 ? "yes (full compare), from snapshot " : "yes, from snapshot ") :
                   "no",
      s.fallback ? fmt::format("{}", s.fallback_snapshot) : "",
      ranges.empty() ? "" : fmt::format("; missed ranges:{}", ranges));
}
}  // namespace Rollback::WriteMarks
