// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <map>
#include <random>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <cerrno>
#include <cstdio>

#include <unistd.h>
#endif

#include <cstdlib>
#include <gtest/gtest.h>

#include "Common/CommonTypes.h"
#include "Common/MemArena.h"
#include "Common/ScopeGuard.h"
#include "Core/Core.h"
#include "Core/MemTools.h"
#include "Core/Rollback/Cow.h"
#include "Core/Rollback/RegionRing.h"
#include "Core/Rollback/Rollback.h"
#include "Core/Rollback/UndoLog.h"
#include "Core/Rollback/WriteMarks.h"

namespace
{
// ---- UndoLog over a fake memory, writes reported explicitly ----

constexpr std::size_t PAGE = 64;

struct FakeMemory
{
  explicit FakeMemory(std::size_t pages) : bytes(pages * PAGE), log(PAGE, pages) {}

  // What a fault handler does before the write lands.
  void Write(std::size_t page, std::size_t offset, u8 value)
  {
    log.Record(page, &bytes[page * PAGE]);
    bytes[page * PAGE + offset] = value;
  }

  // What a load does: pre-images back, then the log rewinds.
  void Restore(u64 id)
  {
    log.ForEachPreImage(id, [this](std::size_t page, const u8* data,
                                   const Rollback::UndoLog::Granules&) {
      std::memcpy(&bytes[page * PAGE], data, PAGE);
    });
    ASSERT_TRUE(log.RewindTo(id));
  }

  std::vector<u8> Rebuilt(u64 id) const
  {
    std::vector<u8> copy = bytes;
    log.ForEachPreImage(id, [&copy](std::size_t page, const u8* data,
                                    const Rollback::UndoLog::Granules&) {
      std::memcpy(&copy[page * PAGE], data, PAGE);
    });
    return copy;
  }

  std::vector<u8> bytes;
  Rollback::UndoLog log;
};

TEST(OrcaUndoLog, RestoresEverySnapshotNewestFirst)
{
  FakeMemory memory(8);
  std::map<u64, std::vector<u8>> expected;
  for (int s = 0; s < 4; ++s)
  {
    const u64 id = memory.log.Open();
    expected[id] = memory.bytes;
    // Overlapping writes: page 1 in every interval, others in some.
    memory.Write(1, static_cast<std::size_t>(s), static_cast<u8>(10 + s));
    memory.Write(static_cast<std::size_t>(2 + s), 0, static_cast<u8>(20 + s));
    memory.Write(1, 7, static_cast<u8>(30 + s));  // second write: no new record
  }
  EXPECT_EQ(memory.log.PagesHeld(), 8u);  // page 1 four times, pages 2-5 once
  for (const auto& [id, bytes] : expected)
    EXPECT_EQ(memory.Rebuilt(id), bytes) << "snapshot " << id;

  // Load the second snapshot: the two newer ones are dropped, its own log is empty again.
  const u64 second = std::next(expected.begin())->first;
  memory.Restore(second);
  EXPECT_EQ(memory.bytes, expected[second]);
  EXPECT_EQ(memory.log.SnapshotCount(), 2u);
  EXPECT_EQ(memory.log.Newest(), second);
  EXPECT_FALSE(memory.log.LoggedInNewest(1));
  EXPECT_EQ(memory.Rebuilt(expected.begin()->first), expected.begin()->second);

  // Writes after the load are recorded against it again.
  memory.Write(1, 0, 99);
  EXPECT_TRUE(memory.log.LoggedInNewest(1));
  memory.Restore(second);
  EXPECT_EQ(memory.bytes, expected[second]);
}

TEST(OrcaUndoLog, DropMergesIntoTheOlderSnapshot)
{
  FakeMemory memory(6);
  const u64 a = memory.log.Open();
  const std::vector<u8> at_a = memory.bytes;
  memory.Write(0, 0, 1);
  const u64 b = memory.log.Open();
  const std::vector<u8> at_b = memory.bytes;
  memory.Write(0, 1, 2);  // also in a's log: b's pre-image is dropped by the merge
  memory.Write(3, 0, 3);  // only in b's log: moves to a's
  const u64 c = memory.log.Open();
  const std::vector<u8> at_c = memory.bytes;
  memory.Write(3, 1, 4);
  memory.Write(5, 0, 5);

  memory.log.Drop(b);
  EXPECT_FALSE(memory.log.Has(b));
  EXPECT_EQ(memory.Rebuilt(a), at_a);
  EXPECT_EQ(memory.Rebuilt(c), at_c);

  // Dropping the newest: its pages now count as recorded in the one before.
  memory.log.Drop(c);
  EXPECT_EQ(memory.log.Newest(), a);
  EXPECT_TRUE(memory.log.LoggedInNewest(5));
  EXPECT_EQ(memory.Rebuilt(a), at_a);

  // Dropping the oldest throws its log away.
  const u64 d = memory.log.Open();
  const std::vector<u8> at_d = memory.bytes;
  memory.Write(4, 0, 6);
  memory.log.Drop(a);
  EXPECT_EQ(memory.log.SnapshotCount(), 1u);
  EXPECT_EQ(memory.Rebuilt(d), at_d);
  memory.Restore(d);
  EXPECT_EQ(memory.bytes, at_d);
}

// A ring's life, at random: saves, overwriting the oldest, re-saves, loads, against full copies.
TEST(OrcaUndoLog, RandomRingMatchesFullCopies)
{
  constexpr std::size_t PAGES = 32;
  constexpr std::size_t RING = 5;
  FakeMemory memory(PAGES);
  std::mt19937 rng(1234);
  std::vector<std::pair<u64, std::vector<u8>>> ring;  // oldest first
  for (int step = 0; step < 4000; ++step)
  {
    const int writes = static_cast<int>(rng() % 12);
    for (int w = 0; w < writes; ++w)
    {
      memory.Write(rng() % PAGES, rng() % PAGE, static_cast<u8>(rng()));
    }
    const u32 action = rng() % 10;
    if (action < 6 || ring.empty())
    {
      if (ring.size() == RING)
      {
        memory.log.Drop(ring.front().first);
        ring.erase(ring.begin());
      }
      ring.emplace_back(memory.log.Open(), memory.bytes);
    }
    else if (action < 7)
    {
      // Re-save the newest frame: drop it and save again.
      memory.log.Drop(ring.back().first);
      ring.pop_back();
      ring.emplace_back(memory.log.Open(), memory.bytes);
    }
    else
    {
      const std::size_t target = rng() % ring.size();
      memory.Restore(ring[target].first);
      ASSERT_EQ(memory.bytes, ring[target].second) << "step " << step;
      ring.resize(target + 1);
    }
    for (const auto& [id, bytes] : ring)
      ASSERT_EQ(memory.Rebuilt(id), bytes) << "step " << step << " snapshot " << id;
    ASSERT_EQ(memory.log.SnapshotCount(), ring.size());
  }
}

// Pages with granule entries, as granule saves make them: "hot" pages keep a shadow of what they
// held at the newest snapshot and log only their changed granules at the next one; the other
// pages log whole pre-images on their first write. A random ring of saves, drops and loads
// matches full copies, and so does what each snapshot rebuilds to.
struct ShadowMemory
{
  static constexpr std::size_t SPAGE = 4 * Rollback::UndoLog::GRANULE;
  static constexpr std::size_t G = Rollback::UndoLog::GRANULE;

  explicit ShadowMemory(std::size_t pages)
      : bytes(pages * SPAGE), shadow(pages), log(SPAGE, pages)
  {
  }

  bool Hot(std::size_t page) const { return page % 3 == 0; }

  void Write(std::size_t page, std::size_t offset, u8 value)
  {
    if (!Hot(page))
      log.Record(page, &bytes[page * SPAGE]);
    bytes[page * SPAGE + offset] = value;
  }

  void Finalize()
  {
    for (std::size_t page = 0; page < shadow.size(); ++page)
    {
      if (!Hot(page))
        continue;
      Rollback::UndoLog::Granules diff;
      for (std::size_t g = 0; g < SPAGE / G; ++g)
      {
        if (std::memcmp(&bytes[page * SPAGE + g * G], &shadow[page][g * G], G) != 0)
          diff.Add(g);
      }
      log.RecordGranules(page, shadow[page].data(), diff);
      std::memcpy(shadow[page].data(), &bytes[page * SPAGE], SPAGE);
    }
  }

  u64 Save()
  {
    Finalize();
    const u64 id = log.Open();
    for (std::size_t page = 0; page < shadow.size(); ++page)
    {
      if (Hot(page))
        std::memcpy(shadow[page].data(), &bytes[page * SPAGE], SPAGE);
    }
    return id;
  }

  void Restore(u64 id)
  {
    Finalize();
    log.ForEachPreImage(id, [this](std::size_t page, const u8* data,
                                   const Rollback::UndoLog::Granules& granules) {
      granules.ForEach([&](std::size_t g) {
        std::memcpy(&bytes[page * SPAGE + g * G], data + g * G, G);
        if (Hot(page))
          std::memcpy(&shadow[page][g * G], data + g * G, G);
      });
    });
    ASSERT_TRUE(log.RewindTo(id));
  }

  // Without catching up first: hot pages start from their shadows.
  std::vector<u8> Rebuilt(u64 id) const
  {
    std::vector<u8> copy = bytes;
    for (std::size_t page = 0; page < shadow.size(); ++page)
    {
      if (Hot(page))
        std::memcpy(&copy[page * SPAGE], shadow[page].data(), SPAGE);
    }
    log.ForEachPreImage(id, [&copy](std::size_t page, const u8* data,
                                    const Rollback::UndoLog::Granules& granules) {
      granules.ForEach(
          [&](std::size_t g) { std::memcpy(&copy[page * SPAGE + g * G], data + g * G, G); });
    });
    return copy;
  }

  std::vector<u8> bytes;
  std::vector<std::array<u8, SPAGE>> shadow;
  Rollback::UndoLog log;
};

TEST(OrcaUndoLog, GranuleEntriesMatchFullCopies)
{
  constexpr std::size_t PAGES = 24;
  constexpr std::size_t RING = 6;
  ShadowMemory memory(PAGES);
  for (auto& s : memory.shadow)
    s.fill(0);
  std::mt19937 rng(4321);
  std::vector<std::pair<u64, std::vector<u8>>> ring;  // oldest first
  for (int step = 0; step < 4000; ++step)
  {
    const int writes = static_cast<int>(rng() % 10);
    for (int w = 0; w < writes; ++w)
      memory.Write(rng() % PAGES, rng() % ShadowMemory::SPAGE, static_cast<u8>(rng()));
    const u32 action = rng() % 10;
    if (action < 6 || ring.empty())
    {
      if (ring.size() == RING)
      {
        memory.log.Drop(ring.front().first);
        ring.erase(ring.begin());
      }
      ring.emplace_back(memory.Save(), memory.bytes);
    }
    else if (action < 7)
    {
      // Drop the newest without catching up: its shadowed changes then belong to the one before.
      memory.log.Drop(ring.back().first);
      ring.pop_back();
      if (ring.empty())
        ring.emplace_back(memory.Save(), memory.bytes);
    }
    else if (action < 8 && ring.size() > 2)
    {
      // Drop one in the middle, so granule entries merge into an older log's.
      const std::size_t middle = 1 + rng() % (ring.size() - 2);
      memory.log.Drop(ring[middle].first);
      ring.erase(ring.begin() + static_cast<std::ptrdiff_t>(middle));
    }
    else
    {
      const std::size_t target = rng() % ring.size();
      memory.Restore(ring[target].first);
      ASSERT_EQ(memory.bytes, ring[target].second) << "step " << step;
      ring.resize(target + 1);
    }
    for (const auto& [id, bytes] : ring)
      ASSERT_EQ(memory.Rebuilt(id), bytes) << "step " << step << " snapshot " << id;
    ASSERT_EQ(memory.log.SnapshotCount(), ring.size());
  }
}

// ---- The tracker over real shared memory and real write faults ----

// Two areas (like MEM1 and MEM2), each mapped twice like Dolphin's RAM view and a fastmem view,
// plus the tracker's private aliases.
class CowMemory
{
public:
  CowMemory()
  {
    m_page = Rollback::Cow::PageSize();
    m_sizes = {16 * m_page, 24 * m_page};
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

  bool Arm()
  {
    const std::vector<Rollback::Cow::Area> areas{
        {m_views[0][2], 0, static_cast<u32>(m_sizes[0])},
        {m_views[1][2], 0x10000000, static_cast<u32>(m_sizes[1])}};
    std::vector<Rollback::Cow::View> views;
    for (int a = 0; a < 2; ++a)
    {
      for (int v = 0; v < 2; ++v)
        views.push_back({m_views[a][v], areas[a].physical_address, areas[a].size, true});
    }
    return Rollback::Cow::Arm(this, areas, views);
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
    constexpr std::size_t G = Rollback::UndoLog::GRANULE;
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
  namespace WM = Rollback::WriteMarks;
  WM::SetSupportedForTest(true);
  WM::SetModeForTest(1);
  Common::ScopeGuard reset_marks([] { WM::ResetSupportedForTest(); });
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
  ASSERT_TRUE(WM::Active());
  EXPECT_EQ(WM::Map()[WM::IndexOf(page)], 0);
  EXPECT_NE(WM::Map()[WM::IndexOf(2 * page)], 0);
  EXPECT_EQ(WM::Map()[WM::IndexOf(2 * page + 64)], 0);
  PrepareHostWrite(ram, 3 * page);
  EXPECT_NE(WM::Map()[WM::IndexOf(0)], 0);
  EXPECT_EQ(WM::Map()[WM::IndexOf(page)], 0);
  EXPECT_NE(WM::Map()[WM::IndexOf(2 * page + 64)], 0);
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

TEST(OrcaCow, ReprotectFailureInvalidatesAllSnapshots)
{
  using namespace Rollback::Cow;
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  EMM::InstallExceptionHandler();
  Common::ScopeGuard uninstall([] { EMM::UninstallExceptionHandler(); });
  CowMemory memory;
  for (bool restore : {false, true})
  {
    ASSERT_TRUE(memory.Arm());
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
    memory.View(0, 1)[0] = 0;  // The other view must be writable again too.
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

// Write marks (step 1, audit only): a range marks every granule it touches, and guest mirrors
// (0x80000000, 0xC0000000) land on the physical granule.
TEST(OrcaWriteMarks, MarkPhysicalCoversEveryGranuleOfTheRange)
{
  if (!Rollback::WriteMarks::Supported())
    GTEST_SKIP() << "write marks are off on this platform";
  Rollback::WriteMarks::Start();
  Common::ScopeGuard end([] { Rollback::WriteMarks::End(); });
  const u8* const map = Rollback::WriteMarks::Map();
  Rollback::WriteMarks::MarkPhysical(62, 4);  // straddles granules 0 and 1
  EXPECT_EQ(map[0], 1);
  EXPECT_EQ(map[1], 1);
  EXPECT_EQ(map[2], 0);
  Rollback::WriteMarks::MarkPhysical(0x80001000, 1);
  EXPECT_EQ(map[0x1000 >> 6], 1);
  Rollback::WriteMarks::MarkPhysical(0xD0000040, 64);  // MEM2 mirror, exactly one granule
  EXPECT_EQ(map[0x10000040 >> 6], 1);
  EXPECT_EQ(map[(0x10000040 >> 6) + 1], 0);
}

// The audit: a marked change counts as marked, an unmarked change on a hot (writable) page as
// missed (with its range, and the session's fallback flag), and a mark with no change as extra.
TEST(OrcaWriteMarks, AuditCountsMarkedMissedAndExtra)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  if (!Rollback::WriteMarks::Supported())
    GTEST_SKIP() << "write marks are off on this platform";
  Rollback::Cow::SetGranuleSavesForTest(true);
  Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
  // Step 1: every compared page is audited.
  Rollback::WriteMarks::SetModeForTest(1);
  Common::ScopeGuard mode_reset([] { Rollback::WriteMarks::ResetSupportedForTest(); });
  EMM::InstallExceptionHandler();
  {
    CowMemory memory;
    ASSERT_TRUE(memory.Arm());
    ASSERT_TRUE(Rollback::WriteMarks::Active());
    u8* const page0 = memory.View(0, 0);  // physical 0
    // Make the first page hot, with a shadow: stores (the first faults and heats the page) across a
    // few snapshots.
    for (int i = 1; i <= 3; ++i)
    {
      *reinterpret_cast<volatile u8*>(page0) = static_cast<u8>(i);
      Rollback::Cow::Snapshot();
    }
    const Rollback::WriteMarks::Stats before = Rollback::WriteMarks::GetStats();
    // A host write that announces itself: changed and marked.
    Rollback::Cow::PrepareHostWrite(page0 + 128, 8);
    std::memset(page0 + 128, 2, 8);
    // A store nobody marked, on the hot page (no fault): missed.
    *reinterpret_cast<volatile u8*>(page0 + 512) = 3;
    // A mark with no change behind it: extra.
    Rollback::WriteMarks::MarkPhysical(1024, 4);
    Rollback::Cow::Snapshot();
    const Rollback::WriteMarks::Stats after = Rollback::WriteMarks::GetStats();
    EXPECT_GT(after.pages_audited, before.pages_audited) << Rollback::WriteMarks::Summary();
    EXPECT_EQ(after.marked_changed - before.marked_changed, 1u);
    EXPECT_EQ(after.missed - before.missed, 1u);
    EXPECT_EQ(after.extra - before.extra, 1u);
    EXPECT_TRUE(after.fallback);
    const std::string summary = Rollback::WriteMarks::Summary();
    EXPECT_NE(summary.find("0x00000200-0x00000240"), std::string::npos) << summary;
    // The audit cleared what it looked at: a quiet frame finds nothing.
    Rollback::Cow::Snapshot();
    const Rollback::WriteMarks::Stats quiet = Rollback::WriteMarks::GetStats();
    EXPECT_EQ(quiet.missed, after.missed);
    EXPECT_EQ(quiet.extra, after.extra);
    Rollback::Cow::Disarm(&memory);
    EXPECT_FALSE(Rollback::WriteMarks::Active());
  }
  EMM::UninstallExceptionHandler();
}

// Write marks, step 2: a test session whose JIT code counts as compiled with marks, so marks drive
// its saves and loads. `every` is the rolling audit's N.
class MarksDrive
{
public:
  explicit MarksDrive(std::size_t every)
  {
    Rollback::Cow::SetGranuleSavesForTest(true);
    Rollback::WriteMarks::SetModeForTest(2);
    Rollback::WriteMarks::SetAuditEveryForTest(every);
    Rollback::WriteMarks::SetJitMarksForTest(true);
    EMM::InstallExceptionHandler();
  }
  ~MarksDrive()
  {
    EMM::UninstallExceptionHandler();
    Rollback::WriteMarks::SetJitMarksForTest(false);
    Rollback::WriteMarks::ResetSupportedForTest();
    Rollback::Cow::SetGranuleSavesForTest(false);
  }
};

// A host write that announces itself (marks, and opens protected pages), as a JIT store marks.
void MarkedWrite(u8* at, const void* data, std::size_t size)
{
  Rollback::Cow::PrepareHostWrite(at, size);
  std::memcpy(at, data, size);
}

// With every write marked, saves and loads driven by the marks give exactly what full copies hold,
// with or without the rolling audit, and the audit never misses.
void MarksDriveRestoresExactly(std::size_t every)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  if (!Rollback::WriteMarks::Supported())
    GTEST_SKIP() << "write marks are off on this platform";
  MarksDrive drive(every);
  CowMemory memory;
  ASSERT_TRUE(memory.Arm());
  ASSERT_TRUE(Rollback::WriteMarks::Driving());
  std::mt19937 rng(7);
  std::vector<std::pair<u64, std::vector<u8>>> ring;
  const auto write = [&] {
    const int a = static_cast<int>(rng() % 2);
    // Few pages, so most become hot and shadowed.
    const std::size_t span = std::min<std::size_t>(memory.Size(a), 6 * Rollback::Cow::PageSize());
    const std::size_t offset = rng() % span;
    u8 buffer[200];
    for (u8& b : buffer)
      b = static_cast<u8>(rng());
    const std::size_t length = std::min<std::size_t>(1 + rng() % sizeof(buffer), span - offset);
    MarkedWrite(memory.View(a, static_cast<int>(rng() % 2)) + offset, buffer, length);
  };
  for (int step = 0; step < 400; ++step)
  {
    const int writes = static_cast<int>(rng() % 30);
    for (int w = 0; w < writes; ++w)
      write();
    if (step % 5 == 4 && ring.size() > 1)
    {
      const std::size_t target = rng() % ring.size();
      ASSERT_TRUE(Rollback::Cow::Restore(ring[target].first,
                                         [](u32, u32, const u8*, const u8*) {}));
      ASSERT_EQ(memory.Copy(), ring[target].second) << "step " << step;
      ring.resize(target + 1);
      continue;
    }
    if (ring.size() == 6)
    {
      Rollback::Cow::Drop(ring.front().first);
      ring.erase(ring.begin());
    }
    ring.emplace_back(Rollback::Cow::Snapshot(), memory.Copy());
    ASSERT_EQ(Rollback::Cow::Checksum(ring.back().first), memory.Hash()) << "step " << step;
  }
  const Rollback::WriteMarks::Stats stats = Rollback::WriteMarks::GetStats();
  EXPECT_EQ(stats.missed, 0u) << Rollback::WriteMarks::Summary();
  EXPECT_FALSE(stats.fallback) << Rollback::WriteMarks::Summary();
  EXPECT_TRUE(Rollback::WriteMarks::Driving());
  if (every > 1)
    EXPECT_GT(stats.driven_pages, 0u) << Rollback::WriteMarks::Summary();
  EXPECT_GT(stats.pages_audited + stats.driven_pages, 0u) << Rollback::WriteMarks::Summary();
  Rollback::Cow::Disarm(&memory);
}

TEST(OrcaWriteMarks, MarksDriveSavesAndLoadsExactly)
{
  MarksDriveRestoresExactly(1u << 20);
}

TEST(OrcaWriteMarks, MarksDriveWithTheRollingAuditExactly)
{
  MarksDriveRestoresExactly(4);
}

// The same with the compares split between the caller and the helper threads.
TEST(OrcaWriteMarks, MarksDriveOnTheHelperThreadsExactly)
{
  Rollback::Cow::SetParallelDiffPagesForTest(1);
  Common::ScopeGuard parallel_off([] { Rollback::Cow::SetParallelDiffPagesForTest(0); });
  MarksDriveRestoresExactly(3);
}

// Hot page `page` of area 0 with a shadow: a few marked writes across snapshots.
u8* HeatPage(CowMemory& memory, std::size_t page)
{
  u8* const at = memory.View(0, 0) + page * Rollback::Cow::PageSize();
  for (u8 i = 1; i <= 3; ++i)
  {
    MarkedWrite(at, &i, 1);
    Rollback::Cow::Snapshot();
  }
  return at;
}

// The marks really drive: with no audit, a change nobody marked on a hot page is not seen (step 2
// relies on every writer marking; the audit below is what catches one that doesn't).
TEST(OrcaWriteMarks, MarksDriveAndAnUnmarkedChangeGoesUnseenWithoutTheAudit)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  if (!Rollback::WriteMarks::Supported())
    GTEST_SKIP() << "write marks are off on this platform";
  MarksDrive drive(1u << 20);
  CowMemory memory;
  ASSERT_TRUE(memory.Arm());
  u8* const page = HeatPage(memory, 3);
  const u64 before = Rollback::Cow::Snapshot();
  const std::vector<u8> saved = memory.Copy();
  const u8 marked = 0x55;
  MarkedWrite(page + 64, &marked, 1);
  *reinterpret_cast<volatile u8*>(page + 640) = 0x66;  // not marked
  ASSERT_TRUE(Rollback::Cow::Restore(before, [](u32, u32, const u8*, const u8*) {}));
  EXPECT_EQ(page[64], saved[memory.Offset(static_cast<u32>(3 * Rollback::Cow::PageSize() + 64))]);
  EXPECT_EQ(page[640], 0x66);
  EXPECT_TRUE(Rollback::WriteMarks::Driving());
  Rollback::Cow::Disarm(&memory);
}

// The rolling audit: a change nobody marked, on a page the audit compares in full, ends the marks
// for the session; that save already has it, and so do the saves and loads after it.
TEST(OrcaWriteMarks, TheAuditCatchesAnUnmarkedChangeAndTheSessionFallsBack)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  if (!Rollback::WriteMarks::Supported())
    GTEST_SKIP() << "write marks are off on this platform";
  MarksDrive drive(1);  // every page, every compare
  CowMemory memory;
  ASSERT_TRUE(memory.Arm());
  u8* const page = HeatPage(memory, 3);
  const u64 before = Rollback::Cow::Snapshot();
  const std::vector<u8> saved = memory.Copy();
  *reinterpret_cast<volatile u8*>(page + 640) = 0x66;  // not marked
  const u64 after = Rollback::Cow::Snapshot();
  EXPECT_FALSE(Rollback::WriteMarks::Driving());
  const Rollback::WriteMarks::Stats stats = Rollback::WriteMarks::GetStats();
  EXPECT_EQ(stats.missed, 1u) << Rollback::WriteMarks::Summary();
  EXPECT_TRUE(stats.fallback);
  // Full compares from here: another unmarked change is seen too.
  *reinterpret_cast<volatile u8*>(page + 1280) = 0x77;
  ASSERT_TRUE(Rollback::Cow::Restore(after, [](u32, u32, const u8*, const u8*) {}));
  EXPECT_EQ(page[1280], saved[memory.Offset(static_cast<u32>(3 * Rollback::Cow::PageSize() + 1280))]);
  EXPECT_EQ(page[640], 0x66);
  ASSERT_TRUE(Rollback::Cow::Restore(before, [](u32, u32, const u8*, const u8*) {}));
  EXPECT_EQ(memory.Copy(), saved);
  const std::string summary = Rollback::WriteMarks::Summary();
  EXPECT_NE(summary.find("fallback yes (full compare)"), std::string::npos) << summary;
  Rollback::Cow::Disarm(&memory);
}

// A miss on the audited page ends the marks for the whole compare: a page the marks would have
// answered (with its change unmarked too) is compared in full in that same save.
TEST(OrcaWriteMarks, AMissRedoesThatCompareInFull)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  if (!Rollback::WriteMarks::Supported())
    GTEST_SKIP() << "write marks are off on this platform";
  MarksDrive drive(2);  // even (page + compare) audited
  CowMemory memory;
  ASSERT_TRUE(memory.Arm());
  u8* const a = HeatPage(memory, 2);
  u8* const b = memory.View(0, 0) + 3 * Rollback::Cow::PageSize();
  for (u8 i = 1; i <= 3; ++i)
  {
    MarkedWrite(b, &i, 1);
    Rollback::Cow::Snapshot();
  }
  const u64 before = Rollback::Cow::Snapshot();
  const std::vector<u8> saved = memory.Copy();
  // Unmarked on both: whichever of pages 2 and 3 the audit compares in full misses.
  *reinterpret_cast<volatile u8*>(a + 640) = 0x66;
  *reinterpret_cast<volatile u8*>(b + 640) = 0x67;
  Rollback::Cow::Snapshot();
  EXPECT_FALSE(Rollback::WriteMarks::Driving());
  ASSERT_TRUE(Rollback::Cow::Restore(before, [](u32, u32, const u8*, const u8*) {}));
  EXPECT_EQ(memory.Copy(), saved);
  Rollback::Cow::Disarm(&memory);
}

// Page bytes: a range marks the 4 KB page bytes of every granule it marks (a straddle marks both
// pages), the JIT's address trick lands on the same byte, and clearing a page's marks clears its
// page bytes too.
TEST(OrcaWriteMarks, PageBytesFollowTheMarks)
{
  if (!Rollback::WriteMarks::Supported())
    GTEST_SKIP() << "write marks are off on this platform";
  namespace WM = Rollback::WriteMarks;
  WM::Start();
  Common::ScopeGuard end([] { WM::End(); });
  const u8* const pages = WM::PageMap();
  ASSERT_EQ(reinterpret_cast<uintptr_t>(WM::Map()) % 64, 0u);
  WM::MarkPhysical(0x2000 + 0xFFE, 4);  // straddles the 4 KB pages at 0x2000 and 0x3000
  EXPECT_EQ(pages[2], 1);
  EXPECT_EQ(pages[3], 1);
  EXPECT_EQ(pages[1], 0);
  EXPECT_EQ(pages[4], 0);
  WM::MarkPhysical(0xD0001040, 8);  // MEM2 mirror
  EXPECT_EQ(pages[WM::PageIndexOf(0x10001000)], 1);
  // The JIT's way: from a granule mark's address to its page byte's.
  for (const u32 physical : {0u, 0x3FC0u, 0x1234567u, 0x10001040u, 0x13FFFFC0u})
  {
    const uintptr_t mark = reinterpret_cast<uintptr_t>(WM::Map() + WM::IndexOf(physical));
    EXPECT_EQ((mark >> WM::GRANULE_SHIFT) + WM::PageBias(),
              reinterpret_cast<uintptr_t>(pages + WM::PageIndexOf(physical)))
        << std::hex << physical;
  }
  // Taking a page's bytes (a compare) clears them and says whether any was set.
  EXPECT_TRUE(WM::TakePageBytes(0x2000, 64));
  EXPECT_EQ(pages[2], 0);
  EXPECT_FALSE(WM::TakePageBytes(0x2000, 64));
  EXPECT_EQ(pages[3], 1);
  // A 16 KB page (256 granules) covers four page bytes.
  EXPECT_TRUE(WM::TakePageBytes(0x0, 256));
  EXPECT_EQ(pages[3], 0);
  WM::ClearPage(0x10001000, 64);
  EXPECT_EQ(pages[WM::PageIndexOf(0x10001000)], 0);
  EXPECT_EQ(WM::Map()[WM::IndexOf(0x10001040)], 0);
}

// Marks drive: a save reads the marks of only the hot pages written since the last save (their
// page byte set). A granule mark without its page byte is not even read.
TEST(OrcaWriteMarks, MarksDriveReadsOnlyWrittenPages)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  if (!Rollback::WriteMarks::Supported())
    GTEST_SKIP() << "write marks are off on this platform";
  MarksDrive drive(1u << 20);
  CowMemory memory;
  ASSERT_TRUE(memory.Arm());
  const std::size_t page_size = Rollback::Cow::PageSize();
  u8* const p1 = HeatPage(memory, 1);
  u8* const p2 = HeatPage(memory, 2);
  u8* const p3 = HeatPage(memory, 3);
  (void)p1;
  Rollback::Cow::Snapshot();  // nothing written since: no page read
  const u64 quiet = Rollback::Cow::GetCounters().pages_marked;
  Rollback::Cow::Snapshot();
  EXPECT_EQ(Rollback::Cow::GetCounters().pages_marked, quiet);
  const u64 before = Rollback::Cow::Snapshot();
  const std::vector<u8> saved = memory.Copy();
  const u8 value = 0x5A;
  MarkedWrite(p3 + 256, &value, 1);
  // Page 2 changes with a granule mark but no page byte: its marks are never read.
  p2[512] = 0x6B;
  Rollback::WriteMarks::Map()[Rollback::WriteMarks::IndexOf(static_cast<u32>(2 * page_size + 512))] =
      1;
  Rollback::Cow::Snapshot();
  EXPECT_EQ(Rollback::Cow::GetCounters().pages_marked, quiet + 1);
  ASSERT_TRUE(Rollback::Cow::Restore(before, [](u32, u32, const u8*, const u8*) {}));
  EXPECT_EQ(p3[256], saved[memory.Offset(static_cast<u32>(3 * page_size + 256))]);
  EXPECT_EQ(p2[512], 0x6B);  // unseen, as an unmarked change is without the audit
  EXPECT_TRUE(Rollback::WriteMarks::Driving());
  Rollback::Cow::Disarm(&memory);
}

// The mark sweep is spread: each snapshot sweeps one slice of each area, so a snapshot finds at
// most a slice's stray marks, and all of them are found within SWEEP_SLICES snapshots.
TEST(OrcaWriteMarks, TheSweepIsSpreadAcrossSnapshots)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  if (!Rollback::WriteMarks::Supported())
    GTEST_SKIP() << "write marks are off on this platform";
  namespace WM = Rollback::WriteMarks;
  MarksDrive drive(1u << 20);
  CowMemory memory;
  ASSERT_TRUE(memory.Arm());
  // One stray mark on every 4 KB of both areas (nothing written there, so no compare sees them).
  constexpr std::size_t K4 = std::size_t{1} << WM::MARK_PAGE_SHIFT;
  std::size_t strays = 0, most = 0;
  for (int a = 0; a < 2; ++a)
  {
    const u32 base = a == 0 ? 0u : 0x10000000u;
    const std::size_t pages = memory.Size(a) / K4;
    for (std::size_t p = 0; p < pages; ++p)
      WM::MarkPhysical(base + static_cast<u32>(p * K4 + 128), 1);
    strays += pages;
    most += (pages + WM::SWEEP_SLICES - 1) / WM::SWEEP_SLICES;
  }
  u64 last = WM::GetStats().stray;
  for (u64 i = 0; i < WM::SWEEP_SLICES; ++i)
  {
    Rollback::Cow::Snapshot();
    const u64 now = WM::GetStats().stray;
    EXPECT_LE(now - last, most) << "snapshot " << i;
    last = now;
  }
  EXPECT_EQ(last, strays) << WM::Summary();
  // Their page bytes went with them.
  for (int a = 0; a < 2; ++a)
  {
    const u32 base = a == 0 ? 0u : 0x10000000u;
    for (std::size_t p = 0; p < memory.Size(a) / K4; ++p)
      EXPECT_EQ(WM::PageMap()[WM::PageIndexOf(base + static_cast<u32>(p * K4))], 0) << a << " " << p;
  }
  Rollback::Cow::Disarm(&memory);
}

// Fused saves log exactly what the two-pass save (compare, then log and shadow) logs: the same
// entries, in the same order, with the same granules and bytes, snapshot after snapshot, through
// restores, on the helper threads, with marks driving and the audit's fallback in the middle, and
// with marks off.
struct LogRun
{
  std::vector<std::vector<Rollback::Cow::LogEntryForTest>> logs;
  std::vector<std::vector<u8>> memory;
  Rollback::WriteMarks::Stats stats;
};

LogRun RunForLogs(bool fused, bool marks)
{
  LogRun run;
  Rollback::Cow::SetFusedSavesForTest(fused);
  CowMemory memory;
  if (!memory.Arm())
  {
    ADD_FAILURE() << "arm";
    return run;
  }
  if (marks)
    EXPECT_TRUE(Rollback::WriteMarks::Driving());
  const std::size_t page_size = Rollback::Cow::PageSize();
  std::mt19937 rng(11);
  std::vector<u64> ring;
  const auto write = [&] {
    const int a = static_cast<int>(rng() % 2);
    const std::size_t span = std::min<std::size_t>(memory.Size(a), 8 * page_size);
    const std::size_t offset = rng() % span;
    u8 buffer[200];
    for (u8& b : buffer)
      b = static_cast<u8>(rng() % 4);  // small values: rewrites often leave bytes unchanged
    const std::size_t length = std::min<std::size_t>(1 + rng() % sizeof(buffer), span - offset);
    MarkedWrite(memory.View(a, static_cast<int>(rng() % 2)) + offset, buffer, length);
  };
  for (int step = 0; step < 300; ++step)
  {
    const int writes = static_cast<int>(rng() % 40);
    for (int w = 0; w < writes; ++w)
      write();
    if (marks && step == 150)
    {
      // Unmarked changes on two hot pages: the audit (every 2nd page) catches one and the session
      // falls back, redoing that save's compare in full.
      *reinterpret_cast<volatile u8*>(memory.View(0, 0) + 2 * page_size + 640) = 0xA1;
      *reinterpret_cast<volatile u8*>(memory.View(0, 0) + 3 * page_size + 640) = 0xA2;
    }
    if (step % 7 == 6 && ring.size() > 1)
    {
      const std::size_t target = rng() % ring.size();
      EXPECT_TRUE(Rollback::Cow::Restore(ring[target], [](u32, u32, const u8*, const u8*) {}));
      ring.resize(target + 1);
      run.memory.push_back(memory.Copy());
      continue;
    }
    if (ring.size() == 6)
    {
      Rollback::Cow::Drop(ring.front());
      ring.erase(ring.begin());
    }
    ring.push_back(Rollback::Cow::Snapshot());
    // The log the save just finished: the previous snapshot's.
    if (ring.size() > 1)
      run.logs.push_back(Rollback::Cow::LogEntriesForTest(ring[ring.size() - 2]));
    run.memory.push_back(memory.Copy());
  }
  run.stats = Rollback::WriteMarks::GetStats();
  Rollback::Cow::Disarm(&memory);
  return run;
}

void ExpectSameLogs(const LogRun& two_pass, const LogRun& one_pass)
{
  ASSERT_EQ(two_pass.logs.size(), one_pass.logs.size());
  std::size_t entries = 0;
  for (std::size_t i = 0; i < two_pass.logs.size(); ++i)
  {
    ASSERT_EQ(two_pass.logs[i].size(), one_pass.logs[i].size()) << "save " << i;
    for (std::size_t e = 0; e < two_pass.logs[i].size(); ++e)
      ASSERT_TRUE(two_pass.logs[i][e] == one_pass.logs[i][e]) << "save " << i << " entry " << e;
    entries += two_pass.logs[i].size();
  }
  EXPECT_GT(entries, 100u);
  EXPECT_EQ(two_pass.memory, one_pass.memory);
}

void FusedLogsMatchTwoPasses(bool marks, std::size_t parallel_pages)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  if (marks && !Rollback::WriteMarks::Supported())
    GTEST_SKIP() << "write marks are off on this platform";
  Rollback::Cow::SetParallelDiffPagesForTest(parallel_pages);
  Common::ScopeGuard parallel_off([] { Rollback::Cow::SetParallelDiffPagesForTest(0); });
  Common::ScopeGuard fused_on([] { Rollback::Cow::SetFusedSavesForTest(true); });
  LogRun two_pass, one_pass;
  if (marks)
  {
    MarksDrive drive(2);
    two_pass = RunForLogs(false, true);
    one_pass = RunForLogs(true, true);
  }
  else
  {
    Rollback::Cow::SetGranuleSavesForTest(true);
    Common::ScopeGuard granules_off([] { Rollback::Cow::SetGranuleSavesForTest(false); });
    EMM::InstallExceptionHandler();
    Common::ScopeGuard handler([] { EMM::UninstallExceptionHandler(); });
    two_pass = RunForLogs(false, false);
    one_pass = RunForLogs(true, false);
  }
  ExpectSameLogs(two_pass, one_pass);
  if (marks)
  {
    EXPECT_TRUE(one_pass.stats.fallback) << Rollback::WriteMarks::Summary();
    EXPECT_EQ(one_pass.stats.fallback, two_pass.stats.fallback);
    EXPECT_EQ(one_pass.stats.missed, two_pass.stats.missed);
    EXPECT_EQ(one_pass.stats.changed, two_pass.stats.changed);
    EXPECT_GT(one_pass.stats.driven_pages, 0u);
  }
}

TEST(OrcaCow, FusedSavesLogTheSameAsTwoPasses)
{
  FusedLogsMatchTwoPasses(false, 0);
}

TEST(OrcaCow, FusedSavesLogTheSameAsTwoPassesOnTheHelperThreads)
{
  FusedLogsMatchTwoPasses(false, 1);
}

TEST(OrcaWriteMarks, FusedSavesLogTheSameAsTwoPassesWithMarksDriving)
{
  FusedLogsMatchTwoPasses(true, 0);
}

TEST(OrcaWriteMarks, FusedSavesLogTheSameAsTwoPassesWithMarksOnTheHelperThreads)
{
  FusedLogsMatchTwoPasses(true, 1);
}

// Mark kinds (the YG_SNAPTIME=1 counter): a save classes each marked granule it compares by what
// wrote it (a value-changing store, same-value stores only, a host writer) and whether it changed.
TEST(OrcaWriteMarks, MarkKindsClassTheComparedGranules)
{
  if (!EMM::IsExceptionHandlerSupported())
    GTEST_SKIP() << "no fault handler on this platform";
  if (!Rollback::WriteMarks::Supported())
    GTEST_SKIP() << "write marks are off on this platform";
  namespace WM = Rollback::WriteMarks;
  MarksDrive drive(1u << 20);
  WM::SetCountKindsForTest(true);
  CowMemory memory;
  ASSERT_TRUE(memory.Arm());
  ASSERT_NE(WM::KindMap(), nullptr);
  const std::size_t page_size = Rollback::Cow::PageSize();
  // Pages 1-2 of area 0 hot, with shadows.
  for (u8 round = 1; round <= 3; ++round)
  {
    for (std::size_t p = 1; p <= 2; ++p)
      MarkedWrite(memory.View(0, 0) + p * page_size, &round, 1);
    Rollback::Cow::Snapshot();
  }
  // A store as the JIT and slow path note it: marked, and noted same or changing. Area 0 sits at
  // physical 0.
  const auto store = [&](std::size_t offset, u32 value) {
    u8* const at = memory.View(0, 0) + offset;
    const bool same = std::memcmp(at, &value, sizeof(value)) == 0;
    MarkedWrite(at, &value, sizeof(value));
    WM::NoteStoreKind(static_cast<u32>(offset), sizeof(value), same);
  };
  const std::size_t p1 = page_size, p2 = 2 * page_size;
  u32 old_a, old_b, old_d;
  std::memcpy(&old_a, memory.View(0, 0) + p1 + 64, 4);
  std::memcpy(&old_b, memory.View(0, 0) + p1 + 128, 4);
  std::memcpy(&old_d, memory.View(0, 0) + p2 + 320, 4);
  const WM::KindCounts before = WM::GetKindCounts();
  store(p1 + 64, old_a);                 // a: same-value store, unchanged
  store(p1 + 128, old_b + 1);            // b: changed, then restored
  store(p1 + 128, old_b);
  store(p2 + 192, 0xC0FFEEu);            // c: changed (assumes it held something else)
  MarkedWrite(memory.View(0, 0) + p2 + 320, &old_d, 4);  // d: host writer, unchanged
  Rollback::Cow::Snapshot();
  const WM::KindCounts after = WM::GetKindCounts();
  const auto delta = [&](int changed, std::size_t kind) {
    return after.n[changed][kind] - before.n[changed][kind];
  };
  EXPECT_EQ(delta(0, WM::CLASS_SAME), 1u);
  EXPECT_EQ(delta(0, WM::CLASS_CHANGING), 1u);
  EXPECT_EQ(delta(0, WM::CLASS_HOST), 1u);
  EXPECT_EQ(delta(1, WM::CLASS_CHANGING), 1u);
  // Every kind byte was cleared with its mark.
  for (std::size_t g = 0; g < 3 * page_size / 64; ++g)
    EXPECT_EQ(WM::KindMap()[g], 0) << g;
  Rollback::Cow::Disarm(&memory);
}
}  // namespace

// The shipped BO engine runs as measured with no tuning env: one compare helper at most.
TEST(OrcaCowDefaults, BoBuildsUseOneCompareHelperWithoutEnv)
{
#ifdef ORCA_BRAWL_ONLINE
  EXPECT_EQ(Rollback::Cow::DefaultDiffThreadsForTest(16), 1);
  EXPECT_EQ(Rollback::Cow::DefaultDiffThreadsForTest(4), 1);
#else
  EXPECT_EQ(Rollback::Cow::DefaultDiffThreadsForTest(16), 3);
#endif
  EXPECT_EQ(Rollback::Cow::DefaultDiffThreadsForTest(3), 0);
  const char* env = std::getenv("YG_COW_DIFF_THREADS");
  if (!env || !*env)
  {
    EXPECT_EQ(Rollback::Cow::DiffThreadsForTest(),
              Rollback::Cow::DefaultDiffThreadsForTest(std::thread::hardware_concurrency()));
  }
}

// BO builds run without write marks unless YG_WRITE_MARKS asks for them (WriteMarks.cpp EnvMode).
TEST(OrcaCowDefaults, BoBuildsHaveNoWriteMarksWithoutEnv)
{
  const char* env = std::getenv("YG_WRITE_MARKS");
  if (env && *env)
    GTEST_SKIP() << "YG_WRITE_MARKS is set";
  Rollback::WriteMarks::ResetSupportedForTest();
#ifdef ORCA_BRAWL_ONLINE
  EXPECT_FALSE(Rollback::WriteMarks::Supported());
#endif
}
