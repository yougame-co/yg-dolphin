// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Rollback/Cow.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

#include <xxh3.h>

#if defined(_M_X86_64)
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#elif defined(_M_ARM_64)
#include <arm_neon.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#endif

#ifdef _WIN32
#include <malloc.h>
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <sched.h>
#endif

#include "Common/AtomicRef.h"
#include "Common/CPUDetect.h"
#include "Common/Logging/Log.h"
#include "Core/Core.h"
#include "Core/HW/Memmap.h"
#include "Core/MemTools.h"
#include "Core/Rollback/Granules.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

namespace Rollback::Cow
{
namespace
{
constexpr u32 MEM2_PHYSICAL = 0x10000000u;
constexpr std::size_t MAX_VIEWS = 64;
constexpr std::size_t MAX_PARTS = 9;  // 1 caller + up to 8 helper threads
constexpr std::size_t GRANULE = Granules::SIZE;
static_assert(GRANULE == 64, "SIMD granule kernels assume 64-byte granules");
// The widest single host store (AVX-512, arm64 DC ZVA).
constexpr std::size_t MAX_ACCESS = 64;
// Spare page buffers kept ready at each snapshot so a fault rarely allocates.
constexpr std::size_t RESERVE_PAGES = 512;
// Tests lower it, so a fault has to allocate.
std::size_t s_reserve_pages = RESERVE_PAGES;
// A worker checksum holds the lock for this much RAM at a time: a fault on the CPU thread waits
// at most one batch's hashing (a few tens of microseconds), not the whole of RAM's.
constexpr std::size_t CHECKSUM_BATCH_BYTES = 128 * 1024;

// A snapshot dropped into an older one stays a log of its own under it. Past this many, they are
// folded into one, so a snapshot kept while newer ones come and go can't collect them without end.
constexpr std::size_t MAX_MERGED_LOGS = 16;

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

// Granule saves. A hot page keeps a 64-byte aligned shadow copy of what it held at the newest
// snapshot. Each snapshot compares the page with its shadow in one pass, which logs only the
// granules (Granules::SIZE bytes) that changed and brings the shadow up to date, so a page where
// one word moved costs 64 bytes, not the page. YG_COW_GRANULES=0 turns them off: whole-page copies.
bool GRANULE_SAVES = [] {
  const char* value = std::getenv("YG_COW_GRANULES");
  return !(value && value[0] == '0');
}();

// CPUs this process may run on: its affinity mask where the OS has one, else all of them.
int UsableCpus()
{
  int count = static_cast<int>(std::thread::hardware_concurrency());
#if defined(_WIN32)
  DWORD_PTR process_mask = 0;
  DWORD_PTR system_mask = 0;
  if (GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask) && process_mask)
    count = std::popcount(static_cast<u64>(process_mask));
#elif defined(__linux__)
  cpu_set_t set;
  CPU_ZERO(&set);
  if (sched_getaffinity(0, sizeof(set), &set) == 0)
    count = CPU_COUNT(&set);
#endif
  return count;
}

// Parallel shadow passes (YG_COW_DIFF_THREADS=<n>, 0-8): a pass over the hot pages is split between
// the caller and n helper threads. Each part logs into its own slice, and the slices are in page
// order, so the log is the same as with one thread. The default is one helper when the process may
// use a hardware thread beyond the CPU, GPU and audio threads: more helpers cost CPU without
// helping (a test system, 60 ms, delay 1: one helper 107.5% vs three 118.5%, slow frames 0.75 vs 1.75 a
// minute; none had the same CPU but 6 slow frames a minute). YG_COW_DIFF_THREADS=0 turns it off.
const int DIFF_THREADS = [] {
  const char* value = std::getenv("YG_COW_DIFF_THREADS");
  if (value && *value)
    return std::clamp(std::atoi(value), 0, 8);
  return std::clamp(UsableCpus() - 3, 0, 1);
}();
// Below this many hot pages the hand-off costs more than it saves. Tests lower it.
std::size_t s_min_parallel_pages = 128;

// ---- Portable aligned allocation & CPU SIMD detection ----

// Tests: how many more allocations succeed (-1: no limit).
std::atomic<int> s_allocations_left_for_test{-1};

// Null if there is no memory left.
u8* AlignedAlloc64(std::size_t bytes)
{
  int left = s_allocations_left_for_test.load(std::memory_order_relaxed);
  while (left > 0 && !s_allocations_left_for_test.compare_exchange_weak(left, left - 1,
                                                                        std::memory_order_relaxed))
  {
  }
  if (left == 0)
    return nullptr;
  const std::size_t padded = (bytes + 63) & ~std::size_t{63};
#ifdef _WIN32
  return static_cast<u8*>(_aligned_malloc(padded, 64));
#else
  return static_cast<u8*>(std::aligned_alloc(64, padded));
#endif
}

void AlignedFree64(u8* ptr)
{
#ifdef _WIN32
  _aligned_free(ptr);
#else
  std::free(ptr);
#endif
}

struct AlignedDeleter
{
  void operator()(u8* p) const { AlignedFree64(p); }
};
using AlignedPtr = std::unique_ptr<u8, AlignedDeleter>;

inline void CpuPause()
{
#if defined(_M_X86_64)
  _mm_pause();
#elif defined(_M_ARM_64) && defined(_MSC_VER)
  __yield();
#elif defined(_M_ARM_64)
  asm volatile("yield" ::: "memory");
#endif
}

#if defined(_M_X86_64)
bool HasAVX2()
{
  return cpu_info.bAVX2;
}
#endif

// ---- Low-latency atomic thread pool (brief spin, then C++20 atomic::wait) ----

// How many CpuPause() calls an idle helper makes before it sleeps in atomic::wait. A pause takes
// about 10 to 150 cycles depending on the core, so this is a few to roughly a hundred
// microseconds: long enough to catch the next job of the same save or load (a save's diff right
// after a load's sync) without a kernel wake-up, short enough that a helper between frames
// sleeps and costs nothing.
constexpr int SPINS_BEFORE_WAIT = 1500;

// Tests: called by a helper that has woken for a job, before it looks for a part to do.
std::atomic<void (*)()> s_helper_hook_for_test{nullptr};

// Runs a job in parts. Every part but the caller's own is claimed by whoever gets to it first, so a
// helper that is slow to wake (every core busy) costs nothing: the caller does its parts and
// returns, and the helper then finds nothing left. The caller only ever waits for a part a helper
// is already working on.
class DiffPool
{
public:
  explicit DiffPool(int helpers) : m_helpers(helpers)
  {
    m_threads.reserve(static_cast<std::size_t>(helpers));
    for (int i = 0; i < helpers; ++i)
      m_threads.emplace_back([this] { Run(); });
  }
  int Parts() const { return m_helpers + 1; }
  void RunParts(const std::function<void(int)>& job)
  {
    if (m_helpers == 0)
    {
      job(0);
      return;
    }
    m_job = &job;
    m_pending.store(m_helpers, std::memory_order_relaxed);
    const u64 generation = Generation(m_ticket.load(std::memory_order_relaxed)) + 1;
    m_ticket.store((generation << PART_BITS) | 1, std::memory_order_release);
    m_ticket.notify_all();
    job(0);
    while (const int part = Claim(generation))
    {
      job(part);
      m_pending.fetch_sub(1, std::memory_order_relaxed);
    }
    // What is left is being worked on, and usually ends within a pause or two. A helper that lost
    // its CPU halfway may take longer: then sleep, so it can have this one.
    int spins = 0;
    for (int left; (left = m_pending.load(std::memory_order_acquire)) != 0;)
    {
      if (++spins < SPINS_BEFORE_WAIT)
        CpuPause();
      else
        m_pending.wait(left, std::memory_order_acquire);
    }
    m_job = nullptr;
  }

private:
  // m_ticket: the job's number, and in the low bits the next part nobody has claimed.
  static constexpr int PART_BITS = 8;
  static u64 Generation(u64 ticket) { return ticket >> PART_BITS; }

  // A part of job `generation` that is now the calling thread's to do, or 0: all are claimed, or
  // that job is over. A claimed part keeps its job alive (RunParts waits for it), so m_job may be
  // read only after a claim.
  int Claim(u64 generation)
  {
    u64 ticket = m_ticket.load(std::memory_order_acquire);
    for (;;)
    {
      const int part = static_cast<int>(ticket & ((u64{1} << PART_BITS) - 1));
      if (Generation(ticket) != generation || part > m_helpers)
        return 0;
      if (m_ticket.compare_exchange_weak(ticket, ticket + 1, std::memory_order_acq_rel,
                                         std::memory_order_acquire))
      {
        return part;
      }
    }
  }

  void Run()
  {
    u64 seen = 0;
    for (;;)
    {
      int spins = 0;
      u64 ticket;
      while (Generation(ticket = m_ticket.load(std::memory_order_acquire)) == seen)
      {
        if (++spins < SPINS_BEFORE_WAIT)
          CpuPause();
        else
          m_ticket.wait(ticket, std::memory_order_acquire);
      }
      seen = Generation(ticket);
      if (void (*const hook)() = s_helper_hook_for_test.load(std::memory_order_acquire))
        hook();
      while (const int part = Claim(seen))
      {
        (*m_job)(part);
        if (m_pending.fetch_sub(1, std::memory_order_release) == 1)
          m_pending.notify_one();
      }
    }
  }

  int m_helpers = 0;
  std::atomic<u64> m_ticket{0};
  std::atomic<int> m_pending{0};
  const std::function<void(int)>* m_job = nullptr;
  std::vector<std::thread> m_threads;
};

// Never destroyed, like the tracker: its threads wait for work until the process ends.
DiffPool& Pool()
{
  static DiffPool* const pool = new DiffPool(DIFF_THREADS);
  return *pool;
}

// ---- Compact recycled delta arenas ----

struct RawArena
{
  u8* buf = nullptr;
  std::size_t size = 0;
  std::size_t cap = 0;

  RawArena() = default;
  RawArena(const RawArena&) = delete;
  RawArena& operator=(const RawArena&) = delete;
  RawArena(RawArena&& o) noexcept : buf(o.buf), size(o.size), cap(o.cap)
  {
    o.buf = nullptr;
    o.size = 0;
    o.cap = 0;
  }
  RawArena& operator=(RawArena&& o) noexcept
  {
    if (this != &o)
    {
      AlignedFree64(buf);
      buf = o.buf;
      size = o.size;
      cap = o.cap;
      o.buf = nullptr;
      o.size = 0;
      o.cap = 0;
    }
    return *this;
  }
  ~RawArena() { AlignedFree64(buf); }

  // False if there is no memory left: the buffer is as it was.
  bool Reserve(std::size_t needed)
  {
    if (needed <= cap)
      return true;
    std::size_t new_cap = std::max(cap * 2, needed);
    new_cap = (new_cap + 4095) & ~std::size_t{4095};
    u8* next = AlignedAlloc64(new_cap);
    if (!next)
      return false;
    if (buf && size > 0)
      std::memcpy(next, buf, size);
    AlignedFree64(buf);
    buf = next;
    cap = new_cap;
    return true;
  }

  // Room for `extra` more bytes, or null if there is no memory left.
  u8* EnsureTail(std::size_t extra) { return Reserve(size + extra) ? buf + size : nullptr; }

  void Clear() { size = 0; }
};

struct DeltaHeader
{
  u32 page;
  u32 offset;
  Granules mask;
};

struct PartSlice
{
  std::vector<DeltaHeader> headers;
  RawArena payload;

  void Reset()
  {
    headers.clear();
    payload.Clear();
  }
};

struct FaultEntry
{
  u32 page;
  // page_size bytes from Tracker::fault_free. Each snapshot refills that list, so a fault rarely
  // allocates; it still does when more pages than RESERVE_PAGES fault before the next snapshot.
  u8* data;
};

// One snapshot's undo log. Recycled across snapshots via Tracker::free_logs (zero per-frame heap
// allocations). Non-oldest drops attach the newer SnapLog onto `merged_after` in O(1), so reverse
// chronological application always leaves the oldest pre-image in place.
struct SnapLog
{
  u64 id = 0;
  std::vector<FaultEntry> fault_entries;
  std::array<PartSlice, MAX_PARTS> parts;
  u32 active_parts = 0;
  std::vector<std::unique_ptr<SnapLog>> merged_after;
  // Set while this is the newest snapshot's log and the newest snapshot dropped into it (the last
  // of merged_after) still takes new entries (OpenLog).
  bool tail_open = false;

  void Reset(u64 new_id)
  {
    id = new_id;
    fault_entries.clear();
    for (u32 i = 0; i < active_parts; ++i)
      parts[i].Reset();
    active_parts = 0;
    merged_after.clear();
    tail_open = false;
  }
};

struct ViewInfo
{
  u8* base;
  u8* end;
  std::size_t first_page;
  u64 bit;  // Disjoint runs clipped from the same host mapping share one open_in bit.
};

// A hot page with a shadow. Kept sorted by `page`, so passes over them read RAM in order.
struct HotPage
{
  u8* live;
  u8* shadow;
  u32 page;
  u32 physical;
  u8 heat;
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
  std::size_t page_count = 0;
  std::size_t granules_per_page = 0;
  std::vector<Area> areas;
  std::vector<std::size_t> area_first_page;  // global index of each area's first page
  std::vector<ViewInfo> views;               // writeable views only
  // Optional CPU lookup for sparse tracking. Preserve the mapping order used for
  // faults and protection, and use the original scan for small or overlapping maps.
  std::vector<ViewInfo> write_index;

  // The undo logs, oldest snapshot first, with recycled logs and page buffers.
  std::deque<std::unique_ptr<SnapLog>> logs;
  std::vector<std::unique_ptr<SnapLog>> free_logs;
  std::vector<AlignedPtr> fault_blocks;
  std::vector<u8*> fault_free;
  // Per page: the newest snapshot whose log holds the whole page, and those bytes.
  std::vector<u64> fault_recorded_in;
  std::vector<const u8*> fault_recorded_ptr;

  // A recovery copy spans both banks. Only Region pages participate in the undo log and
  // per-frame hot set. Other pages can stay open between recovery points.
  struct RecoveryPage
  {
    bool undo = false;
    bool dirty = false;
  };
  std::vector<RecoveryPage> recovery;
  bool fail_reprotect_for_test = false;
  // Set when a page's bytes could not be saved for lack of memory. RAM is then writable everywhere
  // and no snapshot can be used (LoseSnapshots); the CPU thread resets the rest (Tracking).
  bool out_of_memory = false;

  // Per page: view.bit set when the page is writable in that mapping.
  std::vector<u64> open_in;
  // The writable pages participating in the undo log: those with a shadow (sorted by `page`), and
  // those without one yet (with granule saves, the ones opened since the newest snapshot).
  std::vector<HotPage> hot_pages;
  std::vector<u32> open_unshadowed;
  // Per page without a shadow: remaining heat (a hot page's is in its HotPage), and whether a
  // fault (not a snapshot copy) saved it since the newest snapshot.
  std::vector<u8> heat;
  std::vector<u8> fault_recorded;
  // Per page, its shadow (null when it has none). A shadowed page is open; with the newest log's
  // granules for it, its shadow gives what it held at the newest snapshot.
  std::vector<u8*> shadow;
  std::vector<AlignedPtr> shadow_blocks;
  std::vector<u8*> shadow_free;

  // Reused between snapshots and restores.
  std::vector<u32> cold_scratch;
  // During a restore: the pages it handles granule by granule, each with the bytes it held at the
  // target. report_slot is a page's index there, valid while its report_mark is report_gen.
  std::vector<u32> report_mark;
  u32 report_gen = 0;
  std::vector<u32> report_pages;
  std::vector<u32> report_slot;
  std::vector<u8> report_targets;
  std::vector<u8> dirty_scratch;
  // During a fold: the granules seen so far per page, and the pages with any.
  std::vector<Granules> fold_cover;
  std::vector<u32> fold_pages;
  // During a fold: the whole copies it takes no bytes of, or only granules.
  std::vector<FaultEntry> fold_gone;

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
  // Fast 2-area path (MEM1 + MEM2), with generic fallback for tests/extra areas.
  if (t.areas.size() == 2)
  {
    const std::size_t a = page >= t.area_first_page[1] ? 1 : 0;
    return t.areas[a].alias + (page - t.area_first_page[a]) * t.page_size;
  }
  const std::size_t area = static_cast<std::size_t>(
      std::upper_bound(t.area_first_page.begin(), t.area_first_page.end(), page) -
      t.area_first_page.begin() - 1);
  return t.areas[area].alias + (page - t.area_first_page[area]) * t.page_size;
}

u32 PhysicalOf(const Tracker& t, std::size_t page)
{
  if (t.areas.size() == 2)
  {
    const std::size_t a = page >= t.area_first_page[1] ? 1 : 0;
    return t.areas[a].physical_address +
           static_cast<u32>((page - t.area_first_page[a]) * t.page_size);
  }
  const std::size_t area = static_cast<std::size_t>(
      std::upper_bound(t.area_first_page.begin(), t.area_first_page.end(), page) -
      t.area_first_page.begin() - 1);
  return t.areas[area].physical_address +
         static_cast<u32>((page - t.area_first_page[area]) * t.page_size);
}

// ---- SIMD 64-byte granule & 4 KB sub-page kernels ----

inline bool GranuleDiffers64(const u8* a, const u8* b)
{
#if defined(_M_X86_64)
  const __m128i d0 =
      _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a)),
                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(b)));
  const __m128i d1 =
      _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + 16)),
                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + 16)));
  const __m128i d2 =
      _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + 32)),
                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + 32)));
  const __m128i d3 =
      _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + 48)),
                    _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + 48)));
  const __m128i any = _mm_or_si128(_mm_or_si128(d0, d1), _mm_or_si128(d2, d3));
  return _mm_movemask_epi8(_mm_cmpeq_epi8(any, _mm_setzero_si128())) != 0xFFFF;
#elif defined(_M_ARM_64)
  const uint8x16_t d0 = veorq_u8(vld1q_u8(a), vld1q_u8(b));
  const uint8x16_t d1 = veorq_u8(vld1q_u8(a + 16), vld1q_u8(b + 16));
  const uint8x16_t d2 = veorq_u8(vld1q_u8(a + 32), vld1q_u8(b + 32));
  const uint8x16_t d3 = veorq_u8(vld1q_u8(a + 48), vld1q_u8(b + 48));
  const uint8x16_t any = vorrq_u8(vorrq_u8(d0, d1), vorrq_u8(d2, d3));
  return vmaxvq_u32(vreinterpretq_u32_u8(any)) != 0;
#else
  return std::memcmp(a, b, 64) != 0;
#endif
}

#if defined(_M_X86_64)
#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("avx2")))
#endif
u64 FusedDiffBlock4K_AVX2(const u8* __restrict live, u8* __restrict shadow, u8* __restrict out,
                          std::size_t* out_bytes)
{
  u64 mask = 0;
  std::size_t written = 0;
  for (std::size_t g = 0; g < 64; g += 4)
  {
    const std::size_t base = g * 64;
    __m256i acc = _mm256_xor_si256(
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(live + base)),
        _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + base)));
    for (std::size_t k = 32; k < 256; k += 32)
    {
      acc = _mm256_or_si256(
          acc, _mm256_xor_si256(
                   _mm256_loadu_si256(reinterpret_cast<const __m256i*>(live + base + k)),
                   _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + base + k))));
    }
    if (_mm256_testz_si256(acc, acc)) [[likely]]
      continue;
    for (std::size_t j = 0; j < 4; ++j)
    {
      const std::size_t off = base + j * 64;
      const __m256i l0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(live + off));
      const __m256i s0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + off));
      const __m256i l1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(live + off + 32));
      const __m256i s1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + off + 32));
      const __m256i diff = _mm256_or_si256(_mm256_xor_si256(l0, s0), _mm256_xor_si256(l1, s1));
      if (!_mm256_testz_si256(diff, diff))
      {
        mask |= u64{1} << (g + j);
        _mm256_store_si256(reinterpret_cast<__m256i*>(out + written), s0);
        _mm256_store_si256(reinterpret_cast<__m256i*>(out + written + 32), s1);
        _mm256_store_si256(reinterpret_cast<__m256i*>(shadow + off), l0);
        _mm256_store_si256(reinterpret_cast<__m256i*>(shadow + off + 32), l1);
        written += 64;
      }
    }
  }
  *out_bytes = written;
  return mask;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("avx2")))
#endif
void SyncBlock4K_AVX2(u8* __restrict live, const u8* __restrict shadow)
{
  for (std::size_t base = 0; base < 4096; base += 256)
  {
    __m256i acc = _mm256_xor_si256(
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(live + base)),
        _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + base)));
    for (std::size_t k = 32; k < 256; k += 32)
    {
      acc = _mm256_or_si256(
          acc, _mm256_xor_si256(
                   _mm256_loadu_si256(reinterpret_cast<const __m256i*>(live + base + k)),
                   _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + base + k))));
    }
    if (_mm256_testz_si256(acc, acc)) [[likely]]
      continue;
    for (std::size_t j = 0; j < 256; j += 64)
    {
      const std::size_t off = base + j;
      const __m256i l0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(live + off));
      const __m256i s0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + off));
      const __m256i l1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(live + off + 32));
      const __m256i s1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(shadow + off + 32));
      const __m256i diff = _mm256_or_si256(_mm256_xor_si256(l0, s0), _mm256_xor_si256(l1, s1));
      if (!_mm256_testz_si256(diff, diff))
      {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(live + off), s0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(live + off + 32), s1);
      }
    }
  }
}

u64 FusedDiffBlock4K_SSE2(const u8* __restrict live, u8* __restrict shadow, u8* __restrict out,
                          std::size_t* out_bytes)
{
  const __m128i zero = _mm_setzero_si128();
  u64 mask = 0;
  std::size_t written = 0;
  for (std::size_t g = 0; g < 64; g += 4)
  {
    const std::size_t base = g * 64;
    __m128i acc = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(live + base)),
                                _mm_load_si128(reinterpret_cast<const __m128i*>(shadow + base)));
    for (std::size_t k = 16; k < 256; k += 16)
    {
      acc = _mm_or_si128(
          acc, _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(live + base + k)),
                             _mm_load_si128(reinterpret_cast<const __m128i*>(shadow + base + k))));
    }
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(acc, zero)) == 0xFFFF) [[likely]]
      continue;
    for (std::size_t j = 0; j < 4; ++j)
    {
      const std::size_t off = base + j * 64;
      const __m128i l0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(live + off));
      const __m128i s0 = _mm_load_si128(reinterpret_cast<const __m128i*>(shadow + off));
      const __m128i l1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(live + off + 16));
      const __m128i s1 = _mm_load_si128(reinterpret_cast<const __m128i*>(shadow + off + 16));
      const __m128i l2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(live + off + 32));
      const __m128i s2 = _mm_load_si128(reinterpret_cast<const __m128i*>(shadow + off + 32));
      const __m128i l3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(live + off + 48));
      const __m128i s3 = _mm_load_si128(reinterpret_cast<const __m128i*>(shadow + off + 48));
      const __m128i diff = _mm_or_si128(_mm_or_si128(_mm_xor_si128(l0, s0), _mm_xor_si128(l1, s1)),
                                        _mm_or_si128(_mm_xor_si128(l2, s2), _mm_xor_si128(l3, s3)));
      if (_mm_movemask_epi8(_mm_cmpeq_epi8(diff, zero)) != 0xFFFF)
      {
        mask |= u64{1} << (g + j);
        _mm_store_si128(reinterpret_cast<__m128i*>(out + written), s0);
        _mm_store_si128(reinterpret_cast<__m128i*>(out + written + 16), s1);
        _mm_store_si128(reinterpret_cast<__m128i*>(out + written + 32), s2);
        _mm_store_si128(reinterpret_cast<__m128i*>(out + written + 48), s3);
        _mm_store_si128(reinterpret_cast<__m128i*>(shadow + off), l0);
        _mm_store_si128(reinterpret_cast<__m128i*>(shadow + off + 16), l1);
        _mm_store_si128(reinterpret_cast<__m128i*>(shadow + off + 32), l2);
        _mm_store_si128(reinterpret_cast<__m128i*>(shadow + off + 48), l3);
        written += 64;
      }
    }
  }
  *out_bytes = written;
  return mask;
}

void SyncBlock4K_SSE2(u8* __restrict live, const u8* __restrict shadow)
{
  const __m128i zero = _mm_setzero_si128();
  for (std::size_t base = 0; base < 4096; base += 256)
  {
    __m128i acc = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(live + base)),
                                _mm_load_si128(reinterpret_cast<const __m128i*>(shadow + base)));
    for (std::size_t k = 16; k < 256; k += 16)
    {
      acc = _mm_or_si128(
          acc, _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(live + base + k)),
                             _mm_load_si128(reinterpret_cast<const __m128i*>(shadow + base + k))));
    }
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(acc, zero)) == 0xFFFF) [[likely]]
      continue;
    for (std::size_t j = 0; j < 256; j += 64)
    {
      const std::size_t off = base + j;
      if (GranuleDiffers64(live + off, shadow + off))
        std::memcpy(live + off, shadow + off, 64);
    }
  }
}
#elif defined(_M_ARM_64)
u64 FusedDiffBlock4K_NEON(const u8* __restrict live, u8* __restrict shadow, u8* __restrict out,
                          std::size_t* out_bytes)
{
  u64 mask = 0;
  std::size_t written = 0;
  for (std::size_t g = 0; g < 64; g += 4)
  {
    const std::size_t base = g * 64;
    uint8x16_t acc = veorq_u8(vld1q_u8(live + base), vld1q_u8(shadow + base));
    for (std::size_t k = 16; k < 256; k += 16)
      acc = vorrq_u8(acc, veorq_u8(vld1q_u8(live + base + k), vld1q_u8(shadow + base + k)));
    if (vmaxvq_u32(vreinterpretq_u32_u8(acc)) == 0) [[likely]]
      continue;
    for (std::size_t j = 0; j < 4; ++j)
    {
      const std::size_t off = base + j * 64;
      const uint8x16_t l0 = vld1q_u8(live + off);
      const uint8x16_t s0 = vld1q_u8(shadow + off);
      const uint8x16_t l1 = vld1q_u8(live + off + 16);
      const uint8x16_t s1 = vld1q_u8(shadow + off + 16);
      const uint8x16_t l2 = vld1q_u8(live + off + 32);
      const uint8x16_t s2 = vld1q_u8(shadow + off + 32);
      const uint8x16_t l3 = vld1q_u8(live + off + 48);
      const uint8x16_t s3 = vld1q_u8(shadow + off + 48);
      const uint8x16_t diff = vorrq_u8(vorrq_u8(veorq_u8(l0, s0), veorq_u8(l1, s1)),
                                       vorrq_u8(veorq_u8(l2, s2), veorq_u8(l3, s3)));
      if (vmaxvq_u32(vreinterpretq_u32_u8(diff)) != 0)
      {
        mask |= u64{1} << (g + j);
        vst1q_u8(out + written, s0);
        vst1q_u8(out + written + 16, s1);
        vst1q_u8(out + written + 32, s2);
        vst1q_u8(out + written + 48, s3);
        vst1q_u8(shadow + off, l0);
        vst1q_u8(shadow + off + 16, l1);
        vst1q_u8(shadow + off + 32, l2);
        vst1q_u8(shadow + off + 48, l3);
        written += 64;
      }
    }
  }
  *out_bytes = written;
  return mask;
}

void SyncBlock4K_NEON(u8* __restrict live, const u8* __restrict shadow)
{
  for (std::size_t base = 0; base < 4096; base += 256)
  {
    uint8x16_t acc = veorq_u8(vld1q_u8(live + base), vld1q_u8(shadow + base));
    for (std::size_t k = 16; k < 256; k += 16)
      acc = vorrq_u8(acc, veorq_u8(vld1q_u8(live + base + k), vld1q_u8(shadow + base + k)));
    if (vmaxvq_u32(vreinterpretq_u32_u8(acc)) == 0) [[likely]]
      continue;
    for (std::size_t j = 0; j < 256; j += 64)
    {
      const std::size_t off = base + j;
      if (GranuleDiffers64(live + off, shadow + off))
        std::memcpy(live + off, shadow + off, 64);
    }
  }
}
#endif

// Where a hot page's live bytes differ from its shadow: appends the shadow's granules to `out`
// (page_size bytes of room), brings the shadow up to date, and returns which they were.
Granules FusedDiffFullPage(const u8* live, u8* shadow, std::size_t page_size, u8* out,
                           std::size_t* out_bytes)
{
  Granules mask;
  std::size_t total_written = 0;
  const std::size_t blocks = page_size / 4096;
  if (blocks > 0 && page_size % 4096 == 0)
  {
#if defined(_M_X86_64)
    const bool avx2 = HasAVX2();
    for (std::size_t b = 0; b < blocks; ++b)
    {
      std::size_t written = 0;
      const std::size_t off = b * 4096;
      mask.words[b] =
          avx2 ? FusedDiffBlock4K_AVX2(live + off, shadow + off, out + total_written, &written) :
                 FusedDiffBlock4K_SSE2(live + off, shadow + off, out + total_written, &written);
      total_written += written;
    }
#elif defined(_M_ARM_64)
    for (std::size_t b = 0; b < blocks; ++b)
    {
      std::size_t written = 0;
      const std::size_t off = b * 4096;
      mask.words[b] =
          FusedDiffBlock4K_NEON(live + off, shadow + off, out + total_written, &written);
      total_written += written;
    }
#else
    const std::size_t count = page_size / GRANULE;
    for (std::size_t g = 0; g < count; ++g)
    {
      const std::size_t off = g * GRANULE;
      if (std::memcmp(live + off, shadow + off, GRANULE) != 0)
      {
        mask.Add(g);
        std::memcpy(out + total_written, shadow + off, GRANULE);
        std::memcpy(shadow + off, live + off, GRANULE);
        total_written += GRANULE;
      }
    }
#endif
    *out_bytes = total_written;
    return mask;
  }
  const std::size_t step = std::min(GRANULE, page_size);
  const std::size_t count = std::max<std::size_t>(1, page_size / step);
  for (std::size_t g = 0; g < count; ++g)
  {
    const std::size_t off = g * step;
    if (std::memcmp(live + off, shadow + off, step) != 0)
    {
      mask.Add(g);
      std::memcpy(out + total_written, shadow + off, step);
      std::memcpy(shadow + off, live + off, step);
      total_written += step;
    }
  }
  *out_bytes = total_written;
  return mask;
}

// Puts a hot page's live bytes back to its shadow's, writing only the granules that differ.
void SyncShadowToLiveFullPage(u8* live, const u8* shadow, std::size_t page_size)
{
  const std::size_t blocks = page_size / 4096;
  if (blocks > 0 && page_size % 4096 == 0)
  {
#if defined(_M_X86_64)
    const bool avx2 = HasAVX2();
    for (std::size_t b = 0; b < blocks; ++b)
    {
      if (avx2)
        SyncBlock4K_AVX2(live + b * 4096, shadow + b * 4096);
      else
        SyncBlock4K_SSE2(live + b * 4096, shadow + b * 4096);
    }
#elif defined(_M_ARM_64)
    for (std::size_t b = 0; b < blocks; ++b)
      SyncBlock4K_NEON(live + b * 4096, shadow + b * 4096);
#else
    if (std::memcmp(live, shadow, page_size) != 0)
      std::memcpy(live, shadow, page_size);
#endif
    return;
  }
  if (std::memcmp(live, shadow, page_size) != 0)
    std::memcpy(live, shadow, page_size);
}

// ---- Buffer pools & SnapLog helpers ----

// False if there is no memory left for all of them.
bool ReserveFaultBuffers(Tracker& t, std::size_t pages)
{
  constexpr std::size_t BLOCK = 64;
  while (t.fault_free.size() < pages)
  {
    u8* const block = AlignedAlloc64(BLOCK * t.page_size);
    if (!block)
      return false;
    t.fault_blocks.emplace_back(block);
    for (std::size_t i = 0; i < BLOCK; ++i)
      t.fault_free.push_back(block + i * t.page_size);
  }
  return true;
}

// Null, with t.out_of_memory set, if there is no memory left. So is TakeShadow.
u8* TakeFaultBuffer(Tracker& t)
{
  if (t.fault_free.empty() && !ReserveFaultBuffers(t, 1))
  {
    t.out_of_memory = true;
    return nullptr;
  }
  u8* const buf = t.fault_free.back();
  t.fault_free.pop_back();
  return buf;
}

u8* TakeShadow(Tracker& t)
{
  if (t.shadow_free.empty())
  {
    constexpr std::size_t BLOCK = 64;
    u8* const block = AlignedAlloc64(BLOCK * t.page_size);
    if (!block)
    {
      t.out_of_memory = true;
      return nullptr;
    }
    t.shadow_blocks.emplace_back(block);
    for (std::size_t i = 0; i < BLOCK; ++i)
      t.shadow_free.push_back(block + i * t.page_size);
  }
  u8* const buffer = t.shadow_free.back();
  t.shadow_free.pop_back();
  return buffer;
}

void ReleaseFaultEntries(Tracker& t, SnapLog& log)
{
  for (auto& sub : log.merged_after)
    ReleaseFaultEntries(t, *sub);
  for (const FaultEntry& fe : log.fault_entries)
    t.fault_free.push_back(fe.data);
  log.fault_entries.clear();
}

void RecycleLog(Tracker& t, std::unique_ptr<SnapLog> log)
{
  if (!log)
    return;
  for (auto& sub : log->merged_after)
    RecycleLog(t, std::move(sub));
  log->merged_after.clear();
  for (const FaultEntry& fe : log->fault_entries)
    t.fault_free.push_back(fe.data);
  log->Reset(0);
  t.free_logs.push_back(std::move(log));
}

std::unique_ptr<SnapLog> TakeLog(Tracker& t, u64 id)
{
  std::unique_ptr<SnapLog> log;
  if (!t.free_logs.empty())
  {
    log = std::move(t.free_logs.back());
    t.free_logs.pop_back();
  }
  else
  {
    log = std::make_unique<SnapLog>();
    // Room for an eighth of all pages, so a fault rarely has to grow the list.
    log->fault_entries.reserve(std::max<std::size_t>(1024, t.page_count / 8));
    for (auto& part : log->parts)
    {
      part.headers.reserve(256);
      // Only a head start: EnsureTail asks again when there is something to log.
      part.payload.Reserve(64 * 1024);
    }
  }
  log->Reset(id);
  return log;
}

std::deque<std::unique_ptr<SnapLog>>::iterator FindLog(Tracker& t, u64 id)
{
  return std::find_if(t.logs.begin(), t.logs.end(),
                      [id](const std::unique_ptr<SnapLog>& l) { return l->id == id; });
}

std::deque<std::unique_ptr<SnapLog>>::const_iterator FindLog(const Tracker& t, u64 id)
{
  return std::find_if(t.logs.begin(), t.logs.end(),
                      [id](const std::unique_ptr<SnapLog>& l) { return l->id == id; });
}

bool HasLog(const Tracker& t, u64 id)
{
  return id != 0 && !t.out_of_memory && FindLog(t, id) != t.logs.end();
}

bool LoggedWholeInNewest(const Tracker& t, std::size_t page)
{
  return !t.logs.empty() && t.fault_recorded_in[page] == t.logs.back()->id;
}

const u8* NewestFaultPreImage(const Tracker& t, std::size_t page)
{
  return LoggedWholeInNewest(t, page) ? t.fault_recorded_ptr[page] : nullptr;
}

// The log new entries go to (needs a log). Normally the newest snapshot's. After the newest
// snapshot was dropped into it, the dropped log instead: what is saved from then on is of a later
// moment than the newest snapshot's own entries, and Restore applies merged_after before them.
SnapLog& OpenLog(Tracker& t)
{
  SnapLog* log = t.logs.back().get();
  while (log->tail_open)
    log = log->merged_after.back().get();
  return *log;
}

// A new snapshot is about to be taken: the newest log and any open tail under it take no more.
void CloseOpenLog(Tracker& t)
{
  if (t.logs.empty())
    return;
  for (SnapLog* log = t.logs.back().get(); log->tail_open;)
  {
    log->tail_open = false;
    log = log->merged_after.back().get();
  }
}

bool RecordWholePageInNewest(Tracker& t, std::size_t page, const u8* contents)
{
  if (t.logs.empty() || LoggedWholeInNewest(t, page))
    return false;
  u8* const buf = TakeFaultBuffer(t);
  if (!buf)
    return false;
  std::memcpy(buf, contents, t.page_size);
  OpenLog(t).fault_entries.push_back(FaultEntry{static_cast<u32>(page), buf});
  t.fault_recorded_in[page] = t.logs.back()->id;
  t.fault_recorded_ptr[page] = buf;
  return true;
}

void MarkFaultEntriesRecordedIn(Tracker& t, const SnapLog& log, u64 id)
{
  // Oldest first so the earliest pre-image wins if a page appears twice across merged logs.
  for (const FaultEntry& fe : log.fault_entries)
  {
    if (t.fault_recorded_in[fe.page] != id)
    {
      t.fault_recorded_in[fe.page] = id;
      t.fault_recorded_ptr[fe.page] = fe.data;
    }
  }
  for (const auto& sub : log.merged_after)
    MarkFaultEntriesRecordedIn(t, *sub, id);
}

void ClearFaultRecordedMarks(Tracker& t, const SnapLog& log)
{
  for (const FaultEntry& fe : log.fault_entries)
  {
    t.fault_recorded_in[fe.page] = 0;
    t.fault_recorded_ptr[fe.page] = nullptr;
  }
  for (const auto& sub : log.merged_after)
    ClearFaultRecordedMarks(t, *sub);
}

std::size_t LogsUnder(const SnapLog& log)
{
  std::size_t n = log.merged_after.size();
  for (const auto& sub : log.merged_after)
    n += LogsUnder(*sub);
  return n;
}

// Adds what `from` and the logs under it hold to `out`, oldest first, leaving out every granule an
// older one already gave: a restore would overwrite it with the older bytes anyway. `from` stays as
// it is; `out` shares the whole copies it keeps, the others are in t.fold_gone. False if there is
// no memory left.
bool FoldInto(Tracker& t, const SnapLog& from, SnapLog* out)
{
  PartSlice& slice = out->parts[0];
  const auto add_granules = [&](u32 page, const Granules& which, auto&& bytes_of) {
    u8* const dst = slice.payload.EnsureTail(t.page_size);
    if (!dst)
      return false;
    std::size_t written = 0;
    which.ForEach([&](std::size_t g) {
      std::memcpy(dst + written, bytes_of(g), GRANULE);
      written += GRANULE;
    });
    slice.headers.push_back(DeltaHeader{page, static_cast<u32>(slice.payload.size), which});
    slice.payload.size += written;
    return true;
  };
  const auto take = [&](u32 page, Granules which) {
    Granules& cover = t.fold_cover[page];
    if (!cover.Any())
      t.fold_pages.push_back(page);
    which.Remove(cover);
    cover.Add(which);
    return which;
  };
  // In one log, a page's granules are older than its whole copy (see ForEachLogEntryReverse).
  for (u32 p = 0; p < from.active_parts; ++p)
  {
    for (const DeltaHeader& h : from.parts[p].headers)
    {
      const Granules fresh = take(h.page, h.mask);
      if (!fresh.Any())
        continue;
      std::array<const u8*, Granules::MAX_COUNT> at;
      const u8* packed = from.parts[p].payload.buf + h.offset;
      h.mask.ForEach([&](std::size_t g) {
        at[g] = packed;
        packed += GRANULE;
      });
      if (!add_granules(h.page, fresh, [&](std::size_t g) { return at[g]; }))
        return false;
    }
  }
  const Granules all = Granules::First(t.granules_per_page);
  for (const FaultEntry& fe : from.fault_entries)
  {
    const Granules fresh = take(fe.page, all);
    if (fresh == all)
    {
      out->fault_entries.push_back(fe);
      continue;
    }
    if (fresh.Any() &&
        !add_granules(fe.page, fresh, [&](std::size_t g) { return fe.data + g * GRANULE; }))
    {
      return false;
    }
    t.fold_gone.push_back(fe);
  }
  for (const auto& sub : from.merged_after)
  {
    if (!FoldInto(t, *sub, out))
      return false;
  }
  return true;
}

void ForgetFaultEntries(SnapLog& log)
{
  log.fault_entries.clear();
  for (const auto& sub : log.merged_after)
    ForgetFaultEntries(*sub);
}

// Folds the logs under `log`, which takes no more entries, into it.
void FoldMergedLogs(Tracker& t, std::unique_ptr<SnapLog>* log)
{
  if (LogsUnder(**log) <= MAX_MERGED_LOGS)
    return;
  t.fold_cover.resize(t.page_count);
  std::unique_ptr<SnapLog> out = TakeLog(t, (*log)->id);
  out->active_parts = 1;
  const bool folded = FoldInto(t, **log, out.get());
  for (const u32 page : t.fold_pages)
    t.fold_cover[page] = {};
  t.fold_pages.clear();
  if (!folded)
  {
    // The logs are as they were, and as good as folded, only larger. The next drop tries again.
    ForgetFaultEntries(*out);
    t.fold_gone.clear();
    RecycleLog(t, std::move(out));
    return;
  }
  // PagesAt searches a slice by page. A page's entries hold different granules, in any order.
  std::ranges::sort(out->parts[0].headers, {}, &DeltaHeader::page);
  for (const FaultEntry& fe : t.fold_gone)
  {
    if (t.fault_recorded_in[fe.page] == out->id)
    {
      t.fault_recorded_in[fe.page] = 0;
      t.fault_recorded_ptr[fe.page] = nullptr;
    }
    t.fault_free.push_back(fe.data);
  }
  t.fold_gone.clear();
  ForgetFaultEntries(**log);  // Each is in `out` or free now.
  std::swap(*log, out);
  RecycleLog(t, std::move(out));
  ++t.counters.logs_folded;
}

// Forgets the snapshot whose log `it` is (Drop, and a drop that waited for a worker checksum).
void DropLog(Tracker& t, std::deque<std::unique_ptr<SnapLog>>::iterator it)
{
  if (it == t.logs.begin())
  {
    // O(1) FIFO ring eviction: recycle the oldest SnapLog without touching anything else.
    if (t.logs.size() == 1)
      ClearFaultRecordedMarks(t, **it);
    RecycleLog(t, std::move(*it));
    t.logs.pop_front();
    return;
  }
  // Non-oldest drop: O(1) attach onto the older SnapLog's `merged_after` chain.
  const bool was_newest = std::next(it) == t.logs.end();
  SnapLog& older = **std::prev(it);
  older.merged_after.push_back(std::move(*it));
  it = t.logs.erase(it);
  if (was_newest)
  {
    // The dropped log keeps taking entries until the next snapshot (OpenLog), which folds it.
    older.tail_open = true;
    MarkFaultEntriesRecordedIn(t, older, older.id);
  }
  else
  {
    FoldMergedLogs(t, &*std::prev(it));
  }
}

// Visits the entries of `log` for pages [first, end), newest to oldest, so bytes applied in this
// order end as the oldest ones. Calls on_whole(page, data) for whole pages and
// on_delta(page, mask, packed) for granules. A log's whole copies come first: a page can have both
// only when a mapping change (OnMappingsChanged) logged its granules and closed it before the
// write that saved it whole. A log gets its granules in one pass over the sorted hot pages (they
// are gone after a mapping change, and other snapshots start new logs), so slices are sorted.
template <typename OnWhole, typename OnDelta>
void ForEachLogEntryReverse(const SnapLog& log, std::size_t first, std::size_t end,
                            OnWhole&& on_whole, OnDelta&& on_delta)
{
  for (std::size_t i = log.merged_after.size(); i-- > 0;)
    ForEachLogEntryReverse(*log.merged_after[i], first, end, on_whole, on_delta);
  for (std::size_t i = log.fault_entries.size(); i-- > 0;)
  {
    const FaultEntry& fe = log.fault_entries[i];
    if (fe.page >= first && fe.page < end)
      on_whole(fe.page, static_cast<const u8*>(fe.data));
  }
  for (u32 p = log.active_parts; p-- > 0;)
  {
    const PartSlice& slice = log.parts[p];
    const auto begin = std::ranges::lower_bound(slice.headers, first, {}, &DeltaHeader::page);
    auto it = std::ranges::lower_bound(begin, slice.headers.end(), end, {}, &DeltaHeader::page);
    while (it != begin)
    {
      --it;
      on_delta(it->page, it->mask, static_cast<const u8*>(slice.payload.buf + it->offset));
    }
  }
}

// ---- Views and protection ----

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
  t.hot_pages.clear();
  t.open_unshadowed.clear();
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

void DropShadows(Tracker& t)
{
  for (const HotPage& hp : t.hot_pages)
  {
    t.shadow_free.push_back(hp.shadow);
    t.shadow[hp.page] = nullptr;
    t.heat[hp.page] = hp.heat;
  }
  t.hot_pages.clear();
}

// ---- Snapshot steps ----

// Logs into the newest log what each hot page's changed granules held at the newest snapshot
// (their shadow bytes), and brings the shadows up to date with live RAM. The passes run on the
// helpers too when there are enough pages; nothing else touches RAM meanwhile (the caller holds
// the lock, and a snapshot runs with the GPU thread synced). Sets t.out_of_memory if there is no
// memory left for a log: it is not complete then.
void FinalizeHotPages(Tracker& t, bool update_heat)
{
  if (t.hot_pages.empty())
    return;
  if (t.logs.empty())
  {
    // Every snapshot was dropped, so there is no log for the old bytes; the shadows must still
    // catch up with RAM, or the next log would get bytes older than its snapshot.
    for (const HotPage& hp : t.hot_pages)
      std::memcpy(hp.shadow, hp.live, t.page_size);
    return;
  }
  SnapLog& newest = OpenLog(t);
  const std::size_t n = t.hot_pages.size();
  const bool parallel = DIFF_THREADS > 0 && n >= s_min_parallel_pages;
  const std::size_t parts =
      parallel ? std::min<std::size_t>(static_cast<std::size_t>(Pool().Parts()), MAX_PARTS) : 1;
  newest.active_parts = std::max<u32>(newest.active_parts, static_cast<u32>(parts));
  const std::size_t page_size = t.page_size;
  std::array<u64, MAX_PARTS> part_granules{};
  std::array<bool, MAX_PARTS> part_failed{};

  const auto run_part = [&](int part_idx) {
    const std::size_t p = static_cast<std::size_t>(part_idx);
    if (p >= parts)
      return;
    const std::size_t lo = n * p / parts;
    const std::size_t hi = n * (p + 1) / parts;
    PartSlice& slice = newest.parts[p];
    u64 logged_granules = 0;
    for (std::size_t i = lo; i < hi; ++i)
    {
      HotPage& hp = t.hot_pages[i];
      u8* const dst = slice.payload.EnsureTail(page_size);
      if (!dst)
      {
        part_failed[p] = true;
        return;
      }
      std::size_t written = 0;
      const Granules mask = FusedDiffFullPage(hp.live, hp.shadow, page_size, dst, &written);
      if (written > 0)
      {
        slice.headers.push_back(
            DeltaHeader{hp.page, static_cast<u32>(slice.payload.size), mask});
        slice.payload.size += written;
        logged_granules += mask.Count();
        if (update_heat)
          hp.heat = HEAT_WHILE_CHANGING;
      }
      else if (update_heat && hp.heat > 0)
      {
        --hp.heat;
      }
    }
    part_granules[p] = logged_granules;
  };

  if (parallel)
    Pool().RunParts(run_part);
  else
    run_part(0);

  t.counters.pages_diffed += n;
  for (std::size_t p = 0; p < parts; ++p)
    t.counters.granules_logged += part_granules[p];
  t.out_of_memory |= std::ranges::find(part_failed, true) != part_failed.end();
}

// At a snapshot or restore: decides which open pages stay hot and re-protects the rest.
// `measure_unshadowed` updates the heat of pages without a shadow by comparing each with its saved
// copy; a restore passes false because it has just discarded those copies. False if a page could
// not be re-protected: tracking has stopped then.
bool SettleAndReprotect(Tracker& t, bool measure_unshadowed)
{
  t.cold_scratch.clear();

  // In place, so hot_pages stays sorted.
  std::size_t write = 0;
  for (std::size_t i = 0; i < t.hot_pages.size(); ++i)
  {
    const HotPage& hp = t.hot_pages[i];
    if (hp.heat > 0)
    {
      if (write != i)
        t.hot_pages[write] = hp;
      ++write;
    }
    else
    {
      t.shadow_free.push_back(hp.shadow);
      t.shadow[hp.page] = nullptr;
      t.heat[hp.page] = 0;
      t.cold_scratch.push_back(hp.page);
    }
  }
  t.hot_pages.resize(write);

  std::size_t uwrite = 0;
  for (std::size_t i = 0; i < t.open_unshadowed.size(); ++i)
  {
    const u32 page = t.open_unshadowed[i];
    // Pages saved by a fault keep the heat the fault gave them.
    if (measure_unshadowed && !t.fault_recorded[page])
    {
      const u8* const pre = NewestFaultPreImage(t, page);
      const bool changed = pre && std::memcmp(pre, AliasOf(t, page), t.page_size) != 0;
      t.heat[page] =
          changed ? HEAT_WHILE_CHANGING : static_cast<u8>(t.heat[page] > 0 ? t.heat[page] - 1 : 0);
    }
    t.fault_recorded[page] = 0;
    if (t.heat[page] > 0)
    {
      t.open_unshadowed[uwrite++] = page;
    }
    else
    {
      t.cold_scratch.push_back(page);
    }
  }
  t.open_unshadowed.resize(uwrite);

  if (t.fail_reprotect_for_test && t.cold_scratch.empty())
  {
    if (!t.hot_pages.empty())
      t.cold_scratch.push_back(t.hot_pages.back().page);
    else if (!t.open_unshadowed.empty())
      t.cold_scratch.push_back(t.open_unshadowed.back());
  }
  std::sort(t.cold_scratch.begin(), t.cold_scratch.end());
  if (t.cold_scratch.empty() || Reprotect(t, t.cold_scratch))
    return true;
  // A still-writable page would escape both the next undo log and the recovery copy.
  ERROR_LOG_FMT(ROLLBACK, "Rollback: COW re-protection failed, dropping all snapshots");
  UnprotectAll(t);
  ResetLocked(t);
  return false;
}

// Saves the open pages without a shadow for the newest snapshot now, since they stay writable and
// will not fault: a shadow for each, or without granule saves a whole copy in the newest log. Sets
// t.out_of_memory if there is no memory left for one.
void PromoteOpenPages(Tracker& t)
{
  if (t.open_unshadowed.empty())
    return;
  if (!GRANULE_SAVES)
  {
    for (const u32 page : t.open_unshadowed)
    {
      if (RecordWholePageInNewest(t, page, AliasOf(t, page)))
        ++t.counters.pages_copied;
    }
    return;
  }
  for (const u32 page : t.open_unshadowed)
  {
    u8* const live = AliasOf(t, page);
    u8* const shad = TakeShadow(t);
    if (!shad)
      return;
    std::memcpy(shad, live, t.page_size);
    t.shadow[page] = shad;
    t.hot_pages.push_back(HotPage{live, shad, page, PhysicalOf(t, page), t.heat[page]});
    ++t.counters.pages_copied;
  }
  t.open_unshadowed.clear();
  std::ranges::sort(t.hot_pages, {}, &HotPage::page);
}

// What `page` held at a snapshot where no log has it: live bytes, or for a shadowed page (whose
// live bytes may have moved since) its shadow.
const u8* BaseOf(const Tracker& t, std::size_t page)
{
  return t.shadow[page] ? t.shadow[page] : AliasOf(t, page);
}

// Puts `packed` (one after the other, the granules `mask`) where they belong in the page at `dst`.
void ApplyGranules(u8* dst, const Granules& mask, const u8* packed)
{
  mask.ForEach([&](std::size_t g) {
    std::memcpy(dst + g * GRANULE, packed, GRANULE);
    packed += GRANULE;
  });
}

// For pages [first, end), a pointer to each one's bytes at snapshot `id` (which must be held).
// Pages the logs hold anything of are built in `scratch`.
void PagesAt(const Tracker& t, u64 id, std::size_t first, std::size_t end,
             std::vector<const u8*>* out, std::vector<u8>* scratch)
{
  out->resize(end - first);
  for (std::size_t p = first; p < end; ++p)
    (*out)[p - first] = BaseOf(t, p);

  struct Piece
  {
    u32 page;
    const Granules* mask;  // null: the whole page
    const u8* data;
  };
  std::vector<Piece> pieces;
  const std::size_t oldest = static_cast<std::size_t>(FindLog(t, id) - t.logs.begin());
  for (std::size_t i = t.logs.size(); i-- > oldest;)
  {
    ForEachLogEntryReverse(
        *t.logs[i], first, end,
        [&](u32 page, const u8* data) { pieces.push_back(Piece{page, nullptr, data}); },
        [&](u32 page, const Granules& mask, const u8* packed) {
          pieces.push_back(Piece{page, &mask, packed});
        });
  }
  if (pieces.empty())
    return;

  std::vector<std::size_t> slot(end - first, SIZE_MAX);
  std::size_t built = 0;
  for (const Piece& piece : pieces)
  {
    if (slot[piece.page - first] == SIZE_MAX)
      slot[piece.page - first] = built++;
  }
  scratch->resize(built * t.page_size);
  for (std::size_t p = first; p < end; ++p)
  {
    if (slot[p - first] == SIZE_MAX)
      continue;
    u8* const dst = scratch->data() + slot[p - first] * t.page_size;
    std::memcpy(dst, BaseOf(t, p), t.page_size);
    (*out)[p - first] = dst;
  }
  for (const Piece& piece : pieces)
  {
    u8* const dst = scratch->data() + slot[piece.page - first] * t.page_size;
    if (piece.mask)
      ApplyGranules(dst, *piece.mask, piece.data);
    else
      std::memcpy(dst, piece.data, t.page_size);
  }
}

void UnprotectAll(Tracker& t)
{
  for (const ViewInfo& view : t.views)
    Protect(view.base, static_cast<std::size_t>(view.end - view.base), true);
}

// With t.out_of_memory: what is written from now on could not be undone, so no snapshot may be used
// again, and RAM is writable everywhere. Runs in the fault handler too, on any thread, and the CPU
// thread may be reading the views without the lock (AlreadyOpen), so the lists stay until that
// thread's next call (Tracking).
void LoseSnapshots(Tracker& t)
{
  s_armed.store(false, std::memory_order_release);
  UnprotectAll(t);
}

// Saves `page` into the newest log (if not saved yet) and makes it writable in view `v`. False if
// it was already writable there, meaning the fault was not caused by our protection. If there is no
// memory left to save it, every page is writable and tracking is over (LoseSnapshots).
bool OpenPage(Tracker& t, std::size_t v, std::size_t page)
{
  const u64 bit = t.views[v].bit;
  if (t.open_in[page] & bit)
    return false;
  const bool undo = t.recovery.empty() || t.recovery[page].undo;
  if (!t.recovery.empty())
    t.recovery[page].dirty = true;
  // A shadowed page's writes are found by comparing it with its shadow.
  if (undo && !t.shadow[page] && RecordWholePageInNewest(t, page, AliasOf(t, page)))
  {
    ++t.counters.pages_recorded;
    t.fault_recorded[page] = 1;
    t.heat[page] = std::max(t.heat[page], HEAT_AFTER_FAULT);
  }
  if (t.out_of_memory)
  {
    LoseSnapshots(t);
    return true;
  }
  const ViewInfo& view = t.views[v];
  if (!Protect(view.base + (page - view.first_page) * t.page_size, t.page_size, true))
    return false;
  if (undo && t.open_in[page] == 0)
    t.open_unshadowed.push_back(static_cast<u32>(page));
  // Released after the save above, for AlreadyOpen.
  std::atomic_ref(t.open_in[page]).store(t.open_in[page] | bit, std::memory_order_release);
  return true;
}

void ClearLogs(Tracker& t)
{
  while (!t.logs.empty())
  {
    RecycleLog(t, std::move(t.logs.back()));
    t.logs.pop_back();
  }
  std::fill(t.fault_recorded_in.begin(), t.fault_recorded_in.end(), 0);
  std::fill(t.fault_recorded_ptr.begin(), t.fault_recorded_ptr.end(), nullptr);
}

void ResetLocked(Tracker& t)
{
  if (t.out_of_memory)
  {
    ERROR_LOG_FMT(ROLLBACK, "Rollback: no memory left for copy-on-write snapshots; every snapshot "
                            "is dropped");
  }
  t.out_of_memory = false;
  s_armed.store(false, std::memory_order_release);
  ClearLogs(t);
  t.owner = nullptr;
  t.page_count = 0;
  t.views.clear();
  t.write_index.clear();
  t.areas.clear();
  t.area_first_page.clear();
  t.recovery.clear();
  t.fail_reprotect_for_test = false;
  t.free_logs.clear();
  t.fault_free.clear();
  t.fault_blocks.clear();
  t.fault_recorded_in.clear();
  t.fault_recorded_ptr.clear();
  t.open_in.clear();
  t.hot_pages.clear();
  t.open_unshadowed.clear();
  t.heat.clear();
  t.fault_recorded.clear();
  t.shadow.clear();
  t.shadow_free.clear();
  t.shadow_blocks.clear();
  t.cold_scratch.clear();
  t.report_mark.clear();
  t.report_pages.clear();
  t.report_slot.clear();
  t.report_targets.clear();
  t.dirty_scratch.clear();
  t.fold_cover.clear();
  t.fold_pages.clear();
}

// CPU thread: whether snapshots are tracked. Clears up first if memory ran out.
bool Tracking(Tracker& t)
{
  if (t.out_of_memory)
    ResetLocked(t);
  return t.owner != nullptr;
}

std::size_t s_page_size_for_test = 0;
}  // namespace

std::size_t PageSize()
{
  static const std::size_t page_size = HostPageSize();
  return s_page_size_for_test ? s_page_size_for_test : page_size;
}

bool Arm(const void* owner, const std::vector<Area>& areas, const std::vector<View>& views,
         std::span<const Area> undo_areas)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (Tracking(t))
    return t.owner == owner;
  if (!EMM::IsExceptionHandlerSupported() || areas.empty())
    return false;

  t.page_size = PageSize();
  if (t.page_size % 4096 != 0 || t.page_size > Granules::MAX_COUNT * GRANULE)
  {
    WARN_LOG_FMT(ROLLBACK, "Rollback: no copy-on-write snapshots with memory pages of {} bytes "
                           "(only 4 KB to {} KB)", t.page_size, Granules::MAX_COUNT * GRANULE / 1024);
    return false;
  }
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
  t.page_count = pages;
  t.granules_per_page = t.page_size / GRANULE;
  if (!ReserveFaultBuffers(t, s_reserve_pages))
  {
    WARN_LOG_FMT(ROLLBACK, "Rollback: not enough memory to start copy-on-write snapshots");
    ResetLocked(t);
    return false;
  }
  t.fault_recorded_in.assign(pages, 0);
  t.fault_recorded_ptr.assign(pages, nullptr);
  t.open_in.assign(pages, 0);
  t.open_unshadowed.reserve(pages);
  t.heat.assign(pages, 0);
  t.fault_recorded.assign(pages, 0);
  t.shadow.assign(pages, nullptr);
  t.report_mark.assign(pages, 0);
  t.report_slot.assign(pages, 0);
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
  if (!Tracking(t) || t.recovery.empty() || t.owner != owner || mem1.size() != t.areas[0].size ||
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
  return Tracking(t) && t.owner == owner;
}

void FailNextReprotectForTest()
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (t.owner)
    t.fail_reprotect_for_test = true;
}

u64 Snapshot()
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!Tracking(t))
    return 0;
  // If this fails, there may still be enough: TakeFaultBuffer asks again when a page needs one.
  ReserveFaultBuffers(t, t.open_unshadowed.size() + s_reserve_pages);
  // The newest log is complete only once the hot pages' changes are in it.
  FinalizeHotPages(t, true);
  if (t.out_of_memory)
  {
    LoseSnapshots(t);
    return 0;
  }
  if (!SettleAndReprotect(t, true))
    return 0;
  CloseOpenLog(t);
  if (!t.logs.empty())
    FoldMergedLogs(t, &t.logs.back());
  const u64 id = t.next_id++;
  t.logs.push_back(TakeLog(t, id));
  PromoteOpenPages(t);
  if (t.out_of_memory)
  {
    LoseSnapshots(t);
    return 0;
  }
  return id;
}

bool Has(u64 id)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  return HasLog(t, id);
}

bool Restore(u64 id, const ChangedBlock& changed, const std::function<void()>& alongside,
             const RestoreMask& mask, const RestoreHints& hints)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!HasLog(t, id))
  {
    if (alongside)
      alongside();
    return false;
  }
  // Writes go through the private mapping, so protection does not matter here.

  // Most pages go back whole and unreported. Those the caller wants to hear about, and those
  // `mask` may take only parts of, are first built aside as they were at `id`, then put back
  // granule by granule.
  const auto wants_report = [&](u32 physical) {
    return !hints.report_page || hints.report_page(physical);
  };
  const auto by_granule = [&](u32 physical) {
    return wants_report(physical) ||
           (mask && (!hints.whole_page || !hints.whole_page(physical)));
  };
  if (++t.report_gen == 0)
  {
    std::fill(t.report_mark.begin(), t.report_mark.end(), 0);
    t.report_gen = 1;
  }
  const u32 mark = t.report_gen;
  t.report_pages.clear();
  const auto target_of = [&](u32 page) -> u8* {
    if (t.report_mark[page] != mark)
    {
      t.report_mark[page] = mark;
      t.report_slot[page] = static_cast<u32>(t.report_pages.size());
      t.report_pages.push_back(page);
      if (t.report_targets.size() < t.report_pages.size() * t.page_size)
        t.report_targets.resize(t.report_pages.size() * t.page_size);
      std::memcpy(t.report_targets.data() + t.report_slot[page] * t.page_size, BaseOf(t, page),
                  t.page_size);
    }
    return t.report_targets.data() + t.report_slot[page] * t.page_size;
  };

  // The logs, newest to oldest, so each granule ends with the oldest bytes from `id` on. A hot
  // page's go to its shadow, which the pass below brings to live RAM with whatever else moved
  // since the newest snapshot (that is in no log yet).
  const auto destination = [&](u32 page) -> u8* {
    // Restoring through the private alias can change even a protected page without a fault.
    if (!t.recovery.empty())
      t.recovery[page].dirty = true;
    ++t.counters.pages_put_back;
    if (by_granule(PhysicalOf(t, page)))
      return target_of(page);
    return t.shadow[page] ? t.shadow[page] : AliasOf(t, page);
  };
  const std::size_t oldest = static_cast<std::size_t>(FindLog(t, id) - t.logs.begin());
  for (std::size_t i = t.logs.size(); i-- > oldest;)
  {
    ForEachLogEntryReverse(
        *t.logs[i], 0, t.page_count,
        [&](u32 page, const u8* data) { std::memcpy(destination(page), data, t.page_size); },
        [&](u32 page, const Granules& which, const u8* packed) {
          ApplyGranules(destination(page), which, packed);
        });
  }

  // Every hot page: live RAM back to its shadow, or only noted if it goes granule by granule.
  const std::size_t n = t.hot_pages.size();
  t.dirty_scratch.assign(n, 0);
  const auto sync_range = [&](std::size_t lo, std::size_t hi) {
    for (std::size_t i = lo; i < hi; ++i)
    {
      const HotPage& hp = t.hot_pages[i];
      if (!by_granule(hp.physical))
        SyncShadowToLiveFullPage(hp.live, hp.shadow, t.page_size);
      else if (t.report_mark[hp.page] != mark)
        t.dirty_scratch[i] = std::memcmp(hp.live, hp.shadow, t.page_size) != 0;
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
      sync_range(n * p / parts, n * (p + 1) / parts);
    });
  }
  else
  {
    sync_range(0, n);
    if (alongside)
      alongside();
  }
  t.counters.pages_diffed += n;
  for (std::size_t i = 0; i < n; ++i)
  {
    if (t.dirty_scratch[i])
      target_of(t.hot_pages[i].page);
  }

  for (std::size_t i = 0; i < t.report_pages.size(); ++i)
  {
    const u32 page = t.report_pages[i];
    u8* const live_page = AliasOf(t, page);
    const u8* const target = t.report_targets.data() + i * t.page_size;
    const u32 page_physical = PhysicalOf(t, page);
    const bool report = wants_report(page_physical);
    for (std::size_t offset = 0; offset < t.page_size; offset += GRANULE)
    {
      u8* const live = live_page + offset;
      const u8* const want = target + offset;
      if (!GranuleDiffers64(live, want))
        continue;
      const u32 physical = page_physical + static_cast<u32>(offset);
      const u64 bits = mask ? mask(physical) : ~u64{0};
      if (!bits)
        continue;
      if (bits == ~u64{0})
      {
        if (report)
          changed(physical, static_cast<u32>(GRANULE), live, want);
        std::memcpy(live, want, GRANULE);
        continue;
      }
      // CodeKeepCheck must see the actual post-restore words, including any excluded bytes.
      u8 merged[GRANULE];
      for (std::size_t b = 0; b < GRANULE; ++b)
        merged[b] = bits & (u64{1} << b) ? want[b] : live[b];
      if (std::memcmp(live, merged, GRANULE) == 0)
        continue;
      if (report)
        changed(physical, static_cast<u32>(GRANULE), live, merged);
      for (std::size_t b = 0; b < GRANULE; ++b)
      {
        if (bits & (u64{1} << b))
          live[b] = merged[b];
      }
    }
    // The snapshot is RAM as restored, with any bytes `mask` kept.
    if (t.shadow[page])
      std::memcpy(t.shadow[page], live_page, t.page_size);
  }

  // Newer snapshots go, and `id`'s log is empty again.
  while (t.logs.back()->id != id)
  {
    ClearFaultRecordedMarks(t, *t.logs.back());
    RecycleLog(t, std::move(t.logs.back()));
    t.logs.pop_back();
  }
  ClearFaultRecordedMarks(t, *t.logs.back());
  RecycleLog(t, std::move(t.logs.back()));
  t.logs.back() = TakeLog(t, id);

  // Pages opened since the newest snapshot get their shadows now, or are re-protected. (No hot
  // page has cooled: only a snapshot cools them.)
  if (!t.open_unshadowed.empty() || t.fail_reprotect_for_test)
  {
    if (!SettleAndReprotect(t, false))
      return false;
    PromoteOpenPages(t);
    if (t.out_of_memory)
    {
      LoseSnapshots(t);
      return false;
    }
  }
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
  if (HasLog(t, id))
    DropLog(t, FindLog(t, id));
}

std::optional<u64> Checksum(u64 id, std::vector<u16>* blocks)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!HasLog(t, id))
    return std::nullopt;
  std::vector<const u8*> pages;
  std::vector<u8> scratch;
  PagesAt(t, id, 0, t.page_count, &pages, &scratch);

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
  if (!HasLog(t, id))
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
  if (t.job_drop_pending && HasLog(t, id))
    DropLog(t, FindLog(t, id));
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
      if (!HasLog(t, id) || t.areas.size() != 2)
        return false;
      bytes = t.areas[area].size;
    }
    out->resize(bytes);
    size_t offset = 0;
    while (offset < bytes)
    {
      t.lock.LockBehindOthers();
      std::lock_guard lock(t.lock, std::adopt_lock);
      if (!HasLog(t, id))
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
  if (id == 0 || t.job_id != 0 || !HasLog(t, id))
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

void SetAllocationLimitForTest(int allocations, std::size_t reserve_pages)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  s_allocations_left_for_test.store(allocations, std::memory_order_relaxed);
  s_reserve_pages = allocations < 0 ? RESERVE_PAGES : reserve_pages;
}

void SetPageSizeForTest(std::size_t bytes)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!t.owner)
    s_page_size_for_test = bytes;
}

int SetDiffHelperHookForTest(void (*hook)())
{
  s_helper_hook_for_test.store(hook, std::memory_order_release);
  return DIFF_THREADS;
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
  if (!t.owner || t.out_of_memory)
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
  if (!t.owner || t.out_of_memory)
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
    {
      OpenPage(t, v, view.first_page + page);
      if (t.out_of_memory)
        return;
    }
  }
}

void OnMappingsChanged(Core::System& system)
{
  if (!s_armed.load(std::memory_order_acquire))
    return;
  std::vector<View> views;
  for (const auto& view : system.GetMemory().GetGuestRamViews())
    views.push_back(View{view.base, view.physical_address, view.size, view.writeable});
  OnMappingsChanged(views);
}

void OnMappingsChanged(const std::vector<View>& views)
{
  Tracker& t = T();
  std::lock_guard lock(t.lock);
  if (!Tracking(t))
    return;
  std::vector<ViewInfo> rebuilt;
  const bool built = BuildViews(t, views, &rebuilt);
  ++t.counters.remaps;
  // UpdateDBATMappings recreates writable views even when the layout is identical.
  // Reapply protection on every notification. Logged pages just fault again to reopen.
  t.views = std::move(rebuilt);
  IndexHostWrites(t);
  // Protected pages are tracked by faults again, so the shadows hand their changes to the log.
  FinalizeHotPages(t, false);
  DropShadows(t);
  if (!built || t.out_of_memory || !ProtectAll(t))
  {
    // Untracked writes could follow, so no snapshot can be trusted.
    if (!t.out_of_memory)  // ResetLocked logs that.
    {
      ERROR_LOG_FMT(ROLLBACK, "Rollback: guest RAM mappings changed beyond what copy-on-write "
                              "snapshots track; every snapshot is dropped");
    }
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
