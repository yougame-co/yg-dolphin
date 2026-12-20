// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <map>
#include <random>
#include <span>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <cerrno>
#include <cstdio>

#include <unistd.h>
#endif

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

  bool Arm(std::span<const Rollback::Cow::Area> undo_areas = {})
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
    return Rollback::Cow::Arm(this, areas, views, undo_areas);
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
