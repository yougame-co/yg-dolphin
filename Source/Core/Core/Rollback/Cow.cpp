// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/Cow.h"

#include <algorithm>
#include <chrono>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include <xxh3.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "Common/AtomicRef.h"
#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/HW/Memmap.h"
#include "Core/MemTools.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/UndoLog.h"
#include "Core/System.h"

namespace Rollback::Cow
{
namespace
{
constexpr u32 MEM2_PHYSICAL = 0x10000000u;
constexpr std::size_t MAX_VIEWS = 64;
// The widest single host store (AVX-512, arm64 DC ZVA).
constexpr std::size_t MAX_ACCESS = 64;
// Spare page buffers kept ready at each snapshot so a fault rarely allocates.
constexpr std::size_t RESERVE_PAGES = 512;
// A worker checksum holds the lock for this much RAM at a time: a fault on the CPU thread waits
// at most one batch's hashing (a few tens of microseconds), not the whole of RAM's.
constexpr std::size_t CHECKSUM_BATCH_BYTES = 128 * 1024;

// Hot pages. A fault costs far more than a page copy (~12 us vs under 1 us for 16 KB on Apple
// Silicon), and games write mostly the same pages every frame. So a recently written page stays
// writable and each snapshot copies it up front. A page's heat is how many more snapshots it stays
// hot: set on a fault, raised to the max while its bytes keep changing, and counting down while
// they don't. At zero it is protected again. YG_COW_FAULT_HEAT and YG_COW_HEAT (0-255) override
// the defaults for tuning.
int EnvHeat(const char* name, int fallback)
{
  const char* value = std::getenv(name);
  return value && *value ? std::clamp(std::atoi(value), 0, 255) : fallback;
}
// Online matches save every frame (OnlineMatch.cpp SessionConfig). A page there stays hot for 64
// snapshots after its last change: games rewrite many pages every few frames, and with a shorter
// heat each such page faults again on every rewrite, while keeping it hot costs only a compare per
// snapshot (shared across helper threads, below). YG_CONFIRMED_SAVE_EVERY=0 turns those saves off
// and keeps changing pages hot for 255.
const bool PER_FRAME_SAVES = [] {
  const char* value = std::getenv("YG_CONFIRMED_SAVE_EVERY");
  return !(value && value[0] == '0');
}();
const u8 HEAT_AFTER_FAULT = static_cast<u8>(EnvHeat("YG_COW_FAULT_HEAT", 64));
const u8 HEAT_WHILE_CHANGING = static_cast<u8>(EnvHeat("YG_COW_HEAT", PER_FRAME_SAVES ? 64 : 255));

// Granule saves. A hot page keeps a shadow copy of what it held at the newest snapshot instead of a
// whole-page copy in the log. Each snapshot compares the page with its shadow and logs only the
// granules (UndoLog::GRANULE bytes) that changed, so a page where one word moved costs 64 bytes, not
// the page. YG_COW_GRANULES=0 turns them off.
bool GRANULE_SAVES = [] {
  const char* value = std::getenv("YG_COW_GRANULES");
  return !(value && value[0] == '0');
}();

// Parallel shadow compares (YG_COW_DIFF_THREADS=<n>, 0-8): a snapshot's page compares are split
// between the caller and n helper threads. The caller then logs the changed granules alone, in page
// order, so the log is the same as with one thread. The default is one helper when the machine has a
// hardware thread to spare beyond the CPU, GPU and audio threads: more helpers cost CPU without
// helping (a test system, 60 ms, delay 1: one helper 107.5% vs three 118.5%, slow frames 0.75 vs 1.75 a
// minute; none had the same CPU but 6 slow frames a minute). YG_COW_DIFF_THREADS=0 turns it off.
const int DIFF_THREADS = [] {
  const char* value = std::getenv("YG_COW_DIFF_THREADS");
  if (value && *value)
    return std::clamp(std::atoi(value), 0, 8);
  return std::clamp(static_cast<int>(std::thread::hardware_concurrency()) - 3, 0, 1);
}();
// Below this many open pages the hand-off costs more than it saves. Tests lower it.
std::size_t s_min_parallel_pages = 128;

class DiffPool
{
public:
  explicit DiffPool(int helpers)
  {
    for (int i = 0; i < helpers; ++i)
      m_threads.emplace_back([this, i] { Run(i + 1); });
  }
  int Parts() const { return static_cast<int>(m_threads.size()) + 1; }
  // Runs job(part) for every part, the caller taking part 0, and returns once all are done.
  void RunParts(const std::function<void(int)>& job)
  {
    {
      std::lock_guard lock(m_mutex);
      m_job = &job;
      m_pending = static_cast<int>(m_threads.size());
      ++m_generation;
    }
    m_start.notify_all();
    job(0);
    std::unique_lock lock(m_mutex);
    m_done.wait(lock, [this] { return m_pending == 0; });
    m_job = nullptr;
  }

private:
  void Run(int part)
  {
    u64 seen = 0;
    for (;;)
    {
      const std::function<void(int)>* job;
      {
        std::unique_lock lock(m_mutex);
        m_start.wait(lock, [&] { return m_generation != seen; });
        seen = m_generation;
        job = m_job;
      }
      (*job)(part);
      std::lock_guard lock(m_mutex);
      if (--m_pending == 0)
        m_done.notify_one();
    }
  }

  std::mutex m_mutex;
  std::condition_variable m_start;
  std::condition_variable m_done;
  const std::function<void(int)>* m_job = nullptr;
  int m_pending = 0;
  u64 m_generation = 0;
  std::vector<std::thread> m_threads;
};

// Never destroyed, like the tracker: its threads wait for work until the process ends.
DiffPool& Pool()
{
  static DiffPool* const pool = new DiffPool(DIFF_THREADS);
  return *pool;
}

struct ViewInfo
{
  u8* base;
  u8* end;
  std::size_t first_page;
  u64 bit;  // Disjoint runs clipped from the same host mapping share one open_in bit.
};

// The tracker's lock. The worker checksum takes it once per batch, hundreds of times per checksum,
// and a plain mutex may hand it straight back to the worker while a fault or a host write (the
// video thread's EFB and XFB copies) waits, for up to a whole checksum. Every other caller counts
// itself while it waits, and the worker takes the lock only while none is waiting.
class TrackerLock
{
public:
  void lock()
  {
    m_waiting.fetch_add(1, std::memory_order_relaxed);
    m_mutex.lock();
    m_waiting.fetch_sub(1, std::memory_order_relaxed);
  }
  void unlock() { m_mutex.unlock(); }
  // For the worker checksum.
  void LockBehindOthers()
  {
    while (true)
    {
      while (m_waiting.load(std::memory_order_acquire) > 0)
        std::this_thread::yield();
      m_mutex.lock();
      if (m_waiting.load(std::memory_order_acquire) == 0)
        return;
      m_mutex.unlock();
    }
  }

private:
  std::mutex m_mutex;
  std::atomic<int> m_waiting{0};
};

struct Tracker
{
  TrackerLock lock;
  const void* owner = nullptr;
  std::size_t page_size = 0;
  std::vector<Area> areas;
  std::vector<std::size_t> area_first_page;  // global index of each area's first page
  std::vector<ViewInfo> views;               // writeable views only
  // Optional CPU lookup for sparse tracking. Preserve the mapping order used for
  // faults and protection, and use the original scan for small or overlapping maps.
  std::vector<ViewInfo> write_index;
  std::unique_ptr<UndoLog> log;
  // A recovery copy spans both banks. Only Region pages participate in the undo log and
  // per-frame hot set. Other pages can stay open between recovery points.
  struct RecoveryPage
  {
    bool undo = false;
    bool dirty = false;
  };
  std::vector<RecoveryPage> recovery;
  bool fail_reprotect_for_test = false;
  // Per page: view.bit set when the page is writable in that mapping.
  std::vector<u64> open_in;
  std::vector<u32> open_pages;  // writable pages participating in the undo log
  // Per page: remaining heat, and whether a fault (not a snapshot copy) saved it since the newest
  // snapshot.
  std::vector<u8> heat;
  std::vector<u8> fault_recorded;
  // Granule saves: per page, its shadow (null when it has none) and whether it changed since the
  // newest snapshot. A shadowed page is open; with the newest log's granules for it, its shadow
  // gives what it held at the newest snapshot.
  std::vector<u8*> shadow;
  std::vector<u8> changed;
  std::vector<std::unique_ptr<u8[]>> shadow_blocks;
  std::vector<u8*> shadow_free;
  // Parallel shadow compares: each open page's changed granules, by its index in open_pages.
  std::vector<UndoLog::Granules> diffs;
  // During a restore: per page, 1 + its index in diffs while it has shadow changes left to undo,
  // else 0.
  std::vector<u32> diff_slot;
  Counters counters;
  // Ids stay unique across arms, so a stale id never names another ring's snapshot.
  u64 next_id = 1;
  // The worker checksum (StartChecksum): the snapshot it hashes (0: none running), whether that
  // snapshot was dropped meanwhile, and the last finished one's result until taken.
  u64 job_id = 0;
  bool job_drop_pending = false;
  u64 done_id = 0;
  bool done_ok = false;
  ChecksumResult done;
  std::size_t test_batch_pages = 0;
  std::function<void()> test_between_batches;
};

// Never destroyed: a fault or a static destructor may still use it at exit.
Tracker& T()
{
  static Tracker* const tracker = new Tracker;
  return *tracker;
}

// HandleFault's lock-free early out.
std::atomic<bool> s_armed{false};

std::size_t HostPageSize()
{
#ifdef _WIN32
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  return info.dwPageSize;
#else
  return static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
#endif
}

bool Protect(u8* address, std::size_t size, bool writable)
{
#ifdef _WIN32
  DWORD old_protect;
  if (VirtualProtect(address, size, writable ? PAGE_READWRITE : PAGE_READONLY, &old_protect))
    return true;
#else
  if (mprotect(address, size, writable ? (PROT_READ | PROT_WRITE) : PROT_READ) == 0)
    return true;
#endif
  ERROR_LOG_FMT(MEMMAP, "Rollback COW: could not make {} bytes at {} {}", size, fmt::ptr(address),
                writable ? "writable" : "read-only");
  return false;
}

u8* AliasOf(const Tracker& t, std::size_t page)
{
  const std::size_t area = static_cast<std::size_t>(
      std::upper_bound(t.area_first_page.begin(), t.area_first_page.end(), page) -
      t.area_first_page.begin() - 1);
  return t.areas[area].alias + (page - t.area_first_page[area]) * t.page_size;
}

u32 PhysicalOf(const Tracker& t, std::size_t page)
{
  const std::size_t area = static_cast<std::size_t>(
      std::upper_bound(t.area_first_page.begin(), t.area_first_page.end(), page) -
      t.area_first_page.begin() - 1);
  return t.areas[area].physical_address +
         static_cast<u32>((page - t.area_first_page[area]) * t.page_size);
}

// Clips the writeable views to the tracked areas, as page ranges. False if one is not
// page-aligned or there are too many.
bool BuildViews(const Tracker& t, const std::vector<View>& views, std::vector<ViewInfo>* out)
{
  out->clear();
  std::size_t mappings = 0;
  for (const View& view : views)
  {
    if (!view.writeable || !view.base)
      continue;
    u64 bit = 0;
    for (std::size_t a = 0; a < t.areas.size(); ++a)
    {
      const Area& area = t.areas[a];
      const u64 start = std::max<u64>(view.physical_address, area.physical_address);
      const u64 end = std::min<u64>(u64{view.physical_address} + view.size,
                                    u64{area.physical_address} + area.size);
      if (start >= end)
        continue;
      u8* const base = view.base + (start - view.physical_address);
      if ((start - area.physical_address) % t.page_size != 0 ||
          (end - start) % t.page_size != 0 || reinterpret_cast<uintptr_t>(base) % t.page_size != 0)
      {
        ERROR_LOG_FMT(MEMMAP, "Rollback COW: a view of {:08x}..{:08x} is not page-aligned", start,
                      end);
        return false;
      }
      if (!bit)
      {
        if (mappings == MAX_VIEWS)
        {
          ERROR_LOG_FMT(MEMMAP, "Rollback COW: more than {} RAM mappings", MAX_VIEWS);
          return false;
        }
        bit = u64{1} << mappings++;
      }
      out->push_back(ViewInfo{base, base + (end - start),
                              t.area_first_page[a] + (start - area.physical_address) / t.page_size,
                              bit});
    }
  }
  return true;
}

void IndexHostWrites(Tracker& t)
{
  t.write_index.clear();
  if (t.views.size() <= 8)
    return;
  t.write_index = t.views;
  std::ranges::sort(t.write_index, std::less<>{}, &ViewInfo::base);
  for (std::size_t i = 1; i < t.write_index.size(); ++i)
  {
    if (std::less<>{}(t.write_index[i].base, t.write_index[i - 1].end))
    {
      t.write_index.clear();
      return;
    }
  }
}

// Makes every page read-only in every view.
bool ProtectAll(Tracker& t)
{
  bool ok = true;
  for (const ViewInfo& view : t.views)
    ok &= Protect(view.base, static_cast<std::size_t>(view.end - view.base), false);
  std::fill(t.open_in.begin(), t.open_in.end(), 0);
  t.open_pages.clear();
  return ok;
}

// Re-protects `pages` (open, sorted) in each view where they are writable, one call per run of
// adjacent pages.
bool Reprotect(Tracker& t, const std::vector<u32>& pages)
{
  for (const ViewInfo& view : t.views)
  {
    const u64 bit = view.bit;
    const std::size_t end = view.first_page + (view.end - view.base) / t.page_size;
    std::size_t i = std::lower_bound(pages.begin(), pages.end(), view.first_page) - pages.begin();
    while (i < pages.size() && pages[i] < end)
    {
      if (!(t.open_in[pages[i]] & bit))
      {
        ++i;
        continue;
      }
      const std::size_t first = pages[i];
      std::size_t last = first;
      ++i;
      while (i < pages.size() && pages[i] < end && pages[i] == last + 1 &&
             (t.open_in[pages[i]] & bit))
      {
        last = pages[i];
        ++i;
      }
      if (t.fail_reprotect_for_test ||
          !Protect(view.base + (first - view.first_page) * t.page_size,
                   (last - first + 1) * t.page_size, false))
        return false;
    }
  }
  for (const u32 page : pages)
    t.open_in[page] = 0;
  t.counters.pages_reprotected += pages.size();
  return true;
}

void UnprotectAll(Tracker& t);
void ResetLocked(Tracker& t);

// At a snapshot or restore: decides which open pages stay hot and re-protects the rest.
// `measure` updates heat by comparing each page with its saved copy; a restore passes false because
// it has just discarded those copies.
bool SettleOpenPages(Tracker& t, bool measure)
{
  std::vector<u32> hot, cold;
  for (const u32 page : t.open_pages)
  {
    // Pages saved by a fault keep the heat the fault gave them.
    if (measure && t.shadow[page])
    {
      t.heat[page] =
          t.changed[page] ? HEAT_WHILE_CHANGING :
                            static_cast<u8>(t.heat[page] > 0 ? t.heat[page] - 1 : 0);
    }
    else if (measure && !t.fault_recorded[page])
    {
      const u8* const pre_image = t.log->NewestPreImage(page);
      const bool changed =
          pre_image && std::memcmp(pre_image, AliasOf(t, page), t.page_size) != 0;
      t.heat[page] =
          changed ? HEAT_WHILE_CHANGING : static_cast<u8>(t.heat[page] > 0 ? t.heat[page] - 1 : 0);
    }
    t.fault_recorded[page] = 0;
    t.changed[page] = 0;
    if (t.heat[page] > 0)
    {
      hot.push_back(page);
    }
    else
    {
      if (t.shadow[page])
      {
        t.shadow_free.push_back(t.shadow[page]);
        t.shadow[page] = nullptr;
      }
      cold.push_back(page);
    }
  }
  if (t.fail_reprotect_for_test && cold.empty() && !hot.empty())
    cold.push_back(hot.back());
  std::sort(cold.begin(), cold.end());
  if (!Reprotect(t, cold))
  {
    // A still-writable page would escape both the next undo log and the recovery copy.
    ERROR_LOG_FMT(ROLLBACK, "Rollback: COW re-protection failed, dropping all snapshots");
    UnprotectAll(t);
    ResetLocked(t);
    return false;
  }
  t.open_pages = std::move(hot);
  return true;
}

u8* TakeShadow(Tracker& t)
{
  if (t.shadow_free.empty())
  {
    constexpr std::size_t BLOCK = 64;
    t.shadow_blocks.push_back(std::make_unique<u8[]>(BLOCK * t.page_size));
    for (std::size_t i = 0; i < BLOCK; ++i)
      t.shadow_free.push_back(t.shadow_blocks.back().get() + i * t.page_size);
  }
  u8* const buffer = t.shadow_free.back();
  t.shadow_free.pop_back();
  return buffer;
}

void DropShadows(Tracker& t)
{
  for (u8*& buffer : t.shadow)
  {
    if (buffer)
      t.shadow_free.push_back(buffer);
    buffer = nullptr;
  }
}

// The granules where a shadowed page's live bytes differ from its shadow. Reads only.
UndoLog::Granules DiffShadow(const Tracker& t, u32 page, std::size_t granule, std::size_t count)
{
  UndoLog::Granules diff;
  const u8* const shadow = t.shadow[page];
  const u8* const live = AliasOf(t, page);
  if (std::memcmp(live, shadow, t.page_size) == 0)
    return diff;
  for (std::size_t g = 0; g < count; ++g)
  {
    if (std::memcmp(live + g * granule, shadow + g * granule, granule) != 0)
      diff.Add(g);
  }
  return diff;
}

void LogShadowDiff(Tracker& t, u32 page, const UndoLog::Granules& diff, std::size_t granule)
{
  u8* const shadow = t.shadow[page];
  const u8* const live = AliasOf(t, page);
  t.counters.granules_logged += t.log->RecordGranules(page, shadow, diff);
  diff.ForEach(
      [&](std::size_t g) { std::memcpy(shadow + g * granule, live + g * granule, granule); });
  t.changed[page] = 1;
}

// Fills t.diffs (by index in open_pages) with each shadowed page's granules that differ from its
// shadow; empty for unshadowed pages. The compares run on the helpers too when there are enough
// pages; nothing else touches RAM meanwhile (the caller holds the lock, and a snapshot or restore
// runs with the GPU thread synced). `alongside`, if set, runs once meanwhile, on a helper when
// there is one; it must not touch tracked RAM.
void DiffShadows(Tracker& t, const std::function<void()>& alongside)
{
  const std::size_t granule = std::min(UndoLog::GRANULE, t.page_size);
  const std::size_t count = t.log->GranuleCount();
  const std::size_t n = t.open_pages.size();
  t.diffs.resize(n);
  const auto diff_range = [&](std::size_t lo, std::size_t hi) {
    for (std::size_t i = lo; i < hi; ++i)
    {
      const u32 page = t.open_pages[i];
      t.diffs[i] = t.shadow[page] ? DiffShadow(t, page, granule, count) : UndoLog::Granules{};
    }
  };
  if (DIFF_THREADS > 0 && n >= s_min_parallel_pages)
  {
    DiffPool& pool = Pool();
    const std::size_t parts = static_cast<std::size_t>(pool.Parts());
    pool.RunParts([&](int part) {
      const std::size_t p = static_cast<std::size_t>(part);
      if (alongside && p == parts - 1)
        alongside();
      diff_range(n * p / parts, n * (p + 1) / parts);
    });
    return;
  }
  diff_range(0, n);
  if (alongside)
    alongside();
}

// Granule saves: logs into the newest log what each shadowed page's changed granules held at the
// newest snapshot (their shadow bytes) and brings the shadows up to date with live RAM.
void FinalizeShadows(Tracker& t)
{
  const std::size_t granule = std::min(UndoLog::GRANULE, t.page_size);
  DiffShadows(t, {});
  for (std::size_t i = 0; i < t.open_pages.size(); ++i)
  {
    const u32 page = t.open_pages[i];
    if (!t.shadow[page])
      continue;
    ++t.counters.pages_diffed;
    if (t.diffs[i].Any())
      LogShadowDiff(t, page, t.diffs[i], granule);
  }
}

// Saves the hot pages for the newest snapshot now, since they stay writable and will not fault:
// a whole copy in the newest log, or with granule saves a shadow for each hot page without one.
void CopyHotPages(Tracker& t)
{
  for (const u32 page : t.open_pages)
  {
    if (!GRANULE_SAVES)
    {
      if (t.log->Record(page, AliasOf(t, page)))
        ++t.counters.pages_copied;
    }
    else if (!t.shadow[page])
    {
      t.shadow[page] = TakeShadow(t);
      std::memcpy(t.shadow[page], AliasOf(t, page), t.page_size);
      ++t.counters.pages_copied;
    }
  }
}

// What `page` held at a snapshot where no log has it: live bytes, or for a shadowed page (whose
// live bytes may have moved since) its shadow.
const u8* BaseOf(const Tracker& t, std::size_t page)
{
  return t.shadow[page] ? t.shadow[page] : AliasOf(t, page);
}

// For pages [first, end), a pointer to each one's bytes at snapshot `id` (which must be held).
// Pages with only some granules logged are built in `scratch`.
void PagesAt(const Tracker& t, u64 id, std::size_t first, std::size_t end,
             std::vector<const u8*>* out, std::vector<u8>* scratch)
{
  struct Piece
  {
    u32 page;
    const u8* data;
    UndoLog::Granules granules;
  };
  std::vector<Piece> pieces;
  t.log->ForEachPreImage(id, [&](std::size_t page, const u8* data, const UndoLog::Granules& g) {
    if (page >= first && page < end)
      pieces.push_back(Piece{static_cast<u32>(page), data, g});
  });
  out->assign(end - first, nullptr);
  // A piece holding every granule is its page's only one; the rest are built over the base.
  std::vector<std::size_t> slot(end - first, SIZE_MAX);
  std::size_t built = 0;
  for (const Piece& piece : pieces)
  {
    if (!(piece.granules == t.log->AllGranules()) && slot[piece.page - first] == SIZE_MAX)
      slot[piece.page - first] = built++;
  }
  scratch->resize(built * t.page_size);
  for (std::size_t i = first; i < end; ++i)
  {
    if (slot[i - first] != SIZE_MAX)
    {
      u8* const at = scratch->data() + slot[i - first] * t.page_size;
      std::memcpy(at, BaseOf(t, i), t.page_size);
      (*out)[i - first] = at;
    }
  }
  const std::size_t granule = std::min(UndoLog::GRANULE, t.page_size);
  for (const Piece& piece : pieces)
  {
    const std::size_t i = piece.page - first;
    if (slot[i] == SIZE_MAX)
    {
      (*out)[i] = piece.data;
      continue;
    }
    u8* const at = scratch->data() + slot[i] * t.page_size;
    piece.granules.ForEach([&](std::size_t g) {
      std::memcpy(at + g * granule, piece.data + g * granule, granule);
    });
  }
  for (std::size_t i = first; i < end; ++i)
  {
    if (!(*out)[i - first])
      (*out)[i - first] = BaseOf(t, i);
  }
}

// Saves `page` into the newest log (if not saved yet) and makes it writable in view `v`. False if
// it was already writable there, meaning the fault was not caused by our protection.
bool OpenPage(Tracker& t, std::size_t v, std::size_t page)
{
  const u64 bit = t.views[v].bit;
  if (t.open_in[page] & bit)
    return false;
  const bool undo = t.recovery.empty() || t.recovery[page].undo;
  if (!t.recovery.empty())
    t.recovery[page].dirty = true;
  // A shadowed page's writes are found by comparing it with its shadow.
  if (undo && !t.shadow[page] && t.log->Record(page, AliasOf(t, page)))
  {
    ++t.counters.pages_recorded;
    t.fault_recorded[page] = 1;
    t.heat[page] = std::max(t.heat[page], HEAT_AFTER_FAULT);
  }
  const ViewInfo& view = t.views[v];
  if (!Protect(view.base + (page - view.first_page) * t.page_size, t.page_size, true))
    return false;
  if (undo && t.open_in[page] == 0)
    t.open_pages.push_back(static_cast<u32>(page));
  // Released after the save above, for AlreadyOpen.
  std::atomic_ref(t.open_in[page]).store(t.open_in[page] | bit, std::memory_order_release);
  return true;
}

void UnprotectAll(Tracker& t)
{
  for (const ViewInfo& view : t.views)
    Protect(view.base, static_cast<std::size_t>(view.end - view.base), true);
}

void ResetLocked(Tracker& t)
{
  s_armed.store(false, std::memory_order_release);
  if (t.log)
    t.next_id = t.log->NextId();
  t.owner = nullptr;
  t.views.clear();
  t.write_index.clear();
  t.areas.clear();
  t.area_first_page.clear();
  t.recovery.clear();
  t.fail_reprotect_for_test = false;
  t.open_in.clear();
  t.open_pages.clear();
  t.heat.clear();
  t.fault_recorded.clear();
  t.shadow.clear();
  t.changed.clear();
  t.diff_slot.clear();
  t.shadow_free.clear();
  t.shadow_blocks.clear();
  t.log.reset();
}
}  // namespace

std::size_t PageSize()
{
  static const std::size_t page_size = HostPageSize();
  return page_size;
}

bool Arm(const void* owner, const std::vector<Area>& areas, const std::vector<View>& views,
         std::span<const Area> undo_areas)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (t.owner)
    return t.owner == owner;
  if (!EMM::IsExceptionHandlerSupported() || areas.empty())
    return false;

  t.page_size = PageSize();
  std::size_t pages = 0;
  for (const Area& area : areas)
  {
    if (!area.alias || area.size % t.page_size != 0 || area.physical_address % t.page_size != 0)
    {
      ResetLocked(t);
      return false;
    }
    t.area_first_page.push_back(pages);
    pages += area.size / t.page_size;
  }
  if (!undo_areas.empty())
  {
    // Whole banks in physical order, including padding outside the gameplay set.
    if (areas.size() > 2 || areas[0].physical_address != 0 ||
        (areas.size() == 2 && areas[1].physical_address != MEM2_PHYSICAL))
    {
      ResetLocked(t);
      return false;
    }
    t.recovery.resize(pages);
    for (const Area& run : undo_areas)
    {
      const std::size_t bank = run.physical_address >= MEM2_PHYSICAL ? 1 : 0;
      if (bank >= areas.size() || run.physical_address % t.page_size || run.size % t.page_size ||
          u64{run.physical_address} + run.size > u64{areas[bank].physical_address} + areas[bank].size)
      {
        ResetLocked(t);
        return false;
      }
      const auto first = t.area_first_page[bank] +
                         (run.physical_address - areas[bank].physical_address) / t.page_size;
      for (std::size_t i = 0; i < run.size / t.page_size; ++i)
        t.recovery[first + i].undo = true;
    }
  }
  t.areas = areas;
  if (!BuildViews(t, views, &t.views))
  {
    ResetLocked(t);
    return false;
  }
  IndexHostWrites(t);
  t.log = std::make_unique<UndoLog>(t.page_size, pages, t.next_id);
  t.log->Reserve(RESERVE_PAGES);
  t.open_in.assign(pages, 0);
  t.open_pages.reserve(pages);
  t.heat.assign(pages, 0);
  t.fault_recorded.assign(pages, 0);
  t.shadow.assign(pages, nullptr);
  t.changed.assign(pages, 0);
  t.diff_slot.assign(pages, 0);
  t.owner = owner;
  // The handler must be installed and s_armed set before any page is protected.
  EMM::InstallCowFallbackHandler();
  s_armed.store(true, std::memory_order_release);
  if (!ProtectAll(t))
  {
    UnprotectAll(t);
    ResetLocked(t);
    return false;
  }
  NOTICE_LOG_FMT(ROLLBACK, "Rollback: copy-on-write snapshots over {} KB pages, {} views",
                 t.page_size / 1024, t.views.size());
  return true;
}

bool ArmForSystem(Core::System& system, const void* owner, std::span<const Area> undo_areas)
{
  auto& memory = system.GetMemory();
  std::vector<Area> areas;
  if (u8* alias = memory.GetRollbackAlias(false))
    areas.push_back(Area{alias, 0, memory.GetRamSize()});
  else
    return false;
  // Page-table mappings (MMU emulation) would mean far too many views, each change re-protecting
  // all of RAM.
  if (memory.HasPageTableMappings())
    return false;
  if (memory.GetEXRAM())
  {
    u8* alias = memory.GetRollbackAlias(true);
    if (!alias)
      return false;
    areas.push_back(Area{alias, MEM2_PHYSICAL, memory.GetExRamSize()});
  }
  std::vector<View> views;
  for (const auto& view : memory.GetGuestRamViews())
    views.push_back(View{view.base, view.physical_address, view.size, view.writeable});
  return Arm(owner, areas, views, undo_areas);
}

std::optional<std::size_t> RefreshRecovery(const void* owner, std::span<u8> mem1,
                                           std::span<u8> mem2)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (t.recovery.empty() || t.owner != owner || mem1.size() != t.areas[0].size ||
      mem2.size() != (t.areas.size() == 2 ? t.areas[1].size : 0))
    return std::nullopt;

  std::size_t copied = 0;
  for (std::size_t bank = 0; bank < t.areas.size(); ++bank)
  {
    const Area& area = t.areas[bank];
    u8* const dst = bank == 0 ? mem1.data() : mem2.data();
    std::size_t page = t.area_first_page[bank];
    for (std::size_t offset = 0; offset < area.size; offset += t.page_size, ++page)
    {
      auto& entry = t.recovery[page];
      if (!entry.dirty)
        continue;
      // Open pages can change again without faulting. Leave non-Region pages open:
      // re-protecting identical scratch buffers causes a burst of faults on the next frame.
      entry.dirty = t.open_in[page] != 0;
      if (std::memcmp(dst + offset, area.alias + offset, t.page_size) != 0)
      {
        std::memcpy(dst + offset, area.alias + offset, t.page_size);
        copied += t.page_size;
      }
    }
  }
  return copied;
}

void Disarm(const void* owner)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.owner || t.owner != owner)
    return;
  UnprotectAll(t);
  ResetLocked(t);
  NOTICE_LOG_FMT(ROLLBACK, "Rollback: copy-on-write snapshots off");
}

bool IsArmedFor(const void* owner)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  return t.owner && t.owner == owner;
}

void FailNextReprotectForTest()
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (t.log)
    t.fail_reprotect_for_test = true;
}

u64 Snapshot()
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.log)
    return 0;
  t.log->Reserve(t.open_pages.size() + RESERVE_PAGES);
  // The newest log is complete only once the shadowed pages' changes are in it.
  FinalizeShadows(t);
  if (!SettleOpenPages(t, true))
    return 0;
  const u64 id = t.log->Open();
  CopyHotPages(t);
  return id;
}

bool Has(u64 id)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  return t.log && t.log->Has(id);
}

bool Restore(u64 id, const ChangedBlock& changed, const std::function<void()>& alongside,
             const RestoreMask& mask)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.log || !t.log->Has(id))
  {
    if (alongside)
      alongside();
    return false;
  }
  // Writes go through the private mapping, so protection does not matter here.
  const std::size_t granule = std::min(UndoLog::GRANULE, t.page_size);
  // Puts the granule at `live` back to `want` (only `mask`'s bytes when set), reporting it first.
  const auto put_back = [&](u32 physical, u8* live, const u8* want) {
    const u64 bits = mask && granule == 64 ? mask(physical) : ~u64{0};
    if (bits == ~u64{0})
    {
      if (std::memcmp(live, want, granule) != 0)
      {
        changed(physical, static_cast<u32>(granule), live, want);
        std::memcpy(live, want, granule);
      }
      return;
    }
    if (!bits)
      return;
    // CodeKeepCheck must see the actual post-restore words, including any excluded bytes.
    u8 merged[64];
    for (std::size_t b = 0; b < granule; ++b)
      merged[b] = bits & (u64{1} << b) ? want[b] : live[b];
    if (std::memcmp(live, merged, granule) != 0)
    {
      changed(physical, static_cast<u32>(granule), live, merged);
      for (std::size_t b = 0; b < granule; ++b)
      {
        if (bits & (u64{1} << b))
          live[b] = merged[b];
      }
    }
  };
  // A shadowed page's granules that moved since the newest snapshot are in no log: they differ
  // from the shadow, which holds them as they were then. They are undone straight from the shadow
  // below unless a log names them, without being logged first (the logs about to be rewound would
  // only drop them again).
  DiffShadows(t, alongside);
  for (std::size_t i = 0; i < t.open_pages.size(); ++i)
  {
    const u32 page = t.open_pages[i];
    if (!t.shadow[page])
      continue;
    ++t.counters.pages_diffed;
    if (t.diffs[i].Any())
      t.diff_slot[page] = static_cast<u32>(i + 1);
  }
  // Logged granules take the oldest log's bytes from `id` on; shadows take them too, so each
  // shadow equals live RAM afterwards. A page can come once per log, but with disjoint granules:
  // each granule comes once, from the oldest log holding it, so `changed` reports it once.
  t.log->ForEachPreImage(id, [&](std::size_t page, const u8* pre_image,
                                 const UndoLog::Granules& granules) {
    // Restoring through the private alias can change even a protected page without a fault.
    if (!t.recovery.empty())
      t.recovery[page].dirty = true;
    u8* const live = AliasOf(t, page);
    u8* const shadow = t.shadow[page];
    const u32 physical = PhysicalOf(t, page);
    granules.ForEach([&](std::size_t g) {
      const std::size_t offset = g * granule;
      put_back(physical + static_cast<u32>(offset), live + offset, pre_image + offset);
      // Each shadow equals live RAM afterwards (pre_image itself, unless `mask` kept bytes).
      if (shadow)
        std::memcpy(shadow + offset, live + offset, granule);
    });
    if (const u32 slot = t.diff_slot[page])
      t.diffs[slot - 1].Remove(granules);
  });
  // The rest of the moved granules go back to their shadow bytes.
  for (std::size_t i = 0; i < t.open_pages.size(); ++i)
  {
    const u32 page = t.open_pages[i];
    if (!t.diff_slot[page])
      continue;
    t.diff_slot[page] = 0;
    u8* const live = AliasOf(t, page);
    const u32 physical = PhysicalOf(t, page);
    t.diffs[i].ForEach([&](std::size_t g) {
      const std::size_t offset = g * granule;
      u8* const shadow_bytes = t.shadow[page] + offset;
      put_back(physical + static_cast<u32>(offset), live + offset, shadow_bytes);
      if (mask)
        std::memcpy(shadow_bytes, live + offset, granule);
    });
  }
  t.log->RewindTo(id);
  // `id`'s log is now empty: save the hot pages into it and re-protect the rest.
  if (!SettleOpenPages(t, false))
    return false;
  CopyHotPages(t);
  return true;
}

void Drop(u64 id)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  // The worker still needs it: it drops it when done.
  if (id != 0 && id == t.job_id)
  {
    t.job_drop_pending = true;
    return;
  }
  if (t.log)
    t.log->Drop(id);
}

std::optional<u64> Checksum(u64 id, std::vector<u16>* blocks)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.log || !t.log->Has(id))
    return std::nullopt;
  std::vector<const u8*> pages;
  std::vector<u8> scratch;
  PagesAt(t, id, 0, t.log->PageCount(), &pages, &scratch);

  // Must hash the same bytes in the same order as Rollback::RamChecksum over MEM1 and MEM2.
  XXH3_state_t* const state = XXH3_createState();
  XXH3_64bits_reset(state);
  if (blocks)
  {
    // Page by page, so each block's hash is taken while its pages are in cache. A block is
    // RAM_BLOCK_SIZE of the area, whatever the host page size, so both machines' maps line up.
    blocks->clear();
    XXH3_state_t* const block_state = XXH3_createState();
    const std::size_t pages_per_block = std::max<std::size_t>(1, RAM_BLOCK_SIZE / t.page_size);
    for (std::size_t a = 0; a < t.areas.size(); ++a)
    {
      const std::size_t first = t.area_first_page[a];
      const std::size_t count = t.areas[a].size / t.page_size;
      for (std::size_t i = 0; i < count; ++i)
      {
        const u8* const data = pages[first + i];
        if (i % pages_per_block == 0)
          XXH3_64bits_reset(block_state);
        XXH3_64bits_update(state, data, t.page_size);
        XXH3_64bits_update(block_state, data, t.page_size);
        if (i % pages_per_block == pages_per_block - 1 || i == count - 1)
          blocks->push_back(static_cast<u16>(XXH3_64bits_digest(block_state)));
      }
    }
    XXH3_freeState(block_state);
    const u64 hash = XXH3_64bits_digest(state);
    XXH3_freeState(state);
    return hash;
  }
  for (std::size_t a = 0; a < t.areas.size(); ++a)
  {
    const std::size_t first = t.area_first_page[a];
    const std::size_t count = t.areas[a].size / t.page_size;
    std::size_t run = 0;  // live pages not yet hashed
    for (std::size_t i = 0; i <= count; ++i)
    {
      const u8* const live = i < count ? t.areas[a].alias + i * t.page_size : nullptr;
      const u8* const data = i < count ? pages[first + i] : nullptr;
      if (i < count && data == live)
      {
        ++run;
        continue;
      }
      if (run > 0)
      {
        XXH3_64bits_update(state, t.areas[a].alias + (i - run) * t.page_size, run * t.page_size);
        run = 0;
      }
      if (data)
        XXH3_64bits_update(state, data, t.page_size);
    }
  }
  const u64 hash = XXH3_64bits_digest(state);
  XXH3_freeState(state);
  return hash;
}

namespace
{
// One batch of the worker checksum: pages [*page, end) of area *area, as they were at snapshot
// `id`, into both hashes in Checksum's order. Under the lock: no write, restore or drop lands
// mid-batch, and a page without a pre-image in a log at or after `id` is read-only everywhere
// (its live bytes are its bytes at `id`) or shadowed (its shadow's are). False if `id` is gone.
bool HashBatch(Tracker& t, u64 id, std::size_t* area, std::size_t* page, XXH3_state_t* state,
               XXH3_state_t* block_state, std::vector<u16>* blocks, bool* finished)
{
  if (!t.log || !t.log->Has(id))
    return false;
  if (*area >= t.areas.size())
  {
    *finished = true;
    return true;
  }
  const std::size_t batch = t.test_batch_pages > 0 ?
                                t.test_batch_pages :
                                std::max<std::size_t>(1, CHECKSUM_BATCH_BYTES / t.page_size);
  const std::size_t first = t.area_first_page[*area];
  const std::size_t count = t.areas[*area].size / t.page_size;
  const std::size_t begin = *page;
  const std::size_t end = std::min(count, begin + batch);
  std::vector<const u8*> pages;
  std::vector<u8> scratch;
  PagesAt(t, id, first + begin, first + end, &pages, &scratch);
  const std::size_t pages_per_block = std::max<std::size_t>(1, RAM_BLOCK_SIZE / t.page_size);
  for (std::size_t i = begin; i < end; ++i)
  {
    const u8* const data = pages[i - begin];
    if (i % pages_per_block == 0)
      XXH3_64bits_reset(block_state);
    XXH3_64bits_update(state, data, t.page_size);
    XXH3_64bits_update(block_state, data, t.page_size);
    if (i % pages_per_block == pages_per_block - 1 || i == count - 1)
      blocks->push_back(static_cast<u16>(XXH3_64bits_digest(block_state)));
  }
  *page = end;
  if (end == count)
  {
    ++*area;
    *page = 0;
  }
  return true;
}

void ChecksumWorker(u64 id)
{
  Tracker& t = T();
  XXH3_state_t* const state = XXH3_createState();
  XXH3_state_t* const block_state = XXH3_createState();
  XXH3_64bits_reset(state);
  std::vector<u16> blocks;
  std::size_t area = 0;
  std::size_t page = 0;
  bool ok = true;
  bool finished = false;
  std::function<void()> between;
  while (ok && !finished)
  {
    {
      t.lock.LockBehindOthers();
      std::lock_guard lock(t.lock, std::adopt_lock);
      ok = HashBatch(t, id, &area, &page, state, block_state, &blocks, &finished);
      between = t.test_between_batches;
    }
    if (between && ok && !finished)
      between();
  }
  const u64 hash = XXH3_64bits_digest(state);
  XXH3_freeState(block_state);
  XXH3_freeState(state);

  t.lock.LockBehindOthers();
  std::lock_guard lock(t.lock, std::adopt_lock);
  if (t.job_drop_pending && t.log && t.log->Has(id))
    t.log->Drop(id);
  t.job_id = 0;
  t.job_drop_pending = false;
  t.done_id = id;
  t.done_ok = ok;
  t.done.hash = ok ? hash : 0;
  t.done.blocks = ok ? std::move(blocks) : std::vector<u16>{};
}
}  // namespace

bool CopyRam(u64 id, std::vector<u8>* mem1, std::vector<u8>* mem2)
{
  Tracker& t = T();
  std::vector<const u8*> pages;
  std::vector<u8> scratch;
  size_t area = 0;
  for (auto* out : {mem1, mem2})
  {
    size_t bytes;
    {
      std::lock_guard lock(t.lock);
      if (!t.log || !t.log->Has(id) || t.areas.size() != 2)
        return false;
      bytes = t.areas[area].size;
    }
    out->resize(bytes);
    size_t offset = 0;
    while (offset < bytes)
    {
      t.lock.LockBehindOthers();
      std::lock_guard lock(t.lock, std::adopt_lock);
      if (!t.log || !t.log->Has(id))
        return false;
      const size_t first = t.area_first_page[area] + offset / t.page_size;
      const size_t count = std::min(bytes - offset, CHECKSUM_BATCH_BYTES) / t.page_size;
      if (!count)
        return false;
      PagesAt(t, id, first, first + count, &pages, &scratch);
      for (const u8* page : pages)
      {
        std::memcpy(out->data() + offset, page, t.page_size);
        offset += t.page_size;
      }
    }
    ++area;
  }
  return true;
}

bool StartChecksum(u64 id)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (id == 0 || t.job_id != 0 || !t.log || !t.log->Has(id))
    return false;
  t.job_id = id;
  t.job_drop_pending = false;
  if (t.done_id == id)
    t.done_id = 0;
  // Detached: it touches only the tracker, which is never destroyed, and stops at its next batch
  // once `id` is gone. Non-MSVC builds have -fno-exceptions, so a failed thread start aborts, as
  // it does for Dolphin's other threads.
  std::thread(ChecksumWorker, id).detach();
  return true;
}

ChecksumProgress TakeChecksum(u64 id, ChecksumResult* result)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (id != 0 && t.job_id == id)
    return ChecksumProgress::Running;
  if (id == 0 || t.done_id != id)
    return ChecksumProgress::None;
  t.done_id = 0;
  if (!t.done_ok)
    return ChecksumProgress::Abandoned;
  *result = std::move(t.done);
  t.done = {};
  return ChecksumProgress::Done;
}

void SetGranuleSavesForTest(bool on)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.owner)
    GRANULE_SAVES = on;
}

void SetParallelDiffPagesForTest(std::size_t pages)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  s_min_parallel_pages = pages == 0 ? 128 : pages;
}

void SetChecksumBatchForTest(std::size_t pages, std::function<void()> between_batches)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  t.test_batch_pages = pages;
  t.test_between_batches = std::move(between_batches);
}

bool HandleFault(uintptr_t address)
{
  if (!s_armed.load(std::memory_order_acquire))
    return false;
  const auto fault_start = std::chrono::steady_clock::now();
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  // Tracking stopped while we waited for the lock and every page is writable again, so retry the
  // write. A fault that wasn't ours will come back and find tracking off.
  if (!t.log)
    return true;
  u8* const at = reinterpret_cast<u8*>(address);
  for (std::size_t v = 0; v < t.views.size(); ++v)
  {
    const ViewInfo& view = t.views[v];
    if (at < view.base || at >= view.end)
      continue;
    const std::size_t offset = static_cast<std::size_t>(at - view.base);
    const std::size_t index = offset / t.page_size;
    const std::size_t in_page = offset % t.page_size;
    const std::size_t last = static_cast<std::size_t>(view.end - view.base) / t.page_size - 1;
    // A store straddling two pages may report an address in either one (arm64 allows that), so if
    // this page is already writable, try a protected neighbour within one access.
    if (OpenPage(t, v, view.first_page + index) ||
        (in_page >= t.page_size - MAX_ACCESS && index < last &&
         OpenPage(t, v, view.first_page + index + 1)) ||
        (in_page < MAX_ACCESS && index > 0 && OpenPage(t, v, view.first_page + index - 1)))
    {
      ++t.counters.faults;
      t.counters.fault_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                  std::chrono::steady_clock::now() - fault_start)
                                                  .count());
      return true;
    }
    // Already writable with no protected neighbour: another thread opened it while we waited, so
    // retry. Not near the view's ends, though, where the fault may be fastmem's.
    return (t.open_in[view.first_page + index] & view.bit) &&
           offset >= MAX_ACCESS &&
           offset + MAX_ACCESS <= static_cast<std::size_t>(view.end - view.base);
  }
  return false;
}

namespace
{
// True if every page of the write is already writable. Only the CPU thread closes pages or changes
// the views, so it can ask without the lock, which the worker checksum holds for a batch at a time.
// Compiled game code writes open pages without the lock too.
bool AlreadyOpen(Tracker& t, const u8* start, std::size_t size)
{
  const u8* const end = start + size;
  const auto& views = t.write_index.empty() ? t.views : t.write_index;
  auto it = views.begin();
  if (!t.write_index.empty())
  {
    // First range ending strictly after start. A write wholly in a gap needs
    // neither the tracker lock nor a second scan. A write crossing into a
    // protected range must still go through PrepareHostWrite's locked path.
    it = std::ranges::upper_bound(views, start, std::less<>{}, &ViewInfo::end);
    if (it == views.end() || !std::less<>{}(it->base, end))
      return true;
    if (std::less<>{}(start, it->base))
      return false;
  }
  for (; it != views.end(); ++it)
  {
    const ViewInfo& view = *it;
    if (start < view.base || start >= view.end)
      continue;
    if (end > view.end)
      return false;  // The write may reach another tracked run.
    const std::size_t first = static_cast<std::size_t>(start - view.base) / t.page_size;
    const std::size_t last = static_cast<std::size_t>(end - 1 - view.base) / t.page_size;
    for (std::size_t page = first; page <= last; ++page)
    {
      const u64 open =
          std::atomic_ref(t.open_in[view.first_page + page]).load(std::memory_order_acquire);
      if (!(open & view.bit))
        return false;
    }
    return true;
  }
  return false;
}
}  // namespace

void PrepareHostWrite(const void* ptr, std::size_t size)
{
  if (!s_armed.load(std::memory_order_acquire) || size == 0)
    return;
  Tracker& t = T();
  if (Core::IsCPUThread() && AlreadyOpen(t, static_cast<const u8*>(ptr), size))
    return;
  std::lock_guard lock(t.lock);
  if (!t.log)
    return;
  const u8* const start = static_cast<const u8*>(ptr);
  for (std::size_t v = 0; v < t.views.size(); ++v)
  {
    const ViewInfo& view = t.views[v];
    if (start + size <= view.base || start >= view.end)
      continue;
    const u8* const end = std::min<const u8*>(start + size, view.end);
    const auto* begin = std::max<const u8*>(start, view.base);
    const std::size_t first = static_cast<std::size_t>(begin - view.base) / t.page_size;
    const std::size_t last = static_cast<std::size_t>(end - 1 - view.base) / t.page_size;
    for (std::size_t page = first; page <= last; ++page)
      OpenPage(t, v, view.first_page + page);
  }
}

void OnMappingsChanged(Core::System& system)
{
  if (!s_armed.load(std::memory_order_acquire))
    return;
  std::vector<View> views;
  for (const auto& view : system.GetMemory().GetGuestRamViews())
    views.push_back(View{view.base, view.physical_address, view.size, view.writeable});
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.log)
    return;
  std::vector<ViewInfo> rebuilt;
  const bool built = BuildViews(t, views, &rebuilt);
  ++t.counters.remaps;
  // UpdateDBATMappings recreates writable views even when the layout is identical.
  // Reapply protection on every notification. Logged pages just fault again to reopen.
  t.views = std::move(rebuilt);
  IndexHostWrites(t);
  // Protected pages are tracked by faults again, so the shadows hand their changes to the log.
  FinalizeShadows(t);
  DropShadows(t);
  if (!built || !ProtectAll(t))
  {
    // Untracked writes could follow, so no snapshot can be trusted.
    ERROR_LOG_FMT(ROLLBACK, "Rollback: guest RAM mappings changed beyond what copy-on-write "
                            "snapshots track; every snapshot is dropped");
    for (const View& view : views)
    {
      if (view.writeable && view.base)
        Protect(view.base, view.size, true);
    }
    ResetLocked(t);
  }
}

void StopTracking()
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  UnprotectAll(t);
  ResetLocked(t);
}

Counters GetCounters()
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  return t.counters;
}
}  // namespace Rollback::Cow
