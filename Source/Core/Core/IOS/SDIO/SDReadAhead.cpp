// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/IOS/SDIO/SDReadAhead.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <span>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "Common/IOFile.h"
#include "Common/ScopeGuard.h"

namespace IOS::HLE
{
// Pin the opened file, never look it up again by name. Neither backend moves stdio's cursor.
struct SDReadAhead::Reader
{
  u64 size = 0;
  Hook hook;

  bool Warm(u64 offset) const
  {
    // One fixed 256 KiB scratch buffer, even if eject leaves a read stalled indefinitely.
    // Only the worker touches it. A new image drops competing hints instead of queueing
    // another blocking read. The bytes are never examined or copied to guest memory.
    static constinit std::array<u8, WINDOW> buffer{};
    static constinit std::atomic_flag busy{};
    if (busy.test_and_set())
      return false;
    Common::ScopeGuard release([] { busy.clear(); });
    if (hook)
      hook(Stage::Read);
    return Read(offset, std::span(buffer).first(std::min<u64>(WINDOW, size - offset)));
  }

#ifdef _WIN32
  HANDLE handle = INVALID_HANDLE_VALUE;

  ~Reader()
  {
    if (handle != INVALID_HANDLE_VALUE)
      CloseHandle(handle);
  }

  bool Open(std::FILE* file)
  {
    const auto original = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file)));
    // An independent file pointer. A retiring hint must not deny writes or deletion after eject.
    constexpr DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    handle = ReOpenFile(original, GENERIC_READ, share, 0);
    return handle != INVALID_HANDLE_VALUE;
  }

  bool Read(u64 offset, std::span<u8> bytes) const
  {
    LARGE_INTEGER position;
    position.QuadPart = static_cast<LONGLONG>(offset);
    DWORD actual = 0;
    return SetFilePointerEx(handle, position, nullptr, FILE_BEGIN) &&
           ReadFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &actual, nullptr) &&
           actual == bytes.size();
  }
#else
  int fd = -1;

  ~Reader()
  {
    if (fd >= 0)
      close(fd);
  }

  bool Open(std::FILE* file)
  {
    fd = dup(fileno(file));
    return fd >= 0 && (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY;
  }

  bool Read(u64 offset, std::span<u8> bytes) const
  {
    return pread(fd, bytes.data(), bytes.size(), offset) == static_cast<ssize_t>(bytes.size());
  }
#endif
};

std::unique_ptr<SDReadAhead> SDReadAhead::Create(File::IOFile& card, bool allow_writes) noexcept
{
  if (allow_writes || !card)
    return {};
  return Start(card, {});
}

std::unique_ptr<SDReadAhead> SDReadAhead::Start(File::IOFile& card, Hook hook) noexcept
try
{
  const auto size = card.GetSizeOnDisk();
  if (!size || !*size)
    return {};
  if (hook)
    hook(Stage::Allocate);
  auto reader = std::make_unique<Reader>();
  if (!reader->Open(card.GetHandle()))
    return {};
  reader->size = *size;
  reader->hook = std::move(hook);
  auto worker = std::make_shared<Worker>();
  worker->reader = std::move(reader);
  auto result = std::unique_ptr<SDReadAhead>(new SDReadAhead(worker));
  if (worker->reader->hook)
    worker->reader->hook(Stage::Start);
  // The worker owns everything it can touch, including its handle. No pointer into the device,
  // the IOFile or guest memory survives close. Detach before publishing the first hint.
  std::thread thread(&Worker::Run, worker);
  try
  {
    thread.detach();
  }
  catch (...)
  {
    worker->Stop();
    thread.join();  // Startup only. There cannot be any queued or in-flight I/O yet.
    throw;
  }
  return result;
}
catch (...)
{
  // Avoid allocating a formatted message on the out-of-memory path.
  std::fputs("SD read-ahead disabled: could not allocate or start worker.\n", stderr);
  return {};
}

SDReadAhead::SDReadAhead(std::shared_ptr<Worker> worker) : m_worker(std::move(worker))
{
}

SDReadAhead::~SDReadAhead()
{
  m_worker->Stop();
}

void SDReadAhead::Worker::Stop()
{
  {
    std::lock_guard lock(mutex);
    stop = true;
  }
  wake.notify_one();
}

void SDReadAhead::Observe(u64 offset, u64 length)
{
  const u64 size = m_worker->reader->size;
  if (length == 0 || offset >= size || length > size - offset)
    return;

  const u64 end = offset + length;
  auto stream = std::ranges::find(m_stream_ends, offset);
  const bool sequential = offset != 0 && stream != m_stream_ends.end();
  if (sequential)
    *stream = end;
  else if (std::ranges::find(m_stream_ends, end) == m_stream_ends.end())
  {
    m_stream_ends[m_next_stream] = end;
    m_next_stream = (m_next_stream + 1) % m_stream_ends.size();
  }

  if (!sequential || end == size)
    return;

  // Refresh halfway through a window. Completed offsets are only hints to suppress duplicate
  // work. A stale hint or an evicted OS page just makes a future demand read slower.
  const auto covers = [end](std::optional<u64> start) {
    return start && *start <= end && end - *start < WINDOW / 2;
  };
  auto& worker = *m_worker;
  std::lock_guard lock(worker.mutex);
  if (!covers(worker.loading) && !covers(worker.pending) &&
      !std::ranges::any_of(worker.warmed, covers))
  {
    worker.pending = end;
    worker.wake.notify_one();
  }
}

void SDReadAhead::Worker::Run() noexcept
try
{
  std::unique_lock lock(mutex);
  for (;;)
  {
    wake.wait(lock, [this] { return stop || pending.has_value(); });
    if (stop)
      return;
    loading = std::exchange(pending, std::nullopt);
    const u64 offset = *loading;
    lock.unlock();
    const bool success = reader->Warm(offset);
    lock.lock();
    loading.reset();
    if (success)
    {
      std::rotate(warmed.begin(), warmed.end() - 1, warmed.end());
      warmed.front() = offset;
    }
  }
}
catch (...)
{
  std::fputs("SD read-ahead disabled: worker failed.\n", stderr);
}
}  // namespace IOS::HLE
