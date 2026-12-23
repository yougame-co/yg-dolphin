// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <memory>
#include <new>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#endif

#include <gtest/gtest.h>

#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Core/IOS/SDIO/SDReadAhead.h"

namespace IOS::HLE
{
class SDReadAheadTest : public testing::Test
{
protected:
  void SetUp() override
  {
    ASSERT_FALSE(dir.empty());
    bytes.resize(3 * 1024 * 1024);
    for (size_t i = 0; i < bytes.size(); ++i)
      bytes[i] = static_cast<u8>((i * 13) ^ (i >> 9) ^ (i >> 17));
    File::IOFile writer(path, "wb");
    ASSERT_TRUE(writer.WriteBytes(bytes.data(), bytes.size()));
    ASSERT_TRUE(writer.Close());
    ASSERT_TRUE(card.Open(path, "rb"));
    prefetch = SDReadAhead::Create(card, false);
    ASSERT_NE(prefetch, nullptr);
  }

  std::weak_ptr<void> WorkerRef() const { return prefetch->m_worker; }

  void WaitForExit(std::weak_ptr<void> worker)
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!worker.expired() && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    EXPECT_TRUE(worker.expired());
  }

  void StopAndDrain()
  {
    if (!prefetch)
      return;
    const auto worker = WorkerRef();
    prefetch.reset();
    WaitForExit(worker);
  }

  void TearDown() override
  {
    StopAndDrain();
    card.Close();
    if (!dir.empty())
      File::DeleteDirRecursively(dir);
  }

  using Stage = SDReadAhead::Stage;
  void Restart(SDReadAhead::Hook hook)
  {
    StopAndDrain();
    prefetch = SDReadAhead::Start(card, std::move(hook));
  }

  bool Warmed(u64 offset)
  {
    std::lock_guard lock(prefetch->m_worker->mutex);
    const auto& hints = prefetch->m_worker->warmed;
    return std::ranges::find(hints, std::optional<u64>(offset)) != hints.end();
  }

  bool WaitForWarm(u64 offset)
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!Warmed(offset))
    {
      if (std::chrono::steady_clock::now() >= deadline)
        return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  }

  bool Demand(u64 offset)
  {
    if (!card.Seek(offset, File::SeekOrigin::Begin) || !card.ReadBytes(sector.data(), sector.size()))
      return false;
    if (prefetch)
      prefetch->Observe(offset, sector.size());
    return true;
  }

  const std::string dir = File::CreateTempDir();
  const std::string path = dir + "/image";
  std::vector<u8> bytes;
  File::IOFile card;
  std::unique_ptr<SDReadAhead> prefetch;
  std::array<u8, 512> sector{};
};

TEST_F(SDReadAheadTest, AllocationFailureLeavesDemandUsable)
{
  Restart([](Stage stage) {
    if (stage == Stage::Allocate)
      throw std::bad_alloc();
  });
  EXPECT_EQ(prefetch, nullptr);
  EXPECT_TRUE(Demand(1024));
}

TEST_F(SDReadAheadTest, ThreadStartFailureLeavesDemandUsable)
{
  Restart([](Stage stage) {
    if (stage == Stage::Start)
      throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
  });
  EXPECT_EQ(prefetch, nullptr);
  EXPECT_TRUE(Demand(1024));
}

TEST_F(SDReadAheadTest, WorkerExceptionIsContained)
{
  auto entered = std::make_shared<std::promise<void>>();
  Restart([entered](Stage stage) {
    if (stage == Stage::Read)
    {
      entered->set_value();
      throw std::bad_alloc();
    }
  });
  ASSERT_NE(prefetch, nullptr);
  prefetch->Observe(0, 512);
  prefetch->Observe(512, 512);
  ASSERT_EQ(entered->get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);
  StopAndDrain();
  EXPECT_TRUE(Demand(1024));
}

TEST_F(SDReadAheadTest, CloseDoesNotWaitForBlockedRead)
{
  using namespace std::chrono_literals;
  auto entered = std::make_shared<std::promise<void>>();
  std::promise<void> unblock;
  Restart([entered, resume = unblock.get_future().share()](Stage stage) {
    if (stage == Stage::Read)
    {
      entered->set_value();
      resume.wait();
    }
  });
  ASSERT_NE(prefetch, nullptr);
  prefetch->Observe(0, 512);
  prefetch->Observe(512, 512);
  ASSERT_EQ(entered->get_future().wait_for(5s), std::future_status::ready);

  // Use a separate closer so a regression fails the test instead of wedging the suite.
  const auto worker = WorkerRef();
  auto closed = std::async(std::launch::async, [owner = std::move(prefetch)]() mutable {
    owner.reset();
  });
  EXPECT_EQ(closed.wait_for(1s), std::future_status::ready);
  EXPECT_TRUE(card.Close());
  unblock.set_value();
  closed.get();
  WaitForExit(worker);
}

TEST_F(SDReadAheadTest, SplitStreamAndRollbackKeepDemandBytesAndCursor)
{
  ASSERT_TRUE(card.Seek(123, File::SeekOrigin::Begin));
  prefetch->Observe(0, 31 * 512);
  prefetch->Observe(31 * 512, 512);
  ASSERT_TRUE(WaitForWarm(16384));
  EXPECT_EQ(card.Tell(), 123u);
  ASSERT_TRUE(Demand(16384));
  EXPECT_TRUE(std::equal(sector.begin(), sector.end(), bytes.begin() + 16384));
  const auto expected = sector;
  const auto cursor = card.Tell();
  sector.fill(0xff);
  ASSERT_TRUE(Demand(16384));
  EXPECT_EQ(sector, expected);
  prefetch.reset();
  sector.fill(0xff);
  ASSERT_TRUE(Demand(16384));
  EXPECT_EQ(sector, expected);
  EXPECT_EQ(card.Tell(), cursor);
}

TEST_F(SDReadAheadTest, RandomReadsDoNotTrainAStream)
{
  for (size_t offset : {1024, 400000, 0, 1700000, 8192})
    prefetch->Observe(offset, 512);
  EXPECT_FALSE(Warmed(1536));
}

TEST_F(SDReadAheadTest, DisabledForWritableOrClosedImages)
{
  StopAndDrain();
  ASSERT_TRUE(card.Open(path, "r+b"));
  EXPECT_EQ(SDReadAhead::Create(card, true), nullptr);
  EXPECT_EQ(SDReadAhead::Create(card, false), nullptr);
  card.Close();
  EXPECT_EQ(SDReadAhead::Create(card, false), nullptr);
}

TEST_F(SDReadAheadTest, InterleavedSequentialStreams)
{
  constexpr size_t other = 1024 * 1024;
  prefetch->Observe(0, 512);
  prefetch->Observe(other, 512);
  prefetch->Observe(512, 512);
  ASSERT_TRUE(WaitForWarm(1024));
  prefetch->Observe(other + 512, 512);
  ASSERT_TRUE(WaitForWarm(other + 1024));
  EXPECT_TRUE(Warmed(1024));
}

TEST_F(SDReadAheadTest, EvictsOldHints)
{
  for (size_t i = 0; i < 5; ++i)
  {
    const size_t base = i * 512 * 1024;
    prefetch->Observe(base, 512);
    prefetch->Observe(base + 512, 512);
    ASSERT_TRUE(WaitForWarm(base + 1024));
  }
  EXPECT_FALSE(Warmed(1024));
}

TEST_F(SDReadAheadTest, ShortFinalRangeAndInvalidRequests)
{
  const size_t end = bytes.size();
  prefetch->Observe(end - 1536, 512);
  prefetch->Observe(end - 1024, 512);
  ASSERT_TRUE(WaitForWarm(end - 512));
  prefetch->Observe(end - 511, 512);
  prefetch->Observe(UINT64_MAX, 512);
  prefetch->Observe(0, 0);
  ASSERT_TRUE(Demand(end - 512));
  EXPECT_TRUE(std::equal(sector.begin(), sector.end(), bytes.end() - 512));
}

TEST_F(SDReadAheadTest, ShutdownDropsPendingWorkAndReopenStartsCold)
{
  for (int i = 0; i < 12; ++i)
  {
    prefetch->Observe(0, 512);
    prefetch->Observe(512, 512);
    prefetch.reset();
    prefetch = SDReadAhead::Create(card, false);
    ASSERT_NE(prefetch, nullptr);
    EXPECT_FALSE(Warmed(1024));
  }
}

#ifndef _WIN32
TEST_F(SDReadAheadTest, DemandSeesExternalWriteAndTruncationAfterWarm)
{
  prefetch->Observe(0, 512);
  prefetch->Observe(512, 512);
  ASSERT_TRUE(WaitForWarm(1024));
  File::IOFile writer(path, "r+b");
  ASSERT_TRUE(writer.Seek(1024, File::SeekOrigin::Begin));
  sector.fill(0x5a);
  const auto changed = sector;
  ASSERT_TRUE(writer.WriteBytes(sector.data(), sector.size()));
  ASSERT_TRUE(writer.Close());
  sector.fill(0);
  ASSERT_TRUE(Demand(1024));
  EXPECT_EQ(sector, changed);
  ASSERT_TRUE(writer.Open(path, "wb"));
  ASSERT_TRUE(writer.Close());
  EXPECT_FALSE(Demand(65536));
  EXPECT_TRUE(std::feof(card.GetHandle()));
}
#else
TEST_F(SDReadAheadTest, DemandHonorsByteRangeLockAfterWarm)
{
  prefetch->Observe(0, 512);
  prefetch->Observe(512, 512);
  ASSERT_TRUE(WaitForWarm(1024));
  File::IOFile other(path, "rb");
  ASSERT_TRUE(other);
  const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(other.GetHandle())));
  ASSERT_TRUE(LockFile(handle, 1024, 0, 512, 0));
  EXPECT_FALSE(Demand(1024));
  EXPECT_TRUE(std::ferror(card.GetHandle()));
  EXPECT_TRUE(UnlockFile(handle, 1024, 0, 512, 0));
}
#endif
}  // namespace IOS::HLE
