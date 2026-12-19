// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "Common/ChunkFile.h"
#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Core/IOS/FS/FileSystem.h"
#include "Core/IOS/FS/HostBackend/FS.h"
#include "Core/Rollback/Rollback.h"
#include "UICommon/UICommon.h"

// An Orca session's NAND: a write past what a Wii NAND holds fails as on a full NAND, and the
// rollback journal keeps at most JOURNAL_MAX_BYTES of destroyed contents.
namespace
{
using namespace IOS::HLE::FS;
constexpr Modes modes{Mode::ReadWrite, Mode::ReadWrite, Mode::ReadWrite};
// CLUSTER_SIZE is a u16, so its multiples are ints; the sizes here are u32.
constexpr u32 CLUSTER_BYTES = CLUSTER_SIZE;

class OrcaNandQuota : public testing::Test
{
protected:
  void SetUp() override
  {
    m_root = File::CreateTempDir();
    ASSERT_FALSE(m_root.empty());
    UICommon::SetUserDirectory(m_root);
  }
  void TearDown() override
  {
    m_fs.reset();
    File::DeleteDirRecursively(m_root);
  }
  void Make(u64 cluster_quota)
  {
    m_fs = std::make_unique<HostFileSystem>(m_root + "/nand", std::vector<NandRedirect>{},
                                            cluster_quota);
  }
  Result<u32> Write(const std::string& path, u32 offset, u32 size, u8 fill = 0x5A)
  {
    Result<FileHandle> file = m_fs->OpenFile(0, 0, path, Mode::ReadWrite);
    if (!file)
      return std::unexpected{file.error()};
    if (offset != 0 && !file->Seek(offset, SeekMode::Set))
      return std::unexpected{ResultCode::Invalid};
    const std::vector<u8> data(size, fill);
    const Result<size_t> written = file->Write(data.data(), data.size());
    if (!written)
      return std::unexpected{written.error()};
    return static_cast<u32>(*written);
  }
  u32 Size(const std::string& path)
  {
    const Result<Metadata> metadata = m_fs->GetMetadata(0, 0, path);
    return metadata ? metadata->size : 0xFFFFFFFF;
  }
  // A rollback snapshot of the NAND: only the journal mark and the handle table.
  std::vector<u8> Snapshot()
  {
    Rollback::SnapshotScope scope;
    std::vector<u8> buffer(4096);
    u8* ptr = buffer.data();
    PointerWrap p(&ptr, buffer.size(), PointerWrap::Mode::Write);
    m_fs->DoState(p);
    EXPECT_TRUE(p.IsWriteMode());
    buffer.resize(ptr - buffer.data());
    return buffer;
  }
  void Load(std::vector<u8> buffer)
  {
    Rollback::SnapshotScope scope;
    u8* ptr = buffer.data();
    PointerWrap p(&ptr, buffer.size(), PointerWrap::Mode::Read);
    m_fs->DoState(p);
    EXPECT_TRUE(p.IsReadMode());
  }

  std::string m_root;
  std::unique_ptr<HostFileSystem> m_fs;
};
}  // namespace

TEST_F(OrcaNandQuota, AWriteThatWouldOverfillTheNandFails)
{
  Make(4);  // 64 KiB
  ASSERT_EQ(m_fs->CreateDirectory(0, 0, "/tmp", 0, modes), ResultCode::Success);
  ASSERT_EQ(m_fs->CreateFile(0, 0, "/tmp/a", 0, modes), ResultCode::Success);
  ASSERT_EQ(m_fs->CreateFile(0, 0, "/tmp/b", 0, modes), ResultCode::Success);

  EXPECT_EQ(Write("/tmp/a", 0, 3 * CLUSTER_BYTES), 3 * CLUSTER_BYTES);
  // Rewriting what a file already holds needs no room.
  EXPECT_EQ(Write("/tmp/a", 100, 2 * CLUSTER_BYTES), 2 * CLUSTER_BYTES);
  // Two more clusters don't fit; the file keeps its size.
  EXPECT_EQ(Write("/tmp/b", 0, CLUSTER_BYTES + 1).error(), ResultCode::NoFreeSpace);
  EXPECT_EQ(Size("/tmp/b"), 0u);
  EXPECT_EQ(Write("/tmp/a", 3 * CLUSTER_BYTES, CLUSTER_BYTES + 1).error(), ResultCode::NoFreeSpace);
  EXPECT_EQ(Size("/tmp/a"), 3 * CLUSTER_BYTES);
  // One does.
  EXPECT_EQ(Write("/tmp/b", 0, CLUSTER_BYTES), CLUSTER_BYTES);
  EXPECT_EQ(Write("/tmp/b", CLUSTER_BYTES, 1).error(), ResultCode::NoFreeSpace);

  // Deleting frees its clusters.
  ASSERT_EQ(m_fs->Delete(0, 0, "/tmp/a"), ResultCode::Success);
  EXPECT_EQ(Write("/tmp/b", CLUSTER_BYTES, 3 * CLUSTER_BYTES), 3 * CLUSTER_BYTES);
  EXPECT_EQ(Size("/tmp/b"), 4 * CLUSTER_BYTES);
}

TEST_F(OrcaNandQuota, FilesAlreadyThereCount)
{
  Make(0);
  ASSERT_EQ(m_fs->CreateDirectory(0, 0, "/tmp", 0, modes), ResultCode::Success);
  ASSERT_EQ(m_fs->CreateFile(0, 0, "/tmp/a", 0, modes), ResultCode::Success);
  ASSERT_EQ(Write("/tmp/a", 0, 6 * CLUSTER_BYTES), 6 * CLUSTER_BYTES);
  m_fs.reset();

  // A session NAND seeded with more than the quota: nothing may grow, rewrites still work.
  Make(4);
  ASSERT_EQ(m_fs->CreateFile(0, 0, "/tmp/b", 0, modes), ResultCode::Success);
  EXPECT_EQ(Write("/tmp/b", 0, 1).error(), ResultCode::NoFreeSpace);
  EXPECT_EQ(Write("/tmp/a", 0, 6 * CLUSTER_BYTES), 6 * CLUSTER_BYTES);
}

TEST_F(OrcaNandQuota, NoQuotaOutsideASession)
{
  Make(0);
  ASSERT_EQ(m_fs->CreateDirectory(0, 0, "/tmp", 0, modes), ResultCode::Success);
  ASSERT_EQ(m_fs->CreateFile(0, 0, "/tmp/a", 0, modes), ResultCode::Success);
  EXPECT_EQ(Write("/tmp/a", 0, 64 * CLUSTER_BYTES), 64 * CLUSTER_BYTES);
}

TEST_F(OrcaNandQuota, RollingBackForgetsTheGrowth)
{
  Make(4);
  ASSERT_EQ(m_fs->CreateDirectory(0, 0, "/tmp", 0, modes), ResultCode::Success);
  ASSERT_EQ(m_fs->CreateFile(0, 0, "/tmp/a", 0, modes), ResultCode::Success);
  ASSERT_EQ(Write("/tmp/a", 0, CLUSTER_BYTES), CLUSTER_BYTES);
  const std::vector<u8> snapshot = Snapshot();
  ASSERT_EQ(Write("/tmp/a", CLUSTER_BYTES, 3 * CLUSTER_BYTES), 3 * CLUSTER_BYTES);
  EXPECT_EQ(Write("/tmp/a", 4 * CLUSTER_BYTES, 1).error(), ResultCode::NoFreeSpace);
  Load(snapshot);
  EXPECT_FALSE(m_fs->TakeJournalError());
  EXPECT_EQ(Size("/tmp/a"), CLUSTER_BYTES);
  // The undone clusters are free again, exactly as on the run that never wrote them.
  EXPECT_EQ(Write("/tmp/a", CLUSTER_BYTES, 3 * CLUSTER_BYTES), 3 * CLUSTER_BYTES);
  EXPECT_EQ(Write("/tmp/a", 4 * CLUSTER_BYTES, 1).error(), ResultCode::NoFreeSpace);
}

TEST_F(OrcaNandQuota, TheJournalKeepsBoundedBytes)
{
  Make(0);
  constexpr u32 MIB = 1 << 20;
  ASSERT_EQ(m_fs->CreateDirectory(0, 0, "/tmp", 0, modes), ResultCode::Success);
  ASSERT_EQ(m_fs->CreateFile(0, 0, "/tmp/a", 0, modes), ResultCode::Success);
  ASSERT_EQ(Write("/tmp/a", 0, MIB, 0x11), MIB);

  // Within the cap: undone exactly.
  std::vector<u8> snapshot = Snapshot();
  ASSERT_EQ(Write("/tmp/a", 0, MIB, 0x22), MIB);
  EXPECT_EQ(m_fs->JournalBytes(), MIB);
  Load(snapshot);
  EXPECT_FALSE(m_fs->TakeJournalError());
  EXPECT_EQ(m_fs->JournalBytes(), 0u);
  {
    Result<FileHandle> file = m_fs->OpenFile(0, 0, "/tmp/a", Mode::Read);
    ASSERT_TRUE(file.has_value());
    std::array<u8, 4> head{};
    ASSERT_TRUE(file->Read(head.data(), head.size()).has_value());
    EXPECT_EQ(head[0], 0x11);
  }

  // Past it: memory stays bounded and the rollback across it fails instead of restoring garbage.
  snapshot = Snapshot();
  const u32 rewrites = HostFileSystem::JOURNAL_MAX_BYTES / MIB + 2;
  for (u32 i = 0; i < rewrites; ++i)
    ASSERT_EQ(Write("/tmp/a", 0, MIB, static_cast<u8>(i)), MIB);
  EXPECT_LE(m_fs->JournalBytes(), HostFileSystem::JOURNAL_MAX_BYTES);
  Load(snapshot);
  EXPECT_TRUE(m_fs->TakeJournalError());

  // Once the ring has forgotten the snapshots before them, a later snapshot's rollback works.
  snapshot = Snapshot();
  for (u32 i = 0; i < rewrites; ++i)
    ASSERT_EQ(Write("/tmp/a", 0, MIB, static_cast<u8>(i)), MIB);
  const std::vector<u8> later = Snapshot();
  m_fs->JournalTrim(m_fs->LastJournalMark());
  EXPECT_EQ(m_fs->JournalBytes(), 0u);
  ASSERT_EQ(Write("/tmp/a", 0, 16, 0x33), 16u);
  Load(later);
  EXPECT_FALSE(m_fs->TakeJournalError());
}

// A loading game: many small overlapping writes a frame through handles that stay open, across two
// files, some of it growing them, with a file created, moved and deleted in between.
TEST_F(OrcaNandQuota, ManySmallWritesAreUndoneExactly)
{
  Make(0);
  ASSERT_EQ(m_fs->CreateDirectory(0, 0, "/tmp", 0, modes), ResultCode::Success);
  ASSERT_EQ(m_fs->CreateDirectory(0, 0, "/tmp/dir", 0, modes), ResultCode::Success);
  for (const char* path : {"/tmp/a", "/tmp/b", "/tmp/old"})
  {
    ASSERT_EQ(m_fs->CreateFile(0, 0, path, 0, modes), ResultCode::Success);
    ASSERT_EQ(Write(path, 0, 2 * CLUSTER_BYTES, 0x11), 2 * CLUSTER_BYTES);
  }
  Result<FileHandle> a = m_fs->OpenFile(0, 0, "/tmp/a", Mode::ReadWrite);
  Result<FileHandle> b = m_fs->OpenFile(0, 0, "/tmp/b", Mode::ReadWrite);
  ASSERT_TRUE(a.has_value() && b.has_value());

  const auto contents = [&](const FileHandle& file) {
    EXPECT_TRUE(file.Seek(0, SeekMode::Set).has_value());
    std::vector<u8> bytes(file.GetStatus()->size);
    EXPECT_EQ(file.Read(bytes.data(), bytes.size()).value_or(0), bytes.size());
    return bytes;
  };
  // One frame's changes. Each write is followed by a read across it, so a stale byte shows up.
  const auto frame = [&](u32 seed) {
    std::vector<u8> seen;
    u32 random = seed;
    for (u32 i = 0; i < 150; ++i)
    {
      random = random * 1664525 + 1013904223;
      const FileHandle& file = (random >> 8) % 3 == 0 ? *b : *a;
      const u32 offset = (random >> 12) % (file.GetStatus()->size);
      std::vector<u8> data(1 + (random >> 20) % 700, static_cast<u8>(random >> 24));
      EXPECT_TRUE(file.Seek(offset, SeekMode::Set).has_value());
      EXPECT_EQ(file.Write(data.data(), data.size()).value_or(0), data.size());
      EXPECT_TRUE(file.Seek(offset / 2, SeekMode::Set).has_value());
      const std::size_t read = file.Read(data.data(), data.size()).value_or(0);
      seen.insert(seen.end(), data.begin(), data.begin() + read);
      if (i == 50)
      {
        EXPECT_EQ(m_fs->CreateFile(0, 0, "/tmp/new", 0, modes), ResultCode::Success);
        EXPECT_EQ(Write("/tmp/new", 0, 300, 0x77), 300u);
        EXPECT_EQ(m_fs->Rename(0, 0, "/tmp/old", "/tmp/dir/old"), ResultCode::Success);
        EXPECT_EQ(Write("/tmp/dir/old", 10, 300, 0x66), 300u);
      }
      if (i == 100)
      {
        EXPECT_EQ(m_fs->Delete(0, 0, "/tmp/new"), ResultCode::Success);
        EXPECT_EQ(m_fs->Rename(0, 0, "/tmp/dir/old", "/tmp/old"), ResultCode::Success);
      }
    }
    return seen;
  };

  frame(1);
  const std::vector<u8> a_before = contents(*a), b_before = contents(*b);
  const std::vector<u8> snapshot = Snapshot();
  const std::vector<u8> first_run = frame(2);
  const std::vector<u8> a_after = contents(*a), b_after = contents(*b);
  EXPECT_NE(a_before, a_after);

  for (int pass = 0; pass < 3; ++pass)
  {
    Load(snapshot);
    EXPECT_FALSE(m_fs->TakeJournalError());
    EXPECT_EQ(contents(*a), a_before);
    EXPECT_EQ(contents(*b), b_before);
    EXPECT_EQ(Size("/tmp/new"), 0xFFFFFFFF);
    EXPECT_EQ(Size("/tmp/old"), 2 * CLUSTER_BYTES);
    // The re-run reads and leaves what the first run did.
    EXPECT_EQ(frame(2), first_run);
    EXPECT_EQ(contents(*a), a_after);
    EXPECT_EQ(contents(*b), b_after);
  }
}
