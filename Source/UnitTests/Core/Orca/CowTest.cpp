// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <random>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>

#include <sys/mman.h>
#include <unistd.h>
#endif

#include <gtest/gtest.h>

#include "Common/CPUDetect.h"
#include "Common/CommonTypes.h"
#include "Common/MemArena.h"
#include "Common/ScopeGuard.h"
#include "Core/Core.h"
#include "Core/MemTools.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/Granules.h"
#include "Core/Rollback/RegionRing.h"
#include "Core/Rollback/Rollback.h"

namespace
{
// ---- The tracker over real shared memory and real write faults ----

// Two areas (like MEM1 and MEM2), each mapped twice like Dolphin's RAM view and a fastmem view,
// plus the tracker's private aliases.
class CowMemory
{
public:
  // The first bank a multiple of 16 pages: Windows maps views at multiples of 64 KB.
  explicit CowMemory(std::size_t first_pages = 16, std::size_t second_pages = 24)
  {
    m_page = Rollback::Cow::PageSize();
    m_sizes = {first_pages * m_page, second_pages * m_page};
    m_arena.GrabSHMSegment(m_sizes[0] + m_sizes[1], "orca-cow-test");
    for (int a = 0; a < 2; ++a)
    {
      const s64 offset = a == 0 ? 0 : static_cast<s64>(m_sizes[0]);
      for (int v = 0; v < 3; ++v)
        m_views[a][v] = static_cast<u8*>(m_arena.CreateView(offset, m_sizes[a]));
    }
  }

  ~CowMemory()
  {
    for (int a = 0; a < 2; ++a)
    {
      for (u8* view : m_views[a])
        m_arena.ReleaseView(view, m_sizes[a]);
    }
    m_arena.ReleaseSHMSegment();
  }

  bool Arm(std::span<const Rollback::Cow::Area> undo_areas = {})
  {
    const std::vector<Rollback::Cow::Area> areas{
        {m_views[0][2], 0, static_cast<u32>(m_sizes[0])},
        {m_views[1][2], 0x10000000, static_cast<u32>(m_sizes[1])}};
    return Rollback::Cow::Arm(this, areas, Views(), undo_areas);
  }

  std::vector<Rollback::Cow::View> Views() const
  {
    std::vector<Rollback::Cow::View> views;
    for (int a = 0; a < 2; ++a)
    {
      for (int v = 0; v < 2; ++v)
        views.push_back({m_views[a][v], a ? 0x10000000u : 0u, static_cast<u32>(m_sizes[a]), true});
    }
    return views;
  }

  // Every view as a mapping made anew leaves it: writable, whatever was protected before.
  void MakeViewsWritable()
  {
    for (int a = 0; a < 2; ++a)
    {
      for (int v = 0; v < 2; ++v)
      {
#ifdef _WIN32
        DWORD old_protect;
        ASSERT_TRUE(VirtualProtect(m_views[a][v], m_sizes[a], PAGE_READWRITE, &old_protect));
#else
        ASSERT_EQ(mprotect(m_views[a][v], m_sizes[a], PROT_READ | PROT_WRITE), 0);
#endif
      }
    }
  }

  // A write through view `v` (0 or 1), as a plain store or a memcpy that may cross pages.
  void Write(std::mt19937& rng)
  {
    const int a = static_cast<int>(rng() % 2);
    const int v = static_cast<int>(rng() % 2);
    u8* const base = m_views[a][v];
    const std::size_t offset = rng() % m_sizes[a];
    if (rng() % 2)
    {
      *reinterpret_cast<volatile u8*>(base + offset) = static_cast<u8>(rng());
    }
    else
    {
      u8 buffer[300];
      for (u8& b : buffer)
        b = static_cast<u8>(rng());
      const std::size_t length = std::min(sizeof(buffer), m_sizes[a] - offset);
      std::memcpy(base + offset, buffer, length);
    }
  }

  std::vector<u8> Copy() const
  {
    std::vector<u8> copy(m_views[0][2], m_views[0][2] + m_sizes[0]);
    copy.insert(copy.end(), m_views[1][2], m_views[1][2] + m_sizes[1]);
    return copy;
  }

  u64 Hash() const
  {
    return Rollback::RamChecksum({m_views[0][2], m_sizes[0]}, {m_views[1][2], m_sizes[1]});
  }

  u8* View(int area, int view) { return m_views[area][view]; }
  std::size_t Size(int area) const { return m_sizes[area]; }
  // Where a physical address (as Arm maps the areas) sits in Copy().
  std::size_t Offset(u32 physical) const
  {
    return physical >= 0x10000000 ? m_sizes[0] + (physical - 0x10000000) : physical;
  }

private:
  Common::MemArena m_arena;
  std::size_t m_page = 0;
  std::array<std::size_t, 2> m_sizes{};
  std::array<std::array<u8*, 3>, 2> m_views{};
};

void WriteFaultsRestoreAndChecksum(bool granules)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  Rollback::Cow::SetGranuleSavesForTest(granules);
  Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
  EMM::InstallExceptionHandler();
  {
    CowMemory memory;
    ASSERT_TRUE(memory.Arm());
    std::mt19937 rng(99);
    std::vector<std::pair<u64, std::vector<u8>>> ring;
    std::vector<u64> hashes;
    for (int step = 0; step < 300; ++step)
    {
      const int writes = static_cast<int>(rng() % 40);
      for (int w = 0; w < writes; ++w)
        memory.Write(rng);
      if (step % 7 == 6 && ring.size() > 1)
      {
        const std::size_t target = rng() % ring.size();
        std::size_t changed = 0;
        // Each changed granule is reported once, before it is overwritten, with both versions,
        // and every byte that changes is in one.
        const std::vector<u8> live_before = memory.Copy();
        std::vector<u8> reported(live_before.size(), 0);
        bool reported_ok = true;
        int alongside = 0;
        ASSERT_TRUE(Rollback::Cow::Restore(
            ring[target].first,
            [&](u32 physical, u32 length, const u8* live, const u8* saved) {
              changed += length;
              const std::size_t at = memory.Offset(physical);
              reported_ok &= std::memcmp(live, &live_before[at], length) == 0 &&
                             std::memcmp(saved, &ring[target].second[at], length) == 0 &&
                             std::memcmp(live, saved, length) != 0;
              for (std::size_t i = at; i < at + length; ++i)
                reported_ok &= reported[i]++ == 0;
            },
            [&] { ++alongside; }));
        EXPECT_TRUE(reported_ok) << "step " << step;
        EXPECT_EQ(alongside, 1) << "step " << step;
        for (std::size_t i = 0; i < live_before.size(); ++i)
        {
          if (live_before[i] != ring[target].second[i] && !reported[i])
          {
            ADD_FAILURE() << "step " << step << ": byte " << i << " changed unreported";
            break;
          }
        }
        ASSERT_EQ(memory.Copy(), ring[target].second) << "step " << step;
        ring.resize(target + 1);
        hashes.resize(target + 1);
        continue;
      }
      if (ring.size() == 6)
      {
        Rollback::Cow::Drop(ring.front().first);
        ring.erase(ring.begin());
        hashes.erase(hashes.begin());
      }
      ring.emplace_back(Rollback::Cow::Snapshot(), memory.Copy());
      hashes.push_back(memory.Hash());
      for (std::size_t i = 0; i < ring.size(); ++i)
        ASSERT_EQ(Rollback::Cow::Checksum(ring[i].first), hashes[i]) << "step " << step;
      // A block map leaves the checksum as it was and matches the one from a full copy.
      if (step % 10 == 0)
      {
        std::vector<u16> cow_blocks;
        std::vector<u16> copy_blocks;
        ASSERT_EQ(Rollback::Cow::Checksum(ring.back().first, &cow_blocks), hashes.back());
        ASSERT_EQ(Rollback::RamChecksum({memory.View(0, 2), memory.Size(0)},
                                        {memory.View(1, 2), memory.Size(1)}, &copy_blocks),
                  hashes.back());
        ASSERT_FALSE(cow_blocks.empty());
        ASSERT_EQ(cow_blocks, copy_blocks) << "step " << step;
      }
    }

    // A write from another thread faults on that thread (macOS: the signal fallback).
    const u64 before = Rollback::Cow::Snapshot();
    const std::vector<u8> at_before = memory.Copy();
    std::thread writer([&memory] { std::memset(memory.View(1, 0), 0x5a, 3 * 4096); });
    writer.join();
    ASSERT_EQ(memory.View(1, 1)[100], 0x5a);
    ASSERT_TRUE(Rollback::Cow::Restore(before, [](u32, u32, const u8*, const u8*) {}));
    EXPECT_EQ(memory.Copy(), at_before);

    // Snapshots with nothing written let every page go cold (read-only) again.
    u64 cold = 0;
    for (int i = 0; i < 260; ++i)
      cold = Rollback::Cow::Snapshot();
    const std::vector<u8> at_cold = memory.Copy();
    // From the CPU thread, which skips the lock once every page written is open.
    Core::DeclareAsCPUThread();
    Common::ScopeGuard undeclare([] { Core::UndeclareAsCPUThread(); });
    u8* const target = memory.View(0, 0) + 10;
    const std::size_t length = 2 * Rollback::Cow::PageSize();
#ifndef _WIN32
    // A system call writing a protected page fails instead of faulting...
    std::vector<u8> source(4096, 7);
    FILE* const file = std::tmpfile();
    ASSERT_NE(file, nullptr);
    const int fd = fileno(file);
    ASSERT_EQ(pwrite(fd, source.data(), source.size(), 0), 4096);
    EXPECT_EQ(pread(fd, target, 4096, 0), -1);
    EXPECT_EQ(errno, EFAULT);
    // ...unless prepared first.
    Rollback::Cow::PrepareHostWrite(target, length);
    EXPECT_EQ(pread(fd, target, 4096, 0), 4096);
    std::fclose(file);
    EXPECT_EQ(memory.View(0, 1)[10 + 4095], 7);
#else
    Rollback::Cow::PrepareHostWrite(target, length);
#endif
    std::memset(target, 1, length);
    Rollback::Cow::PrepareHostWrite(target, length);
    std::memset(target, 2, length);
    const u64 after = Rollback::Cow::Snapshot();
    const std::vector<u8> at_after = memory.Copy();
    Rollback::Cow::PrepareHostWrite(target, length);
    std::memset(target, 3, length);
    ASSERT_TRUE(Rollback::Cow::Restore(after, [](u32, u32, const u8*, const u8*) {}));
    EXPECT_EQ(memory.Copy(), at_after);
    // A store straddling a writable page and a protected one.
    const std::size_t page = Rollback::Cow::PageSize();
    memory.View(1, 1)[page - 1] = 3;
    const u8 wide[32] = {9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9,
                         9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9};
    std::memcpy(memory.View(1, 1) + page - 16, wide, sizeof(wide));
    EXPECT_EQ(memory.View(1, 0)[page + 15], 9);
    ASSERT_TRUE(Rollback::Cow::Restore(cold, [](u32, u32, const u8*, const u8*) {}));
    EXPECT_EQ(memory.Copy(), at_cold);
    ASSERT_TRUE(Rollback::Cow::Restore(before, [](u32, u32, const u8*, const u8*) {}));
    EXPECT_EQ(memory.Copy(), at_before);

    Rollback::Cow::Disarm(&memory);
    // Writable everywhere again: no fault handler involved.
    memory.View(0, 0)[0] = 1;
    memory.View(1, 1)[0] = 2;
    EXPECT_FALSE(Rollback::Cow::Has(before));
  }
  EMM::UninstallExceptionHandler();
}

// The worker checksum hashes a snapshot a few pages at a time while RAM keeps moving between its
// batches: writes on its own thread, a newer snapshot, a restore to a newer snapshot, and a drop of
// the very snapshot it hashes. It still matches that snapshot's checksum and block map, the drop
// lands when it ends, and rewinding the snapshot away abandons it.
void WorkerChecksumMatchesTheSnapshotWhileRamMoves(bool granules)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  Rollback::Cow::SetGranuleSavesForTest(granules);
  Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
  EMM::InstallExceptionHandler();
  {
    CowMemory memory;
    ASSERT_TRUE(memory.Arm());
    Common::ScopeGuard unhook([] { Rollback::Cow::SetChecksumBatchForTest(0, {}); });
    std::mt19937 rng(7);
    const auto wait = [](u64 id, Rollback::Cow::ChecksumResult* result) {
      for (int i = 0; i < 10000; ++i)
      {
        const Rollback::Cow::ChecksumProgress progress = Rollback::Cow::TakeChecksum(id, result);
        if (progress != Rollback::Cow::ChecksumProgress::Running)
          return progress;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      return Rollback::Cow::ChecksumProgress::Running;
    };

    for (int w = 0; w < 60; ++w)
      memory.Write(rng);
    const u64 first = Rollback::Cow::Snapshot();
    std::vector<u16> expected_blocks;
    const u64 expected = Rollback::RamChecksum({memory.View(0, 2), memory.Size(0)},
                                               {memory.View(1, 2), memory.Size(1)},
                                               &expected_blocks);
    for (int w = 0; w < 60; ++w)
      memory.Write(rng);
    const u64 second = Rollback::Cow::Snapshot();

    int batch = 0;
    u64 third = 0;
    Rollback::Cow::SetChecksumBatchForTest(3, [&] {
      ++batch;
      for (int w = 0; w < 8; ++w)
        memory.Write(rng);
      if (batch == 2)
        Rollback::Cow::Drop(first);
      if (batch == 3)
        third = Rollback::Cow::Snapshot();
      if (batch == 5)
        ASSERT_TRUE(Rollback::Cow::Restore(second, [](u32, u32, const u8*, const u8*) {}));
    });
    ASSERT_TRUE(Rollback::Cow::StartChecksum(first));
    EXPECT_FALSE(Rollback::Cow::StartChecksum(second));  // one at a time
    Rollback::Cow::ChecksumResult result;
    ASSERT_EQ(wait(first, &result), Rollback::Cow::ChecksumProgress::Done);
    EXPECT_GT(batch, 5);
    EXPECT_NE(third, 0u);
    EXPECT_EQ(result.hash, expected);
    EXPECT_EQ(result.blocks, expected_blocks);
    // Handed out once; the drop that waited for it has landed.
    EXPECT_EQ(Rollback::Cow::TakeChecksum(first, &result), Rollback::Cow::ChecksumProgress::None);
    EXPECT_FALSE(Rollback::Cow::Has(first));
    EXPECT_TRUE(Rollback::Cow::Has(second));

    // Rewinding the hashed snapshot away abandons the checksum.
    const u64 older = Rollback::Cow::Snapshot();
    for (int w = 0; w < 20; ++w)
      memory.Write(rng);
    const u64 newer = Rollback::Cow::Snapshot();
    batch = 0;
    Rollback::Cow::SetChecksumBatchForTest(3, [&] {
      if (++batch == 2)
        ASSERT_TRUE(Rollback::Cow::Restore(older, [](u32, u32, const u8*, const u8*) {}));
    });
    ASSERT_TRUE(Rollback::Cow::StartChecksum(newer));
    EXPECT_EQ(wait(newer, &result), Rollback::Cow::ChecksumProgress::Abandoned);
    EXPECT_FALSE(Rollback::Cow::Has(newer));

    Rollback::Cow::Disarm(&memory);
  }
  EMM::UninstallExceptionHandler();
}

// A restore writes and reports only the granules that differ from the target: one written and
// put back is left alone, whether a log or (with granule saves) a hot page's shadow holds its
// old bytes. A granule a log holds takes the log's bytes, not the shadow's.
void RestoreSkipsWhatAlreadyMatches(bool granules)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  Rollback::Cow::SetGranuleSavesForTest(granules);
  Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
  EMM::InstallExceptionHandler();
  {
    CowMemory memory;
    ASSERT_TRUE(memory.Arm());
    constexpr std::size_t G = Rollback::Granules::SIZE;
    const std::size_t page = Rollback::Cow::PageSize();
    u8* const p = memory.View(0, 0) + 2 * page;  // MEM1 page 2
    u8* const q = memory.View(1, 1) + 5 * page;  // MEM2 page 5
    struct Report
    {
      u32 physical, length;
      std::vector<u8> saved;
    };
    std::vector<Report> reports;
    const auto restore = [&](u64 id) {
      reports.clear();
      int alongside = 0;
      EXPECT_TRUE(Rollback::Cow::Restore(
          id,
          [&](u32 physical, u32 length, const u8*, const u8* saved) {
            reports.push_back({physical, length, std::vector<u8>(saved, saved + length)});
          },
          [&] { ++alongside; }));
      EXPECT_EQ(alongside, 1);
    };

    // Logged: p's granule 0 is written and put back, q's granule 1 changes.
    const u64 first = Rollback::Cow::Snapshot();
    const std::vector<u8> at_first = memory.Copy();
    p[0] = 0x11;
    p[0] = 0;
    q[G] = 0x22;
    restore(first);
    ASSERT_EQ(reports.size(), 1u);
    EXPECT_EQ(reports[0].physical, 0x10000000u + 5 * page + G);
    EXPECT_EQ(reports[0].length, G);
    EXPECT_EQ(reports[0].saved, std::vector<u8>(G, 0));
    EXPECT_EQ(memory.Copy(), at_first);

    // p is hot now (written since a snapshot), so the next snapshot keeps it writable: with
    // granule saves its old bytes are in its shadow, not a log.
    p[0] = 0x33;
    const u64 hot = Rollback::Cow::Snapshot();
    const std::vector<u8> at_hot = memory.Copy();
    p[2 * G] = 0x44;
    p[2 * G] = 0;
    p[3 * G + 1] = 0x55;
    restore(hot);
    ASSERT_EQ(reports.size(), 1u);
    EXPECT_EQ(reports[0].physical, 2 * page + 3 * G);
    std::vector<u8> expected(at_hot.begin() + 2 * page + 3 * G,
                             at_hot.begin() + 2 * page + 4 * G);
    EXPECT_EQ(reports[0].saved, expected);
    EXPECT_EQ(memory.Copy(), at_hot);

    // A granule logged at a newer snapshot and moved again since: the oldest bytes win.
    p[4 * G] = 0x66;
    const u64 newer = Rollback::Cow::Snapshot();
    p[4 * G] = 0x77;
    p[5 * G] = 0x88;
    restore(hot);
    ASSERT_EQ(reports.size(), 2u);
    for (const Report& r : reports)
    {
      const std::size_t at = memory.Offset(r.physical);
      EXPECT_EQ(r.saved, std::vector<u8>(at_hot.begin() + at, at_hot.begin() + at + G));
    }
    EXPECT_EQ(memory.Copy(), at_hot);
    EXPECT_FALSE(Rollback::Cow::Has(newer));

    // The same again with the shadow compares shared with helper threads, when there are any.
    Rollback::Cow::SetParallelDiffPagesForTest(1);
    Common::ScopeGuard parallel_off([] { Rollback::Cow::SetParallelDiffPagesForTest(0); });
    p[6 * G] = 0x99;
    q[7] = 0x9a;
    restore(hot);
    EXPECT_EQ(reports.size(), 2u);
    EXPECT_EQ(memory.Copy(), at_hot);

    Rollback::Cow::Disarm(&memory);
  }
  EMM::UninstallExceptionHandler();
}

// Restores as a rollback does when no page holds compiled code: no page is reported.
bool RestoreUnreported(u64 id)
{
  return Rollback::Cow::Restore(
      id, [](u32, u32, const u8*, const u8*) { ADD_FAILURE() << "a page left out was reported"; },
      {}, {}, {.report_page = [](u32) { return false; }, .whole_page = {}});
}

// Restores with every kind of page filter, with RAM changed or unchanged since the newest snapshot,
// and with a mask that takes back only some byte ranges (as gameplay-only snapshots do) or all of
// RAM. Those bytes go back, the others stay, and exactly the pages asked for are reported.
void FilteredRestoresMatchFullCopies(bool regions, bool parallel)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  Rollback::Cow::SetGranuleSavesForTest(true);
  Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
  Rollback::Cow::SetParallelDiffPagesForTest(parallel ? 1 : 0);
  Common::ScopeGuard parallel_off([] { Rollback::Cow::SetParallelDiffPagesForTest(0); });
  EMM::InstallExceptionHandler();
  {
    CowMemory memory;
    ASSERT_TRUE(memory.Arm());
    const u32 page = static_cast<u32>(Rollback::Cow::PageSize());
    std::vector<u8> tracked(memory.Size(0) + memory.Size(1), regions ? 0 : 1);
    if (regions)
    {
      // Part of a granule, parts of two pages, whole pages, and the end of the second area.
      const std::vector<std::pair<u32, u32>> include{
          {page + 5, page + 9},
          {2 * page + 10, 3 * page + 100},
          {5 * page, 9 * page},
          {0x10000000u + 4 * page + 64, 0x10000000u + 7 * page + 1},
          {0x10000000u + 20 * page, 0x10000000u + 24 * page}};
      for (const auto& [start, end] : include)
      {
        for (u32 at = start; at < end; ++at)
          tracked[memory.Offset(at)] = 1;
      }
    }
    Rollback::Cow::RestoreMask mask;
    std::function<bool(u32)> whole_page;
    if (regions)
    {
      mask = [&](u32 physical) {
        u64 bits = 0;
        for (u32 i = 0; i < 64; ++i)
          bits |= u64{tracked[memory.Offset(physical) + i]} << i;
        return bits;
      };
      whole_page = [&](u32 physical) {
        const auto first = tracked.begin() + static_cast<std::ptrdiff_t>(memory.Offset(physical));
        return std::all_of(first, first + page, [](u8 in) { return in != 0; });
      };
    }

    std::mt19937 rng(23);
    std::vector<std::pair<u64, std::vector<u8>>> ring;
    int restores = 0;
    for (int step = 0; step < 600; ++step)
    {
      const int writes = static_cast<int>(rng() % 30);
      for (int w = 0; w < writes; ++w)
        memory.Write(rng);
      if (ring.size() == 6)
      {
        Rollback::Cow::Drop(ring.front().first);
        ring.erase(ring.begin());
      }
      ring.emplace_back(Rollback::Cow::Snapshot(), memory.Copy());
      if (rng() % 3 != 0)
        continue;

      const bool unchanged = rng() % 2 == 0;
      if (!unchanged)
      {
        for (int w = 0; w < 20; ++w)
          memory.Write(rng);
      }
      // Report no page, every second page, or (no filter) all of them.
      const u32 kind = rng() % 3;
      const auto wanted = [&](u32 physical) {
        return kind == 2 || (kind == 1 && (physical / page) % 2 == 1);
      };
      const std::size_t target = rng() % ring.size();
      const std::vector<u8> before = memory.Copy();
      std::vector<u8> reported(before.size(), 0);
      const auto changed = [&](u32 physical, u32 length, const u8* live, const u8* saved) {
        EXPECT_TRUE(wanted(physical)) << "step " << step;
        const std::size_t at = memory.Offset(physical);
        EXPECT_EQ(std::memcmp(live, &before[at], length), 0) << "step " << step;
        for (u32 i = 0; i < length; ++i)
        {
          EXPECT_EQ(saved[i], tracked[at + i] ? ring[target].second[at + i] : before[at + i]);
          reported[at + i] = 1;
        }
      };
      Rollback::Cow::RestoreHints hints;
      if (kind != 2)
        hints.report_page = wanted;
      // Without the page hint the mask is asked granule by granule.
      if (rng() % 2)
        hints.whole_page = whole_page;
      ASSERT_TRUE(Rollback::Cow::Restore(ring[target].first, changed, {}, mask, hints));
      ++restores;

      std::vector<u8> expected = before;
      for (std::size_t i = 0; i < expected.size(); ++i)
      {
        if (tracked[i])
          expected[i] = ring[target].second[i];
        const u32 physical = i < memory.Size(0) ?
                                 static_cast<u32>(i) :
                                 0x10000000u + static_cast<u32>(i - memory.Size(0));
        if (expected[i] != before[i] && wanted(physical) && !reported[i])
          ADD_FAILURE() << "step " << step << ": byte " << i << " changed unreported";
      }
      ASSERT_EQ(memory.Copy(), expected) << "step " << step << " kind " << kind;
      ring.resize(target + 1);
    }
    EXPECT_GT(restores, 100);
    Rollback::Cow::Disarm(&memory);
  }
  EMM::UninstallExceptionHandler();
}

// Dropping the newest snapshot leaves the one before it newest. What is saved after that (pages
// first written then, and hot pages' old bytes logged at the next snapshot) is newer than that
// snapshot's own saved pages, so a restore to it must still end with its own bytes. Also with
// every snapshot dropped, and with the shadow compares shared with helper threads.
void DropNewestKeepsRestoreOrder(bool parallel)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  Rollback::Cow::SetGranuleSavesForTest(true);
  Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
  Rollback::Cow::SetParallelDiffPagesForTest(parallel ? 1 : 0);
  Common::ScopeGuard parallel_off([] { Rollback::Cow::SetParallelDiffPagesForTest(0); });
  EMM::InstallExceptionHandler();
  {
    CowMemory memory;
    ASSERT_TRUE(memory.Arm());
    const std::size_t page = Rollback::Cow::PageSize();
    u8* const p = memory.View(0, 0) + 3 * page;

    // p's first write faults, so `first` saves its whole page; `second` makes p hot (its shadow
    // holds 1). With `second` dropped, the next snapshot logs p's old byte 1, newer than `first`'s.
    const u64 first = Rollback::Cow::Snapshot();
    const std::vector<u8> at_first = memory.Copy();
    const u64 hash_first = memory.Hash();
    p[0] = 1;
    const u64 second = Rollback::Cow::Snapshot();
    Rollback::Cow::Drop(second);
    p[0] = 2;
    Rollback::Cow::Snapshot();
    p[0] = 3;
    EXPECT_EQ(Rollback::Cow::Checksum(first), hash_first);
    ASSERT_TRUE(RestoreUnreported(first));
    EXPECT_EQ(memory.Copy(), at_first);

    // Every snapshot dropped: the hot pages' shadows still follow RAM, so the next snapshot's log
    // holds the bytes of its own moment.
    Rollback::Cow::Drop(first);
    p[0] = 4;
    const u64 only = Rollback::Cow::Snapshot();
    Rollback::Cow::Drop(only);
    p[0] = 5;
    const u64 after = Rollback::Cow::Snapshot();  // no log for p's old bytes
    const std::vector<u8> at_after = memory.Copy();
    p[0] = 6;
    Rollback::Cow::Snapshot();
    ASSERT_TRUE(Rollback::Cow::Restore(after, [](u32, u32, const u8*, const u8*) {}));
    EXPECT_EQ(memory.Copy(), at_after);

    // Random writes, snapshots, drops (the newest among them) and restores, against full copies.
    std::mt19937 rng(17);
    std::vector<std::pair<u64, std::vector<u8>>> ring;
    for (int step = 0; step < 400; ++step)
    {
      const int writes = static_cast<int>(rng() % 30);
      for (int w = 0; w < writes; ++w)
        memory.Write(rng);
      const u32 action = rng() % 8;
      if (action == 0 && !ring.empty())
      {
        Rollback::Cow::Drop(ring.back().first);
        ring.pop_back();
      }
      else if (action == 1 && ring.size() > 2)
      {
        const std::size_t middle = 1 + rng() % (ring.size() - 2);
        Rollback::Cow::Drop(ring[middle].first);
        ring.erase(ring.begin() + static_cast<std::ptrdiff_t>(middle));
      }
      else if (action == 2 && !ring.empty())
      {
        const std::size_t target = rng() % ring.size();
        for (const auto& [id, copy] : ring)
          ASSERT_EQ(Rollback::Cow::Checksum(id), Rollback::RamChecksum(
                                                     {copy.data(), memory.Size(0)},
                                                     {copy.data() + memory.Size(0), memory.Size(1)}))
              << "step " << step;
        if (step % 2)
          ASSERT_TRUE(RestoreUnreported(ring[target].first));
        else
          ASSERT_TRUE(Rollback::Cow::Restore(ring[target].first,
                                             [](u32, u32, const u8*, const u8*) {}));
        ASSERT_EQ(memory.Copy(), ring[target].second) << "step " << step;
        ring.resize(target + 1);
      }
      else
      {
        if (ring.size() == 6)
        {
          Rollback::Cow::Drop(ring.front().first);
          ring.erase(ring.begin());
        }
        ring.emplace_back(Rollback::Cow::Snapshot(), memory.Copy());
      }
    }

    Rollback::Cow::Disarm(&memory);
  }
  EMM::UninstallExceptionHandler();
}

// A mapping made anew at the same place (Dolphin does that on every change of the block address
// registers) is writable, though every page looks protected to the tracker. The next write through
// it must still be noticed, by a hot page as by a cold one, or a restore would miss it.
void SameMappingsMadeAnewAreProtectedAgain(bool granules)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  Rollback::Cow::SetGranuleSavesForTest(granules);
  Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
  EMM::InstallExceptionHandler();
  {
    CowMemory memory;
    ASSERT_TRUE(memory.Arm());
    const std::size_t page = Rollback::Cow::PageSize();
    u8* const hot = memory.View(0, 0) + 3 * page;
    u8* const cold = memory.View(1, 1) + 7 * page;
    const u64 first = Rollback::Cow::Snapshot();
    const std::vector<u8> at_first = memory.Copy();
    hot[0] = 1;
    const u64 second = Rollback::Cow::Snapshot();
    const std::vector<u8> at_second = memory.Copy();
    hot[0] = 2;  // before the change, seen only in the hot page's shadow

    const u64 remaps = Rollback::Cow::GetCounters().remaps;
    memory.MakeViewsWritable();
    Rollback::Cow::OnMappingsChanged(memory.Views());
    EXPECT_EQ(Rollback::Cow::GetCounters().remaps, remaps + 1);

    const u64 faults = Rollback::Cow::GetCounters().faults;
    cold[0] = 3;
    hot[100] = 4;
    EXPECT_EQ(Rollback::Cow::GetCounters().faults, faults + 2);
    const u64 third = Rollback::Cow::Snapshot();
    const std::vector<u8> at_third = memory.Copy();
    cold[0] = 5;
    hot[0] = 6;

    ASSERT_TRUE(RestoreUnreported(third));
    EXPECT_EQ(memory.Copy(), at_third);
    ASSERT_TRUE(RestoreUnreported(second));
    EXPECT_EQ(memory.Copy(), at_second);
    ASSERT_TRUE(RestoreUnreported(first));
    EXPECT_EQ(memory.Copy(), at_first);

    // Random writes, snapshots and restores with a change of mappings in between, any time.
    std::mt19937 rng(31);
    std::vector<std::pair<u64, std::vector<u8>>> ring;
    for (int step = 0; step < 400; ++step)
    {
      for (int w = static_cast<int>(rng() % 12); w > 0; --w)
        memory.Write(rng);
      const u32 action = rng() % 8;
      if (action == 0)
      {
        memory.MakeViewsWritable();
        Rollback::Cow::OnMappingsChanged(memory.Views());
      }
      else if (action == 1 && !ring.empty())
      {
        const std::size_t target = rng() % ring.size();
        ASSERT_TRUE(RestoreUnreported(ring[target].first));
        ASSERT_EQ(memory.Copy(), ring[target].second) << "step " << step;
        ring.resize(target + 1);
      }
      else
      {
        if (ring.size() == 6)
        {
          Rollback::Cow::Drop(ring.front().first);
          ring.erase(ring.begin());
        }
        ring.emplace_back(Rollback::Cow::Snapshot(), memory.Copy());
      }
    }
    Rollback::Cow::Disarm(&memory);
  }
  EMM::UninstallExceptionHandler();
}

// A snapshot kept while newer ones come and go takes over what theirs saved. The tracker folds
// that into one log now and then, which must change nothing: not for the kept snapshot, not for
// the ones around it, and not if the newest are dropped.
void KeptSnapshotSurvivesManyDrops(bool granules)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  Rollback::Cow::SetGranuleSavesForTest(granules);
  Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
  EMM::InstallExceptionHandler();
  {
    CowMemory memory;
    ASSERT_TRUE(memory.Arm());
    std::mt19937 rng(41);
    const u64 folded = Rollback::Cow::GetCounters().logs_folded;
    for (int round = 0; round < 6; ++round)
    {
      const u64 kept = Rollback::Cow::Snapshot();
      const std::vector<u8> at_kept = memory.Copy();
      const u64 hash_kept = memory.Hash();
      std::vector<std::pair<u64, std::vector<u8>>> newer;
      for (int step = 0; step < 120; ++step)
      {
        for (int w = static_cast<int>(rng() % 6); w > 0; --w)
          memory.Write(rng);
        newer.emplace_back(Rollback::Cow::Snapshot(), memory.Copy());
        if (newer.size() > 3)
        {
          // The oldest of them, or the newest.
          const std::size_t gone = rng() % 3 ? 0 : newer.size() - 1;
          Rollback::Cow::Drop(newer[gone].first);
          newer.erase(newer.begin() + static_cast<std::ptrdiff_t>(gone));
        }
        if (step % 20 == 19)
        {
          ASSERT_EQ(Rollback::Cow::Checksum(kept), hash_kept) << round << " step " << step;
        }
      }
      ASSERT_TRUE(RestoreUnreported(newer[1].first));
      ASSERT_EQ(memory.Copy(), newer[1].second) << "round " << round;
      ASSERT_TRUE(RestoreUnreported(kept));
      ASSERT_EQ(memory.Copy(), at_kept) << "round " << round;
      Rollback::Cow::Drop(kept);
    }
    EXPECT_GT(Rollback::Cow::GetCounters().logs_folded, folded + 6);
    Rollback::Cow::Disarm(&memory);
  }
  EMM::UninstallExceptionHandler();
}

TEST(OrcaCow, DropNewestKeepsRestoreOrder)
{
  DropNewestKeepsRestoreOrder(false);
}

TEST(OrcaCow, DropNewestKeepsRestoreOrderParallel)
{
  DropNewestKeepsRestoreOrder(true);
}

TEST(OrcaCow, FilteredRestoresMatchFullCopies)
{
  FilteredRestoresMatchFullCopies(false, false);
}

TEST(OrcaCow, FilteredRestoresMatchFullCopiesParallel)
{
  FilteredRestoresMatchFullCopies(false, true);
}

TEST(OrcaCow, MaskedRestoresMatchFullCopies)
{
  FilteredRestoresMatchFullCopies(true, false);
}

TEST(OrcaCow, MaskedRestoresMatchFullCopiesParallel)
{
  FilteredRestoresMatchFullCopies(true, true);
}

// A helper thread that is woken but gets no CPU (every core busy) must not hold up a save or a load.
std::atomic<bool> s_hold_helper{false};
std::atomic<int> s_helpers_held{0};
std::atomic<bool> s_hold_ran_out{false};

TEST(OrcaCow, SavesAndLoadsDoNotWaitForAHelperThatHasNotStarted)
{
  using namespace Rollback::Cow;
  using namespace std::chrono_literals;
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  s_helpers_held = 0;
  s_hold_ran_out = false;
  s_hold_helper = true;
  Common::ScopeGuard let_go([] { s_hold_helper = false; });
  const int helpers = SetDiffHelperHookForTest([] {
    if (!s_hold_helper)
      return;
    ++s_helpers_held;
    const auto end = std::chrono::steady_clock::now() + 5s;
    while (s_hold_helper && std::chrono::steady_clock::now() < end)
      std::this_thread::sleep_for(1ms);
    if (s_hold_helper)
      s_hold_ran_out = true;
  });
  Common::ScopeGuard hook_off([] { SetDiffHelperHookForTest(nullptr); });
  if (helpers == 0)
    GTEST_SKIP() << "no helper threads here (YG_COW_DIFF_THREADS)";
  SetGranuleSavesForTest(true);
  Common::ScopeGuard granules_off([] { SetGranuleSavesForTest(false); });
  SetParallelDiffPagesForTest(1);
  Common::ScopeGuard parallel_off([] { SetParallelDiffPagesForTest(0); });
  EMM::InstallExceptionHandler();
  Common::ScopeGuard uninstall([] { EMM::UninstallExceptionHandler(); });
  CowMemory memory;
  ASSERT_TRUE(memory.Arm());
  Common::ScopeGuard disarm([&] { Disarm(&memory); });

  std::mt19937 rng(29);
  const auto writes = [&] {
    for (int w = 0; w < 40; ++w)
      memory.Write(rng);
  };
  writes();
  for (int round = 0; round < 20 && !s_hold_ran_out; ++round)
  {
    const u64 first = Snapshot();
    const std::vector<u8> at_first = memory.Copy();
    writes();
    const u64 second = Snapshot();
    const std::vector<u8> at_second = memory.Copy();
    writes();
    int alongside = 0;
    ASSERT_TRUE(Restore(second, [](u32, u32, const u8*, const u8*) {}, [&] { ++alongside; }));
    EXPECT_EQ(memory.Copy(), at_second) << "round " << round;
    writes();
    ASSERT_TRUE(Restore(first, [](u32, u32, const u8*, const u8*) {}, [&] { ++alongside; }));
    EXPECT_EQ(memory.Copy(), at_first) << "round " << round;
    EXPECT_EQ(alongside, 2) << "round " << round;
    writes();
  }
  // All of that is over, and no helper has been let go yet.
  EXPECT_FALSE(s_hold_ran_out) << "a save or load waited for a helper that had not started";
  const auto end = std::chrono::steady_clock::now() + 5s;
  while (s_helpers_held == 0 && std::chrono::steady_clock::now() < end)
    std::this_thread::sleep_for(1ms);
  EXPECT_GT(s_helpers_held, 0) << "no helper was woken, so this tested nothing";
}

// Helpers that start at any moment: before, during and after the job they were woken for.
TEST(OrcaCow, HelpersThatWakeLateChangeNothing)
{
  const int helpers = Rollback::Cow::SetDiffHelperHookForTest([] {
    static std::atomic<u32> s_calls{0};
    const u32 wait = (s_calls.fetch_add(1) * 2654435761u) >> 24;  // 0 to 255
    const auto end = std::chrono::steady_clock::now() + std::chrono::microseconds(wait / 4);
    while (std::chrono::steady_clock::now() < end)
    {
    }
  });
  Common::ScopeGuard hook_off([] { Rollback::Cow::SetDiffHelperHookForTest(nullptr); });
  if (helpers == 0)
    GTEST_SKIP() << "no helper threads here (YG_COW_DIFF_THREADS)";
  DropNewestKeepsRestoreOrder(true);
  FilteredRestoresMatchFullCopies(false, true);
  FilteredRestoresMatchFullCopies(true, true);
}

// CPUs without AVX2 compare and copy pages with other code (SSE2).
TEST(OrcaCow, WithoutAVX2)
{
  if (!cpu_info.bAVX2)
    GTEST_SKIP() << "the other tests already run without AVX2 here";
  cpu_info.bAVX2 = false;
  Common::ScopeGuard avx2_on([] { cpu_info.bAVX2 = true; });
  WriteFaultsRestoreAndChecksum(true);
  FilteredRestoresMatchFullCopies(false, false);
  FilteredRestoresMatchFullCopies(true, false);
}

TEST(OrcaCow, SameMappingsMadeAnewAreProtectedAgain)
{
  SameMappingsMadeAnewAreProtectedAgain(false);
}

TEST(OrcaCow, GranuleSavesSameMappingsMadeAnewAreProtectedAgain)
{
  SameMappingsMadeAnewAreProtectedAgain(true);
}

TEST(OrcaCow, KeptSnapshotSurvivesManyDrops)
{
  KeptSnapshotSurvivesManyDrops(false);
}

TEST(OrcaCow, GranuleSavesKeptSnapshotSurvivesManyDrops)
{
  KeptSnapshotSurvivesManyDrops(true);
}

TEST(OrcaCow, RegionMasksIncludeBothBanksAndSubtractHolesLast)
{
  Rollback::RegionRing ring;
  ring.ClassifyForTest(128, 128, {{0x80000001, 100}, {0x80000000, 64}, {0x90000000, 128}},
                       {{0x8000003f, 2}, {0x90000040, 64}});
  EXPECT_EQ(ring.RestoreMaskForTest(0), (u64{1} << 63) - 1);
  EXPECT_EQ(ring.RestoreMaskForTest(64), (u64{1} << 37) - 2);
  EXPECT_EQ(ring.RestoreMaskForTest(0x10000000), ~u64{0});
  EXPECT_EQ(ring.RestoreMaskForTest(0x10000040), 0u);
  EXPECT_EQ(ring.RestoreMaskForTest(128), 0u);
  EXPECT_EQ(ring.PartialGranules().size(), 2u);
}

TEST(OrcaCow, SparseAreasMaskedRestore)
{
  using namespace Rollback::Cow;
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  EMM::InstallExceptionHandler();
  Common::ScopeGuard uninstall([] { EMM::UninstallExceptionHandler(); });
  CowMemory memory;
  const u32 page = static_cast<u32>(PageSize());
  std::vector<Area> areas;
  std::vector<View> views;
  // 38 one-page areas clipped from four mappings yield 76 protected ranges. Leave the
  // second page of each bank untracked to exercise host writes spanning a hole.
  for (int bank = 0; bank < 2; ++bank)
  {
    const u32 base = bank ? 0x10000000 : 0;
    const u32 size = static_cast<u32>(memory.Size(bank));
    for (u32 i = 0; i < size; i += page)
    {
      if (i != page)
        areas.push_back({memory.View(bank, 2) + i, base + i, page});
    }
    for (int v = 0; v < 2; ++v)
      views.push_back({memory.View(bank, v), base, size, true});
  }
  ASSERT_TRUE(Arm(&memory, areas, views));
  Common::ScopeGuard disarm([&] { Disarm(&memory); });
  u8* const ram = memory.View(0, 0);
  const u64 id = Snapshot();
  Core::DeclareAsCPUThread();
  Common::ScopeGuard undeclare([] { Core::UndeclareAsCPUThread(); });
  const u64 recorded = GetCounters().pages_recorded;
  PrepareHostWrite(ram + page, page);  // Exactly the untracked gap.
  EXPECT_EQ(GetCounters().pages_recorded, recorded);
  PrepareHostWrite(ram + 2 * page - 1, 2);  // Start in the gap, enter a protected page.
  EXPECT_EQ(GetCounters().pages_recorded, recorded + 1);
  PrepareHostWrite(ram, 3 * page);
  EXPECT_EQ(GetCounters().pages_recorded, recorded + 2);
  PrepareHostWrite(ram, page);  // Already open in this mapping.
  EXPECT_EQ(GetCounters().pages_recorded, recorded + 2);
  const u64 faults = GetCounters().faults;
  std::memset(ram, 0x55, 3 * page);
  EXPECT_EQ(GetCounters().faults, faults);
  memory.View(1, 1)[0] = 7;
  int calls = 0;
  ASSERT_TRUE(Restore(
      id,
      [&](u32, u32 length, const u8* live, const u8* saved) {
        ++calls;
        EXPECT_EQ(length, 64u);
        EXPECT_EQ(saved[0], 0);
        EXPECT_EQ(saved[1], live[1]);  // What CodeKeepCheck sees for the partial word.
      },
      {}, [page](u32 address) {
        return address == 0 || address == 2 * page || address == 0x10000000 ? u64{1} : u64{0};
      }));
  EXPECT_EQ(calls, 3);
  EXPECT_EQ(ram[0], 0);
  EXPECT_EQ(ram[1], 0x55);
  EXPECT_EQ(ram[page], 0x55);
  EXPECT_EQ(ram[2 * page], 0);
  EXPECT_EQ(memory.View(1, 0)[0], 0);
}

TEST(OrcaCow, IncrementalWholeRecoverySurvivesRegionLoss)
{
  using namespace Rollback::Cow;
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  EMM::InstallExceptionHandler();
  Common::ScopeGuard uninstall([] { EMM::UninstallExceptionHandler(); });
  CowMemory memory;
  const u32 page = static_cast<u32>(PageSize());
  const Area region[] = {{memory.View(0, 2), 0, page}, {memory.View(1, 2), 0x10000000, page}};
  ASSERT_TRUE(memory.Arm(region));
  Common::ScopeGuard disarm([&] { Disarm(&memory); });
  auto image = memory.Copy();
  auto mem1 = std::span(image).first(memory.Size(0));
  auto mem2 = std::span(image).subspan(memory.Size(0));
  EXPECT_FALSE(RefreshRecovery(&image, mem1, mem2));
  EXPECT_FALSE(RefreshRecovery(&memory, mem1, {}));
  const auto refresh = [&] {
    const auto copied = RefreshRecovery(&memory, mem1, mem2);
    EXPECT_EQ(image, memory.Copy());
    return copied;
  };
  EXPECT_EQ(refresh(), 0u);
  const u64 first = Snapshot();
  memory.View(0, 0)[0] = 1;
  memory.View(1, 1)[0] = 2;
  u8* const outside = memory.View(1, 0) + page;
  PrepareHostWrite(outside, page);
  *outside = 3;
  EXPECT_EQ(refresh(), 3 * page);
  Snapshot();
  // Already writable in these views. A second copy must still see the changes.
  memory.View(0, 0)[1] = 4;
  *outside = 5;
  EXPECT_EQ(refresh(), 2 * page);
  // Let the Region pages cool and the ordinary logs settle. Restore writes through
  // the private alias, bypassing the fault handler even on protected pages.
  for (int i = 0; i < 260; ++i)
  {
    const u64 id = Snapshot();
    Drop(id);
  }
  EXPECT_EQ(refresh(), 0u);
  ASSERT_TRUE(Restore(first, [](u32, u32, const u8*, const u8*) {}));
  EXPECT_EQ(*outside, 5);
  EXPECT_EQ(memory.View(0, 0)[0], 0);
  EXPECT_EQ(memory.View(1, 0)[0], 0);
  EXPECT_EQ(refresh(), 2 * page);
  *outside = 6;
  EXPECT_EQ(refresh(), page);
  const auto expected = memory.Copy();
  Disarm(&memory);
  *outside = 7;
  EXPECT_FALSE(RefreshRecovery(&memory, mem1, mem2));
  EXPECT_EQ(image, expected);
}

TEST(OrcaCow, ReprotectFailureInvalidatesAllSnapshots)
{
  using namespace Rollback::Cow;
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  EMM::InstallExceptionHandler();
  Common::ScopeGuard uninstall([] { EMM::UninstallExceptionHandler(); });
  CowMemory memory;
  const Area region[] = {{memory.View(0, 2), 0, static_cast<u32>(PageSize())}};
  for (bool restore : {false, true})
  {
    ASSERT_TRUE(memory.Arm(region));
    Common::ScopeGuard disarm([&] { Disarm(&memory); });
    const u64 id = Snapshot();
    ASSERT_NE(id, 0u);
    memory.View(0, 0)[0] = 1;
    FailNextReprotectForTest();
    if (restore)
      EXPECT_FALSE(Restore(id, [](u32, u32, const u8*, const u8*) {}));
    else
      EXPECT_EQ(Snapshot(), 0u);
    EXPECT_FALSE(IsArmedFor(&memory));
    EXPECT_FALSE(Has(id));
    auto image = memory.Copy();
    EXPECT_FALSE(RefreshRecovery(&memory, std::span(image).first(memory.Size(0)),
                                 std::span(image).subspan(memory.Size(0))));
    memory.View(0, 1)[0] = 0;  // The other view must be writable again too.
  }
}

// The tracker's buffer allocations fail from the n-th on, for every n until a run needs fewer. It
// refuses to start, or it works as ever, or it stops: then every snapshot is gone, RAM is writable
// and holds every write, and tracking can start again. It never goes on with a wrong snapshot.
void OutOfMemoryAtAnyPoint(bool granules, bool parallel)
{
  using namespace Rollback::Cow;
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  EMM::InstallExceptionHandler();
  Common::ScopeGuard uninstall([] { EMM::UninstallExceptionHandler(); });
  SetGranuleSavesForTest(granules);
  SetParallelDiffPagesForTest(parallel ? 1 : 0);
  Common::ScopeGuard defaults([] {
    SetAllocationLimitForTest(-1);
    SetParallelDiffPagesForTest(0);
    SetGranuleSavesForTest(false);
  });
  // The tracker gets page buffers 64 at a time, so a write only has to ask for memory in a bank
  // with more pages than that.
  CowMemory memory(48, 80);
  const auto hash_of = [&](const std::vector<u8>& ram) {
    const auto all = std::span(ram);
    return Rollback::RamChecksum(all.first(memory.Size(0)), all.subspan(memory.Size(0)));
  };
  int refused = 0;
  int lost_in_write = 0;
  int lost_in_snapshot = 0;
  bool survived = false;
  for (int allowed = 0; !survived; ++allowed)
  {
    ASSERT_LT(allowed, 1000);
    std::mt19937 rng(5);
    std::vector<u8> expected = memory.Copy();
    const auto write = [&] {
      const int a = static_cast<int>(rng() % 2);
      const std::size_t length = rng() % 2 ? 1 : 300;
      const std::size_t offset = rng() % (memory.Size(a) - length);
      const u8 value = static_cast<u8>(rng());
      std::memset(memory.View(a, static_cast<int>(rng() % 2)) + offset, value, length);
      std::memset(&expected[(a ? memory.Size(0) : 0) + offset], value, length);
    };
    // The first run keeps a spare buffer, so Arm has to allocate. The others leave it to faults.
    SetAllocationLimitForTest(allowed, allowed == 0 ? 1 : 0);
    const u64 folded_before = GetCounters().logs_folded;
    std::vector<std::pair<u64, std::vector<u8>>> ring;
    bool tracking = memory.Arm();
    if (!tracking)
      ++refused;
    for (int step = 0; tracking && step < 60; ++step)
    {
      if (step == 1)  // Right after the first snapshot, which protected every page.
      {
        std::memset(memory.View(1, 0), 77, memory.Size(1));
        std::fill(expected.begin() + memory.Size(0), expected.end(), u8{77});
      }
      for (int w = 0; w < 20; ++w)
        write();
      ASSERT_EQ(memory.Copy(), expected) << allowed << " allocations, step " << step;
      if (!IsArmedFor(&memory))
      {
        ++lost_in_write;
        tracking = false;
      }
      else if (step % 6 == 5)
      {
        const std::size_t target = rng() % ring.size();
        tracking = Restore(ring[target].first, [](u32, u32, const u8*, const u8*) {});
        expected = ring[target].second;
        ASSERT_EQ(memory.Copy(), expected) << allowed << " allocations, step " << step;
        if (tracking)
          ring.resize(target + 1);
      }
      else
      {
        const u64 id = Snapshot();
        ASSERT_EQ(memory.Copy(), expected) << allowed << " allocations, step " << step;
        if (id == 0)
        {
          ++lost_in_snapshot;
          tracking = false;
        }
        else
        {
          ring.emplace_back(id, expected);
          // Into the oldest, which collects the logs until they are folded.
          if (ring.size() > 3)
          {
            Drop(ring[1].first);
            ring.erase(ring.begin() + 1);
          }
          for (const auto& [held, ram] : ring)
            ASSERT_EQ(Checksum(held), hash_of(ram)) << allowed << " allocations, step " << step;
        }
      }
    }
    if (tracking)
    {
      survived = true;
      EXPECT_GT(GetCounters().logs_folded, folded_before);
    }
    else
    {
      EXPECT_FALSE(IsArmedFor(&memory));
      for (const auto& [held, ram] : ring)
        EXPECT_FALSE(Has(held));
    }
    for (int w = 0; w < 20; ++w)
      write();
    ASSERT_EQ(memory.Copy(), expected) << allowed << " allocations";
    Disarm(&memory);

    SetAllocationLimitForTest(-1);
    ASSERT_TRUE(memory.Arm());
    const u64 again = Snapshot();
    ASSERT_NE(again, 0u);
    const std::vector<u8> at_again = expected;
    write();
    ASSERT_TRUE(Restore(again, [](u32, u32, const u8*, const u8*) {}));
    ASSERT_EQ(memory.Copy(), at_again);
    Disarm(&memory);
  }
  EXPECT_GT(refused, 0);
  EXPECT_GT(lost_in_write, 0);
  EXPECT_GT(lost_in_snapshot, 0);
}

TEST(OrcaCow, OutOfMemoryAtAnyPoint)
{
  OutOfMemoryAtAnyPoint(false, false);
}

TEST(OrcaCow, GranuleSavesOutOfMemoryAtAnyPoint)
{
  OutOfMemoryAtAnyPoint(true, false);
}

TEST(OrcaCow, GranuleSavesOutOfMemoryAtAnyPointParallel)
{
  OutOfMemoryAtAnyPoint(true, true);
}

// Memory runs out in each place that saves a page's bytes: none of them goes on tracking.
TEST(OrcaCow, OutOfMemoryStopsTrackingEverywhere)
{
  using namespace Rollback::Cow;
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  EMM::InstallExceptionHandler();
  Common::ScopeGuard uninstall([] { EMM::UninstallExceptionHandler(); });
  SetGranuleSavesForTest(true);
  Common::ScopeGuard defaults([] {
    SetAllocationLimitForTest(-1);
    SetGranuleSavesForTest(false);
  });
  enum class In
  {
    Fault,
    FaultOnAnotherThread,
    HostWrite,
    Snapshot,
    Restore,
    MappingChange,
  };
  for (const In in : {In::Fault, In::FaultOnAnotherThread, In::HostWrite, In::Snapshot, In::Restore,
                      In::MappingChange})
  {
    SCOPED_TRACE(static_cast<int>(in));
    CowMemory memory;
    const std::size_t page = PageSize();
    const auto fill = [&](u8 value) {
      for (int a = 0; a < 2; ++a)
        std::memset(memory.View(a, 0), value, memory.Size(a));
    };
    const std::vector<u8> zero = memory.Copy();
    const auto filled = [&](u8 value) { return std::vector<u8>(zero.size(), value); };
    // Without spare page buffers, a page that is saved whole needs an allocation.
    SetAllocationLimitForTest(1 << 30, 0);
    ASSERT_TRUE(memory.Arm());
    if (in == In::MappingChange)
    {
      // Only pages written after a snapshot stay open at the next one, which gives them shadows.
      ASSERT_NE(Snapshot(), 0u);
      fill(1);
    }
    const u64 id = Snapshot();
    ASSERT_NE(id, 0u);
    std::vector<u8> expected = memory.Copy();
    if (in == In::Snapshot || in == In::Restore)
    {
      memory.View(1, 1)[page] = 9;
      if (in == In::Snapshot)
        expected[memory.Offset(0x10000000) + page] = 9;
    }
    SetAllocationLimitForTest(0);
    switch (in)
    {
    case In::Fault:
      fill(2);
      expected = filled(2);
      break;
    case In::FaultOnAnotherThread:
      std::thread([&] { fill(3); }).join();
      expected = filled(3);
      break;
    case In::HostWrite:
      PrepareHostWrite(memory.View(0, 1), 3 * page);
      std::memset(memory.View(0, 1), 4, 3 * page);
      std::fill_n(expected.begin(), 3 * page, u8{4});
      break;
    case In::Snapshot:
      EXPECT_EQ(Snapshot(), 0u);
      break;
    case In::Restore:
      EXPECT_FALSE(Restore(id, [](u32, u32, const u8*, const u8*) {}));
      break;
    case In::MappingChange:
      fill(5);  // More than a log's first buffer holds.
      expected = filled(5);
      OnMappingsChanged(memory.Views());
      break;
    }
    EXPECT_FALSE(Has(id));
    EXPECT_FALSE(IsArmedFor(&memory));
    EXPECT_EQ(memory.Copy(), expected);
    memory.View(0, 0)[0] = 6;  // Writable in both views, without a fault handler's help.
    memory.View(1, 1)[0] = 7;
    Disarm(&memory);
  }
}

// A set of granules covers pages of 4 KB to 16 KB. With others the tracker refuses, and the ring
// takes full copies.
TEST(OrcaCow, PagesAGranuleSetCannotCoverAreRefused)
{
  using namespace Rollback::Cow;
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  EMM::InstallExceptionHandler();
  Common::ScopeGuard uninstall([] { EMM::UninstallExceptionHandler(); });
  Common::ScopeGuard real_size([] { SetPageSizeForTest(0); });
  constexpr std::size_t LARGEST = 64 * 1024;
  static std::array<u8, 3 * LARGEST> buffer;
  const auto address = reinterpret_cast<std::uintptr_t>(buffer.data());
  u8* const ram = buffer.data() + (LARGEST - address % LARGEST) % LARGEST;
  const u32 size = 2 * LARGEST;
  const std::vector<Area> areas{{ram, 0, size}};
  const std::vector<View> views{{ram, 0, size, true}};
  for (const std::size_t page : {std::size_t{2 * 1024}, std::size_t{16 * 1024},
                                 std::size_t{32 * 1024}, LARGEST})
  {
    SetPageSizeForTest(page);
    EXPECT_EQ(Arm(ram, areas, views), page == 16 * 1024) << page;
    Disarm(ram);
  }
}

TEST(OrcaCow, WriteFaultsRestoreAndChecksum)
{
  WriteFaultsRestoreAndChecksum(false);
}

TEST(OrcaCow, RestoreSkipsWhatAlreadyMatches)
{
  RestoreSkipsWhatAlreadyMatches(false);
}

TEST(OrcaCow, GranuleSavesRestoreSkipsWhatAlreadyMatches)
{
  RestoreSkipsWhatAlreadyMatches(true);
}

// Granule saves: hot pages keep shadows and log only their changed granules.
TEST(OrcaCow, GranuleSavesWriteFaultsRestoreAndChecksum)
{
  WriteFaultsRestoreAndChecksum(true);
}

TEST(OrcaCow, WorkerChecksumMatchesTheSnapshotWhileRamMoves)
{
  WorkerChecksumMatchesTheSnapshotWhileRamMoves(false);
}

TEST(OrcaCow, GranuleSavesWorkerChecksumMatchesTheSnapshotWhileRamMoves)
{
  WorkerChecksumMatchesTheSnapshotWhileRamMoves(true);
}
}  // namespace
