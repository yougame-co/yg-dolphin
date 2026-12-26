// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/Diag.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>

#if defined(_M_X86_64)
#include <emmintrin.h>
#endif

#include "Common/Assert.h"
#include "Common/Logging/Log.h"
#include "Common/Swap.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/Memmap.h"
#include "Core/Orca/Profile.h"
#include "Core/PowerPC/JitCommon/JitCache.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/WriteMarks.h"
#include "Core/System.h"

namespace Rollback::Diag
{
namespace
{
using Clock = std::chrono::steady_clock;

int EnvInt(const char* name, int fallback)
{
  const char* value = std::getenv(name);
  return value && *value ? std::atoi(value) : fallback;
}

const int s_frametime_from = EnvInt("YG_FRAMETIME", -1);
const bool s_snaptime = EnvInt("YG_SNAPTIME", 0) != 0;
const bool s_ntcopy = EnvInt("YG_NTCOPY", 0) != 0;
const int s_pagediff_from = EnvInt("YG_PAGEDIFF", -1);

constexpr std::size_t PAGE = 4096;
constexpr std::size_t BUCKET = 1024 * 1024;
constexpr std::array<int, 3> GAPS{1, 2, 4};

double Ms(Clock::time_point from, Clock::time_point to)
{
  return std::chrono::duration<double, std::milli>(to - from).count();
}

// Mean, percentiles and max of a sample, as one log fragment.
template <typename T>
std::string Describe(std::vector<T> v)
{
  if (v.empty())
    return "no samples";
  std::sort(v.begin(), v.end());
  double sum = 0;
  for (const T x : v)
    sum += static_cast<double>(x);
  const auto at = [&](std::size_t i) { return static_cast<double>(v[i]); };
  return fmt::format("mean {:.2f} p50 {:.1f} p90 {:.1f} p99 {:.1f} max {:.1f}", sum / v.size(),
                     at(v.size() / 2), at(v.size() * 9 / 10), at(v.size() * 99 / 100),
                     at(v.size() - 1));
}

struct FrameTimes
{
  std::vector<float> ms;
  Clock::time_point first{}, last{};
} s_frames;

struct SnapTimes
{
  double state = 0, mem1 = 0, mem2 = 0;
  int saves = 0;
  std::vector<float> port_saves, port_loads;
  // Copy-on-write saves and the faults between them.
  double cow_state = 0, cow_protect = 0;
  int cow_saves = 0;
  std::vector<float> cow_faults, cow_recorded, cow_copied;  // per first-pass frame
  bool cow_sampled = false;
  Rollback::Cow::Counters cow_last;
  std::vector<float> ring_loads, ring_load_blocks, ring_load_jit_dropped, rerun_compiles;
  // Loads by Rollback::CodeKept.
  std::array<std::size_t, 5> ring_loads_kept{};
} s_snap;

// Live matches: the work between two first-run frame starts, and the slowest such frames.
struct FrameWork
{
  int frame = -1;
  double wall_ms = 0, save_ms = 0, load_ms = 0, wait_ms = 0;
  int saves = 0, loads = 0, reruns = 0;
  u64 jit_compiled = 0, jit_dropped = 0, faults = 0;
  u64 marks_pages = 0, audited_pages = 0, compares = 0;
  bool fallback = false;  // write marks fell back during this frame
};
struct LiveFrames
{
  FrameWork cur;
  bool started = false;
  Clock::time_point last{};
  u64 compiled_base = 0, faults_base = 0, marks_base = 0, audited_base = 0, compares_base = 0;
  bool fallback_base = false;
  std::array<FrameWork, 3> worst{};  // slowest first
  int frames = 0;
  // Frames over 33 ms: their count and summed work.
  FrameWork slow_sum;
  int slow = 0;
} s_live;

std::string DescribeWork(const FrameWork& w, double scale)
{
  return fmt::format(
      "{:.1f} ms: saves {:.0f} ({:.2f} ms), loads {:.0f} ({:.2f} ms), re-run frames {:.0f}, waits "
      "for the other side {:.2f} ms, other (emulation, pacing) {:.1f} ms; JIT blocks compiled "
      "{:.0f}, dropped by loads {:.0f}; faults {:.0f}; write marks: compares {:.0f}, pages by "
      "marks {:.0f}, pages audited in full {:.0f}{}",
      w.wall_ms / scale, w.saves / scale, w.save_ms / scale, w.loads / scale, w.load_ms / scale,
      w.reruns / scale, w.wait_ms / scale,
      (w.wall_ms - w.save_ms - w.load_ms - w.wait_ms) / scale, w.jit_compiled / scale,
      w.jit_dropped / scale, w.faults / scale, w.compares / scale, w.marks_pages / scale,
      w.audited_pages / scale, w.fallback ? ", FELL BACK to the full compare here" : "");
}

struct PageDiff
{
  struct Copy
  {
    int frame = -1;
    std::vector<u8> mem1, mem2;
  };
  std::deque<Copy> history;  // newest first, frames f-1 .. f-4
  // [gap index][0 = MEM1, 1 = MEM2]: pages differing per frame
  std::array<std::array<std::vector<int>, 2>, GAPS.size()> counts;
  std::vector<u64> mem1_buckets, mem2_buckets;  // 1-frame gap, dirty pages per 1 MB
} s_pages;

int CountDirty(const u8* live, const std::vector<u8>& old, std::vector<u64>* buckets)
{
  int dirty = 0;
  for (std::size_t offset = 0; offset < old.size(); offset += PAGE)
  {
    const std::size_t length = std::min(PAGE, old.size() - offset);
    if (std::memcmp(live + offset, old.data() + offset, length) == 0)
      continue;
    ++dirty;
    if (buckets)
      ++(*buckets)[offset / BUCKET];
  }
  return dirty;
}

void SamplePages(Core::System& system, int frame)
{
  auto& memory = system.GetMemory();
  const u8* mem1 = memory.GetRAM();
  const u8* mem2 = memory.GetEXRAM();
  const std::size_t mem1_size = memory.GetRamSize();
  const std::size_t mem2_size = mem2 ? memory.GetExRamSize() : 0;
  if (s_pages.mem1_buckets.empty())
  {
    s_pages.mem1_buckets.resize((mem1_size + BUCKET - 1) / BUCKET);
    s_pages.mem2_buckets.resize((mem2_size + BUCKET - 1) / BUCKET);
  }
  for (std::size_t g = 0; g < GAPS.size() && frame >= s_pagediff_from; ++g)
  {
    const auto old = std::find_if(s_pages.history.begin(), s_pages.history.end(),
                                  [&](const auto& c) { return c.frame == frame - GAPS[g]; });
    if (old == s_pages.history.end())
      continue;
    s_pages.counts[g][0].push_back(
        CountDirty(mem1, old->mem1, g == 0 ? &s_pages.mem1_buckets : nullptr));
    if (mem2)
    {
      s_pages.counts[g][1].push_back(
          CountDirty(mem2, old->mem2, g == 0 ? &s_pages.mem2_buckets : nullptr));
    }
  }
  // Keep frames f .. f-3 for the next boundary (it needs f, f-1 and f-3).
  PageDiff::Copy copy;
  if (s_pages.history.size() >= GAPS.back())
  {
    copy = std::move(s_pages.history.back());
    s_pages.history.pop_back();
  }
  copy.frame = frame;
  copy.mem1.assign(mem1, mem1 + mem1_size);
  if (mem2)
    copy.mem2.assign(mem2, mem2 + mem2_size);
  s_pages.history.push_front(std::move(copy));
}

std::string TopBuckets(const std::vector<u64>& buckets, u32 base)
{
  u64 total = 0;
  for (const u64 b : buckets)
    total += b;
  if (total == 0)
    return "none";
  std::vector<std::size_t> order(buckets.size());
  for (std::size_t i = 0; i < order.size(); ++i)
    order[i] = i;
  std::sort(order.begin(), order.end(), [&](auto a, auto b) { return buckets[a] > buckets[b]; });
  std::string out;
  for (std::size_t i = 0; i < std::min<std::size_t>(8, order.size()) && buckets[order[i]]; ++i)
  {
    out += fmt::format("{}{:08x} {:.1f}%", out.empty() ? "" : ", ",
                       base + static_cast<u32>(order[i] * BUCKET),
                       100.0 * static_cast<double>(buckets[order[i]]) / static_cast<double>(total));
  }
  return out;
}
}  // namespace

void CheckRegionLoad(Core::System& system, u64 ticks, s32 downcount)
{
  ASSERT_MSG(ROLLBACK, system.GetCoreTiming().GetTicks() == ticks &&
                           system.GetPPCState().downcount == downcount,
             "Region load changed the live clock or slice");
}

void CheckRegionBurst(Core::System& system, s64 start_ticks, s64 reference_before)
{
  auto& timing = system.GetCoreTiming();
  const s64 elapsed = static_cast<s64>(timing.GetTicks()) - start_ticks;
  const s64 skipped = timing.GetThrottleReference().first - reference_before;
  ASSERT_MSG(ROLLBACK, elapsed > 0 && skipped == elapsed,
             "Region re-run advanced {} ticks but skipped {}", elapsed, skipped);
}

// Per-phase save timing. Fixed histograms (0.5 us buckets up to 4 ms), so a save never allocates.
namespace
{
constexpr std::size_t SAVE_PHASES = static_cast<std::size_t>(SavePhase::Count);
constexpr std::size_t SAVE_GROUPS = static_cast<std::size_t>(SaveGroup::Count);
constexpr std::array<SaveGroup, SAVE_PHASES> PHASE_GROUP{
#define YG_SAVE_PHASE_GROUP(name, label, group) SaveGroup::group,
    YG_SAVE_PHASES(YG_SAVE_PHASE_GROUP)
#undef YG_SAVE_PHASE_GROUP
};
constexpr std::array<const char*, SAVE_PHASES> PHASE_LABEL{
#define YG_SAVE_PHASE_LABEL(name, label, group) label,
    YG_SAVE_PHASES(YG_SAVE_PHASE_LABEL)
#undef YG_SAVE_PHASE_LABEL
};
constexpr std::array<const char*, SAVE_GROUPS> GROUP_LABEL{
    "mark scan / page selection", "granule/page copy (COW)", "DoState CPU/MMU",
    "DoState GPU/FIFO (VideoCommon)", "DoState DSP", "DoState other devices", "undo-log write",
    "heat/bookkeeping", "left over"};

struct Hist
{
  static constexpr std::size_t BUCKETS = 8192;
  static constexpr u64 BUCKET_NS = 500;
  std::array<u32, BUCKETS> n{};
  u64 count = 0, sum_ns = 0, max_ns = 0;

  void Add(u64 ns)
  {
    ++n[std::min<u64>(ns / BUCKET_NS, BUCKETS - 1)];
    ++count;
    sum_ns += ns;
    max_ns = std::max(max_ns, ns);
  }
  double MeanUs() const { return count ? sum_ns / 1000.0 / count : 0; }
  // The bucket middle (in us) where the q-th fraction of samples is reached.
  double AtUs(double q) const
  {
    if (!count)
      return 0;
    const u64 want = std::max<u64>(1, static_cast<u64>(q * static_cast<double>(count) + 0.999999));
    u64 seen = 0;
    for (std::size_t b = 0; b < BUCKETS; ++b)
    {
      seen += n[b];
      if (seen >= want)
        return b + 1 == BUCKETS ? max_ns / 1000.0 : (b * BUCKET_NS + BUCKET_NS / 2) / 1000.0;
    }
    return max_ns / 1000.0;
  }
  std::string Describe() const
  {
    return fmt::format("mean {:7.1f} p50 {:7.1f} p99 {:7.1f} max {:8.1f} us", MeanUs(), AtUs(0.5),
                       AtUs(0.99), max_ns / 1000.0);
  }
};

struct SavePhaseTimes
{
  Clock::time_point start{}, last{};
  std::array<u64, SAVE_PHASES> cur{};
  u64 laps = 0;
  std::array<Hist, SAVE_PHASES> phase{};
  std::array<Hist, SAVE_GROUPS> group{};
  Hist total{};
  u64 lap_sum = 0;
  u64 allocated = 0;
  u64 allocated_ns = 0;
  // The fused compare's work (NoteSaveCompareWork), kept until SaveEnd says whether it counts.
  bool work_pending = false;
  SaveCompareWork work{};
  u64 work_saves = 0;
  std::array<Hist, SAVE_PARTS> part_walk{};
  std::array<Hist, SAVE_PARTS> part_compare{};
} s_save;

// Counts per save (pages, granules): buckets of 1 up to 64 K.
struct CountHist
{
  static constexpr std::size_t BUCKETS = 65536;
  std::vector<u32> n = std::vector<u32>(BUCKETS);
  u64 count = 0, sum = 0, max = 0;
  void Add(u64 v)
  {
    ++n[std::min<u64>(v, BUCKETS - 1)];
    ++count;
    sum += v;
    max = std::max(max, v);
  }
  u64 At(double q) const
  {
    const u64 want = std::max<u64>(1, static_cast<u64>(q * static_cast<double>(count) + 0.999999));
    u64 seen = 0;
    for (std::size_t b = 0; b < BUCKETS; ++b)
    {
      seen += n[b];
      if (seen >= want)
        return b + 1 == BUCKETS ? max : b;
    }
    return max;
  }
  std::string Describe() const
  {
    return fmt::format("mean {:7.1f} p50 {:5} p99 {:5} max {:5}",
                       count ? static_cast<double>(sum) / static_cast<double>(count) : 0.0, At(0.5),
                       At(0.99), max);
  }
};
CountHist s_pages_read, s_marked, s_changed;

u64 Ns(Clock::time_point from, Clock::time_point to)
{
  return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count());
}

void LogSavePhases()
{
  const SavePhaseTimes& s = s_save;
  if (s.total.count == 0 && s.allocated == 0)
    return;
  if (s.work_saves)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag save compare work ({} saves): pages read {}; marked granules {}; changed "
                   "granules {}",
                   s.work_saves, s_pages_read.Describe(), s_marked.Describe(), s_changed.Describe());
    for (std::size_t p = 0; p < SAVE_PARTS; ++p)
    {
      if (s.part_walk[p].count == 0)
        continue;
      NOTICE_LOG_FMT(ROLLBACK, "Diag save compare part {} ({}): page walk {}; granule compare {}", p,
                     p == 0 ? "CPU thread" : "helper", s.part_walk[p].Describe(),
                     s.part_compare[p].Describe());
    }
  }
  const double total_mean = s.total.MeanUs();
  NOTICE_LOG_FMT(ROLLBACK,
                 "Diag save phases: {} saves timed ({} that allocated left out, mean {:.2f} ms), "
                 "{:.0f} clock reads a save; total {}",
                 s.total.count, s.allocated,
                 s.allocated ? s.allocated_ns / 1e6 / s.allocated : 0.0,
                 s.total.count ? static_cast<double>(s.lap_sum) / s.total.count + 2 : 0.0,
                 s.total.Describe());
  for (std::size_t g = 0; g < SAVE_GROUPS; ++g)
  {
    const Hist& h = s.group[g];
    NOTICE_LOG_FMT(ROLLBACK, "Diag save group {:<31} {} ({:4.1f}%)", GROUP_LABEL[g], h.Describe(),
                   total_mean > 0 ? 100 * h.MeanUs() / total_mean : 0.0);
  }
  for (std::size_t p = 0; p < SAVE_PHASES; ++p)
  {
    const Hist& h = s.phase[p];
    if (h.sum_ns == 0)
      continue;
    NOTICE_LOG_FMT(ROLLBACK, "Diag save phase {:<31} {} ({:4.1f}%) [{}]", PHASE_LABEL[p],
                   h.Describe(), total_mean > 0 ? 100 * h.MeanUs() / total_mean : 0.0,
                   GROUP_LABEL[static_cast<std::size_t>(PHASE_GROUP[p])]);
  }
}
}  // namespace

std::atomic<bool> g_save_timing{false};

// ---- Per-pass time split ----

const bool g_pass_timing = s_snaptime;

namespace
{
constexpr std::array<const char*, PASS_WORKS> PASS_LABEL{
#define YG_PASS_WORK_LABEL(name, label, video) label,
    YG_PASS_WORKS(YG_PASS_WORK_LABEL)
#undef YG_PASS_WORK_LABEL
};
constexpr std::array<bool, PASS_WORKS> PASS_VIDEO{
#define YG_PASS_WORK_VIDEO(name, label, video) video,
    YG_PASS_WORKS(YG_PASS_WORK_VIDEO)
#undef YG_PASS_WORK_VIDEO
};

constexpr bool IsEvent(PassWork work)
{
  return work == PassWork::EvGpu || work == PassWork::EvVi || work == PassWork::EvAudio ||
         work == PassWork::EvIos || work == PassWork::EvOther;
}

enum PassKind : std::size_t
{
  FIRST_RUN,
  RERUN,
  RERUN_HIDDEN,
  PASS_KINDS
};
constexpr std::array<const char*, PASS_KINDS> KIND_LABEL{"first runs", "re-runs shown to no one, drawn",
                                                         "re-runs hidden (RerunHide)"};

struct PassTotals
{
  u64 passes = 0;
  u64 wall_ns = 0, boundary_ns = 0, guest_ns = 0;
  std::array<u64, PASS_WORKS> work{};
  std::vector<float> wall_ms;
};

struct PassClock
{
  // Running sums: the CPU thread's columns have one writer; the video thread's are atomic adds.
  std::array<std::atomic<u64>, PASS_WORKS> work{};
  std::atomic<u64> nested{0};
  // CPU thread.
  bool open = false;
  bool rollbacks_seen = false;
  PassKind kind = FIRST_RUN;
  u64 start_ns = 0, boundary_start_ns = 0;
  std::array<u64, PASS_WORKS> base{};
  std::array<PassTotals, PASS_KINDS> totals;
  std::unordered_map<const std::string*, PassWork> event_works;
} s_pass;

void Bump(std::atomic<u64>& c, u64 v)
{
  c.store(c.load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
}

PassWork EventWorkByName(const std::string& n)
{
  const auto starts = [&n](std::string_view p) { return std::string_view(n).substr(0, p.size()) == p; };
  if (n == "SyncGPUCallback" || n == "CPInterrupt" || n == "SetTokenFinish" || n == "GPUSleeper" ||
      starts("PE") || starts("CP"))
  {
    return PassWork::EvGpu;
  }
  if (starts("VI"))
    return PassWork::EvVi;
  if (n == "AICallback" || n == "AudioDMACallback" || n == "DSPCallback" || n == "DSPint" ||
      n == "ARAMint" || starts("AI") || starts("DSP"))
  {
    return PassWork::EvAudio;
  }
  if (starts("IPC") || starts("IOS") || starts("DVD") || starts("DI") ||
      n == "FinishExecutingCommand" || n == "FinishDICommand" || n == "FinishReadDVDThread")
  {
    return PassWork::EvIos;
  }
  return PassWork::EvOther;
}
}  // namespace

u64 PassScope::NowNs()
{
  return static_cast<u64>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}

PassWork EventWork(const std::string* name)
{
  if (!name)
    return PassWork::EvOther;
  const auto it = s_pass.event_works.find(name);
  if (it != s_pass.event_works.end())
    return it->second;
  const PassWork work = EventWorkByName(*name);
  s_pass.event_works.emplace(name, work);
  return work;
}

void PassAdd(PassWork work, u64 ns)
{
  const std::size_t i = static_cast<std::size_t>(work);
  if (PASS_VIDEO[i])
  {
    s_pass.work[i].fetch_add(ns, std::memory_order_relaxed);
    return;
  }
  Bump(s_pass.work[i], ns);
  if (!IsEvent(work))
    Bump(s_pass.nested, ns);
}

u64 PassNestedNs()
{
  return s_pass.nested.load(std::memory_order_relaxed);
}

u64 PassGuestNs(u64 wall_ns, const u64 (&cpu_ns)[PASS_WORKS])
{
  u64 cpu = 0;
  for (std::size_t i = 0; i < PASS_WORKS; ++i)
  {
    if (!PASS_VIDEO[i])
      cpu += cpu_ns[i];
  }
  return wall_ns > cpu ? wall_ns - cpu : 0;
}

void PassBoundaryStart()
{
  if (!g_pass_timing)
    return;
  const u64 now = PassScope::NowNs();
  s_pass.boundary_start_ns = now;
  if (!s_pass.open)
    return;
  s_pass.open = false;
  // First runs count once rollbacks have begun (the match), so menus and loads stay out.
  if (s_pass.kind == FIRST_RUN && !s_pass.rollbacks_seen)
    return;
  PassTotals& t = s_pass.totals[s_pass.kind];
  const u64 wall = now - s_pass.start_ns;
  u64 cpu[PASS_WORKS]{};
  for (std::size_t i = 0; i < PASS_WORKS; ++i)
  {
    const u64 d = s_pass.work[i].load(std::memory_order_relaxed) - s_pass.base[i];
    t.work[i] += d;
    if (!PASS_VIDEO[i])
      cpu[i] = d;
  }
  ++t.passes;
  t.wall_ns += wall;
  t.guest_ns += PassGuestNs(wall, cpu);
  t.wall_ms.push_back(static_cast<float>(static_cast<double>(wall) / 1e6));
}

void PassBoundaryEnd(bool rerun, bool hidden)
{
  if (!g_pass_timing)
    return;
  const u64 now = PassScope::NowNs();
  s_pass.kind = !rerun ? FIRST_RUN : hidden ? RERUN_HIDDEN : RERUN;
  s_pass.rollbacks_seen |= rerun;
  if (s_pass.kind != FIRST_RUN || s_pass.rollbacks_seen)
  {
    if (s_pass.boundary_start_ns != 0 && now >= s_pass.boundary_start_ns)
      s_pass.totals[s_pass.kind].boundary_ns += now - s_pass.boundary_start_ns;
  }
  for (std::size_t i = 0; i < PASS_WORKS; ++i)
    s_pass.base[i] = s_pass.work[i].load(std::memory_order_relaxed);
  s_pass.start_ns = now;
  s_pass.open = true;
}

std::string DescribePasses()
{
  std::string out;
  for (std::size_t k = 0; k < PASS_KINDS; ++k)
  {
    const PassTotals& t = s_pass.totals[k];
    if (t.passes == 0)
      continue;
    const double n = static_cast<double>(t.passes);
    const auto ms = [n](u64 ns) { return static_cast<double>(ns) / 1e6 / n; };
    std::string cpu, video;
    for (std::size_t i = 0; i < PASS_WORKS; ++i)
    {
      std::string& to = PASS_VIDEO[i] ? video : cpu;
      to += fmt::format("{}{} {:.3f}", to.empty() ? "" : ", ", PASS_LABEL[i], ms(t.work[i]));
    }
    out += fmt::format("{}Diag passes, {}: {}; wall ms {}; per pass ms: guest code (the rest) {:.3f}, "
                       "{}; {}; boundary before it (saves, loads, session) {:.3f}",
                       out.empty() ? "" : "\n", KIND_LABEL[k], t.passes, Describe(t.wall_ms),
                       ms(t.guest_ns), cpu, video, ms(t.boundary_ns));
  }
  return out;
}

void SaveBegin()
{
  if (!s_snaptime)
    return;
  s_save.cur.fill(0);
  s_save.laps = 0;
  s_save.start = s_save.last = Clock::now();
  g_save_timing.store(true, std::memory_order_relaxed);
}

void SaveLapAt(SavePhase phase)
{
  const auto now = Clock::now();
  s_save.cur[static_cast<std::size_t>(phase)] += Ns(s_save.last, now);
  s_save.last = now;
  ++s_save.laps;
}

void NoteSaveCompareWork(const SaveCompareWork& work)
{
  if (!g_save_timing.load(std::memory_order_relaxed))
    return;
  s_save.work = work;
  s_save.work_pending = true;
}

void SaveEnd(bool allocated)
{
  if (!g_save_timing.load(std::memory_order_relaxed))
    return;
  SaveLapAt(SavePhase::Rest);
  g_save_timing.store(false, std::memory_order_relaxed);
  SavePhaseTimes& s = s_save;
  const u64 total = Ns(s.start, s.last);
  const bool work = s.work_pending;
  s.work_pending = false;
  if (work && !allocated)
  {
    ++s.work_saves;
    s_pages_read.Add(s.work.pages_read);
    s_marked.Add(s.work.marked);
    s_changed.Add(s.work.changed);
    for (std::size_t p = 0; p < s.work.parts && p < SAVE_PARTS; ++p)
    {
      s.part_walk[p].Add(s.work.walk_ns[p]);
      s.part_compare[p].Add(s.work.compare_ns[p]);
    }
  }
  if (allocated)
  {
    ++s.allocated;
    s.allocated_ns += total;
    return;
  }
  std::array<u64, SAVE_GROUPS> groups{};
  for (std::size_t p = 0; p < SAVE_PHASES; ++p)
  {
    s.phase[p].Add(s.cur[p]);
    groups[static_cast<std::size_t>(PHASE_GROUP[p])] += s.cur[p];
  }
  for (std::size_t g = 0; g < SAVE_GROUPS; ++g)
    s.group[g].Add(groups[g]);
  s.total.Add(total);
  s.lap_sum += s.laps;
}

bool KeepThrottle()
{
  // On first use, not at start-up: --omc-replay sets YG_THROTTLE in main (Omc/Records.h).
  static const bool keep = EnvInt("YG_THROTTLE", 0) != 0;
  return keep;
}

bool SnapTime()
{
  return s_snaptime;
}

void OnFirstPassBoundary(Core::System& system, int frame)
{
  if (s_frametime_from >= 0 && frame >= s_frametime_from)
  {
    const auto now = Clock::now();
    if (frame == s_frametime_from)
      s_frames.first = now;
    else if (s_frames.last != Clock::time_point{})
      s_frames.ms.push_back(static_cast<float>(Ms(s_frames.last, now)));
    s_frames.last = now;
  }
  if (s_pagediff_from >= 0 && frame >= s_pagediff_from - GAPS.back())
    SamplePages(system, frame);
  if (s_snaptime && s_snap.cow_saves > 0)
  {
    const Rollback::Cow::Counters now = Rollback::Cow::GetCounters();
    if (s_snap.cow_sampled && (s_frametime_from < 0 || frame > s_frametime_from))
    {
      s_snap.cow_faults.push_back(static_cast<float>(now.faults - s_snap.cow_last.faults));
      s_snap.cow_recorded.push_back(
          static_cast<float>(now.pages_recorded - s_snap.cow_last.pages_recorded));
      s_snap.cow_copied.push_back(
          static_cast<float>(now.pages_copied - s_snap.cow_last.pages_copied));
    }
    s_snap.cow_last = now;
    s_snap.cow_sampled = true;
  }
}

void LogSummary()
{
  if (const std::string marks = WriteMarks::Summary(); !marks.empty())
    NOTICE_LOG_FMT(ROLLBACK, "Diag {}", marks);
  if (!s_frames.ms.empty())
  {
    const auto& v = s_frames.ms;
    const double wall = Ms(s_frames.first, s_frames.last) / 1000.0;
    const auto over = [&](float limit) { return std::count_if(v.begin(), v.end(), [&](float x) { return x > limit; }); };
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag frame times from frame {}: {} frames in {:.1f} s ({:.1f} fps), ms {}, "
                   ">16.7 ms {}, >33 ms {}, >50 ms {}",
                   s_frametime_from, v.size(), wall, v.size() / wall, Describe(v), over(16.7f),
                   over(33.334f), over(50.f));
  }
  if (s_snap.saves > 0)
  {
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag snapshot saves ({} copy): {}, state {:.2f} ms, MEM1 {:.2f} ms, MEM2 {:.2f} ms",
                   s_ntcopy ? "non-temporal" : "plain", s_snap.saves, s_snap.state / s_snap.saves,
                   s_snap.mem1 / s_snap.saves, s_snap.mem2 / s_snap.saves);
  }
  if (s_live.frames > 0)
  {
    NOTICE_LOG_FMT(ROLLBACK, "Diag live frames: {}, over 33 ms {}{}", s_live.frames, s_live.slow,
                   s_live.slow ? "; per frame over 33 ms on average " +
                                     DescribeWork(s_live.slow_sum, s_live.slow) :
                                 std::string());
    for (std::size_t i = 0; i < s_live.worst.size() && s_live.worst[i].frame >= 0; ++i)
    {
      NOTICE_LOG_FMT(ROLLBACK, "Diag slowest frame #{}: frame {}, {}", i + 1,
                     s_live.worst[i].frame, DescribeWork(s_live.worst[i], 1));
    }
  }
  if (s_snap.cow_saves > 0)
  {
    const Rollback::Cow::Counters c = Rollback::Cow::GetCounters();
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag copy-on-write snapshots ({} KB pages): {} saves, state {:.3f} ms, "
                   "save {:.3f} ms; per frame: faults {}; pages recorded by faults {}; hot pages "
                   "copied {}; {} mapping changes",
                   Rollback::Cow::PageSize() / 1024, s_snap.cow_saves,
                   s_snap.cow_state / s_snap.cow_saves, s_snap.cow_protect / s_snap.cow_saves,
                   Describe(s_snap.cow_faults), Describe(s_snap.cow_recorded),
                   Describe(s_snap.cow_copied), c.remaps);
  }
  if (!s_snap.ring_loads.empty())
  {
    const auto& k = s_snap.ring_loads_kept;
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag ring loads: {}, ms {}; 4 KB blocks restored {}; JIT blocks dropped per "
                   "load {}",
                   s_snap.ring_loads.size(), Describe(s_snap.ring_loads),
                   Describe(s_snap.ring_load_blocks), Describe(s_snap.ring_load_jit_dropped));
    NOTICE_LOG_FMT(ROLLBACK,
                   "Diag JIT on ring loads: kept all {}, kept all but changed code {}; old rule: "
                   "code lost since the snapshot {}, a compiled word changed (YG_KEEPJIT=2) {}, "
                   "unknown snapshot or YG_KEEPJIT=0 {}; blocks compiled per re-run {}",
                   k[static_cast<int>(Rollback::CodeKept::All)],
                   k[static_cast<int>(Rollback::CodeKept::AllButCode)],
                   k[static_cast<int>(Rollback::CodeKept::NotSince)],
                   k[static_cast<int>(Rollback::CodeKept::CodeChanged)],
                   k[static_cast<int>(Rollback::CodeKept::Unknown)],
                   Describe(s_snap.rerun_compiles));
  }
  if (!s_snap.port_saves.empty() || !s_snap.port_loads.empty())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Diag session port: {} saves, ms {}; {} loads, ms {}",
                   s_snap.port_saves.size(), Describe(s_snap.port_saves), s_snap.port_loads.size(),
                   Describe(s_snap.port_loads));
  }
  LogSavePhases();
  {
    const std::string passes = DescribePasses();
    std::size_t from = 0;
    while (from < passes.size())
    {
      const std::size_t to = std::min(passes.find('\n', from), passes.size());
      NOTICE_LOG_FMT(ROLLBACK, "{}", passes.substr(from, to - from));
      from = to + 1;
    }
  }
  for (std::size_t g = 0; g < GAPS.size(); ++g)
  {
    if (s_pages.counts[g][0].empty())
      continue;
    NOTICE_LOG_FMT(ROLLBACK, "Diag dirty 4 KB pages vs {} frame(s) earlier, {} frames: MEM1 {}; MEM2 {}",
                   GAPS[g], s_pages.counts[g][0].size(), Describe(s_pages.counts[g][0]),
                   Describe(s_pages.counts[g][1]));
  }
  if (!s_pages.counts[0][0].empty())
  {
    NOTICE_LOG_FMT(ROLLBACK, "Diag dirty pages by 1 MB (1-frame gap): MEM1 {}; MEM2 {}",
                   TopBuckets(s_pages.mem1_buckets, 0x80000000u),
                   TopBuckets(s_pages.mem2_buckets, 0x90000000u));
  }
}

void CopyRam(std::vector<u8>* dst, const u8* src, std::size_t size)
{
#if defined(_M_X86_64)
  if (s_ntcopy)
  {
    dst->resize(size);
    u8* const out = dst->data();
    const std::size_t head =
        std::min(size, (16 - (reinterpret_cast<std::uintptr_t>(out) & 15)) & std::size_t{15});
    std::memcpy(out, src, head);
    std::size_t i = head;
    for (; i + 64 <= size; i += 64)
    {
      const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
      const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 16));
      const __m128i c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 32));
      const __m128i d = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i + 48));
      _mm_stream_si128(reinterpret_cast<__m128i*>(out + i), a);
      _mm_stream_si128(reinterpret_cast<__m128i*>(out + i + 16), b);
      _mm_stream_si128(reinterpret_cast<__m128i*>(out + i + 32), c);
      _mm_stream_si128(reinterpret_cast<__m128i*>(out + i + 48), d);
    }
    std::memcpy(out + i, src + i, size - i);
    _mm_sfence();
    return;
  }
#endif
  dst->assign(src, src + size);
}

void AddSnapshotSave(double state_ms, double mem1_ms, double mem2_ms)
{
  s_live.cur.save_ms += state_ms + mem1_ms + mem2_ms;
  ++s_live.cur.saves;
  s_snap.state += state_ms;
  s_snap.mem1 += mem1_ms;
  s_snap.mem2 += mem2_ms;
  ++s_snap.saves;
}

void AddCowSave(double state_ms, double protect_ms)
{
  s_live.cur.save_ms += state_ms + protect_ms;
  ++s_live.cur.saves;
  s_snap.cow_state += state_ms;
  s_snap.cow_protect += protect_ms;
  ++s_snap.cow_saves;
}

void AddRingLoad(double ms, std::size_t changed_blocks, Rollback::CodeKept kept,
                 std::size_t blocks_dropped)
{
  s_live.cur.load_ms += ms;
  ++s_live.cur.loads;
  s_live.cur.jit_dropped += blocks_dropped;
  s_snap.ring_loads.push_back(static_cast<float>(ms));
  s_snap.ring_load_blocks.push_back(static_cast<float>(changed_blocks));
  s_snap.ring_load_jit_dropped.push_back(static_cast<float>(blocks_dropped));
  const auto index = static_cast<std::size_t>(kept);
  if (index < s_snap.ring_loads_kept.size())
    ++s_snap.ring_loads_kept[index];
}

void AddRerunCompiles(std::size_t blocks)
{
  s_snap.rerun_compiles.push_back(static_cast<float>(blocks));
}

void AddLiveWait(double ms)
{
  s_live.cur.wait_ms += ms;
}

void AddLiveRerunFrame()
{
  ++s_live.cur.reruns;
}

void OnLiveFrame(int frame)
{
  if (!s_snaptime)
    return;
  const auto now = Clock::now();
  const u64 compiled = JitBaseBlockCache::BlocksCompiled();
  const u64 faults = Rollback::Cow::GetCounters().faults;
  const WriteMarks::Stats marks = WriteMarks::GetStats();
  FrameWork& w = s_live.cur;
  if (s_live.started)
  {
    // Counters restart when a session arms.
    const auto since = [](u64 value, u64 base) { return value >= base ? value - base : value; };
    w.wall_ms = Ms(s_live.last, now);
    w.jit_compiled = since(compiled, s_live.compiled_base);
    w.faults = since(faults, s_live.faults_base);
    w.marks_pages = since(marks.driven_pages, s_live.marks_base);
    w.audited_pages = since(marks.pages_audited, s_live.audited_base);
    w.compares = since(marks.compares, s_live.compares_base);
    w.fallback = marks.fallback && !s_live.fallback_base;
    ++s_live.frames;
    if (w.wall_ms > 33.334)
    {
      FrameWork& sum = s_live.slow_sum;
      ++s_live.slow;
      sum.wall_ms += w.wall_ms;
      sum.save_ms += w.save_ms;
      sum.load_ms += w.load_ms;
      sum.wait_ms += w.wait_ms;
      sum.saves += w.saves;
      sum.loads += w.loads;
      sum.reruns += w.reruns;
      sum.jit_compiled += w.jit_compiled;
      sum.jit_dropped += w.jit_dropped;
      sum.faults += w.faults;
      sum.marks_pages += w.marks_pages;
      sum.audited_pages += w.audited_pages;
      sum.compares += w.compares;
    }
    auto& worst = s_live.worst;
    for (std::size_t i = 0; i < worst.size(); ++i)
    {
      if (worst[i].frame < 0 || w.wall_ms > worst[i].wall_ms)
      {
        for (std::size_t j = worst.size() - 1; j > i; --j)
          worst[j] = worst[j - 1];
        worst[i] = w;
        break;
      }
    }
  }
  // The frame starting now.
  s_live.started = true;
  s_live.last = now;
  s_live.compiled_base = compiled;
  s_live.faults_base = faults;
  s_live.marks_base = marks.driven_pages;
  s_live.audited_base = marks.pages_audited;
  s_live.compares_base = marks.compares;
  s_live.fallback_base = marks.fallback;
  w = FrameWork{};
  w.frame = frame;
}

void AddPortSave(double ms)
{
  s_snap.port_saves.push_back(static_cast<float>(ms));
}

namespace
{
struct JitCodeWord
{
  u32 word = 0;
  u32 clears = 0;       // s_jit_clears when it was compiled
  bool guest = false;   // invalidated by the guest (icbi, dcbst/dcbf) since
  bool forced = false;  // invalidated by a rollback restore since
};
FILE* const s_jit_code_file = [] {
  const char* path = std::getenv("YG_JITCODE_LOG");
  return path && *path ? std::fopen(path, "w") : nullptr;
}();
std::unordered_map<u32, JitCodeWord> s_jit_words;
// The words each block's latest compile read, by block start.
std::unordered_map<u32, std::vector<std::pair<u32, u32>>> s_jit_block_words;
u32 s_jit_clears = 0;
int s_jit_frame = 0;

// The word at an address in MEM1 or MEM2, or nothing. Avoids Memory::Read_U32, which raises a
// panic alert for other addresses.
std::optional<u32> RamWord(Memory::MemoryManager& memory, u32 address)
{
  const u32 physical = address & 0x3FFFFFFF;
  if (physical <= memory.GetRamSizeReal() - 4)
    return Common::swap32(memory.GetRAM() + physical);
  const u32 offset = physical & 0x0FFFFFFF;
  if (memory.GetEXRAM() && (physical >> 28) == 1 && memory.GetExRamSizeReal() >= 4 &&
      offset <= memory.GetExRamSizeReal() - 4)
  {
    return Common::swap32(memory.GetEXRAM() + offset);
  }
  return std::nullopt;
}

// What an instruction fetch at `address` reads now, including the profile's kept game code
// (Orca::KeptInstruction).
std::optional<u32> FetchWord(Memory::MemoryManager& memory, u32 address)
{
  const std::optional<u32> ram = RamWord(memory, address);
  if (!ram)
    return std::nullopt;
  return Orca::KeptInstruction(address & 0x3FFFFFFF, *ram);
}
}  // namespace

const bool g_jit_code_log = s_jit_code_file != nullptr;

void JitCodeSetFrame(int frame)
{
  s_jit_frame = frame;
  if (s_jit_code_file && frame % 60 == 0)
    std::fflush(s_jit_code_file);
}

void JitCodeCompiled(u32 block_start, const std::vector<std::pair<u32, u32>>& words)
{
  if (!s_jit_code_file)
    return;
  auto& memory = Core::System::GetInstance().GetMemory();
  for (const auto& [address, word] : words)
  {
    const std::optional<u32> in_ram = FetchWord(memory, address);
    if (!in_ram)
      continue;
    const u32 ram = *in_ram;
    auto [it, fresh] = s_jit_words.try_emplace(address);
    JitCodeWord& w = it->second;
    if (!fresh && w.word != word)
    {
      const char* why = w.guest  ? "guest" :
                        w.forced ? "forced" :
                        w.clears != s_jit_clears ? "clear" :
                                                   "none";
      std::fprintf(s_jit_code_file, "%d chg %08x %08x %08x %08x %s %08x\n", s_jit_frame, address,
                   w.word, word, ram, why, block_start);
    }
    if (word != ram)
    {
      std::fprintf(s_jit_code_file, "%d stale %08x %08x %08x %08x - %08x\n", s_jit_frame, address,
                   w.word, word, ram, block_start);
    }
    w = {word, s_jit_clears, false, false};
  }
  s_jit_block_words[block_start] = words;
}

void JitCodeCensus(const Core::CPUThreadGuard& guard, const char* why)
{
  if (!s_jit_code_file)
    return;
  Core::System& system = guard.GetSystem();
  auto& memory = system.GetMemory();
  std::map<u32, std::pair<u32, u32>> stale;  // address -> (compiled, RAM)
  std::size_t blocks = 0;
  system.GetJitInterface().RunOnBlocks(guard, [&](const JitBlock& block) {
    ++blocks;
    const auto it = s_jit_block_words.find(block.effectiveAddress);
    if (it == s_jit_block_words.end())
      return;
    for (const auto& [address, word] : it->second)
    {
      if (const std::optional<u32> ram = FetchWord(memory, address); ram && *ram != word)
        stale[address] = {word, *ram};
    }
  });
  for (const auto& [address, words] : stale)
  {
    std::fprintf(s_jit_code_file, "%d stalecode %08x %08x %08x %s\n", s_jit_frame, address,
                 words.first, words.second, why);
  }
  std::fprintf(s_jit_code_file, "%d census %s: %zu blocks, %zu words compiled other than RAM\n",
               s_jit_frame, why, blocks, stale.size());
  std::fflush(s_jit_code_file);
}

void JitCodeInvalidated(u32 address, u32 length, bool forced)
{
  if (!s_jit_code_file || length == 0)
    return;
  const u64 end = static_cast<u64>(address) + length;
  if (length <= 4096)
  {
    for (u64 a = address & ~3u; a < end; a += 4)
    {
      if (auto it = s_jit_words.find(static_cast<u32>(a)); it != s_jit_words.end())
        (forced ? it->second.forced : it->second.guest) = true;
    }
    return;
  }
  for (auto& [a, w] : s_jit_words)
  {
    if (a >= address && a < end)
      (forced ? w.forced : w.guest) = true;
  }
}

void JitCodeCleared(const char* why)
{
  if (!s_jit_code_file)
    return;
  ++s_jit_clears;
  std::fprintf(s_jit_code_file, "%d clear %s\n", s_jit_frame, why);
}

void JitCodeNote(const std::string& line)
{
  if (s_jit_code_file)
    std::fprintf(s_jit_code_file, "%d note %s\n", s_jit_frame, line.c_str());
}

void AddPortLoad(double ms)
{
  s_snap.port_loads.push_back(static_cast<float>(ms));
}
}  // namespace Rollback::Diag
