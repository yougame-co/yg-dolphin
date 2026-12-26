// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

#include "Common/CommonTypes.h"

namespace File
{
class IOFile;
}

namespace IOS::HLE
{
// Host-only, one per open read-only image. Never owns or touches guest memory on the worker.
class SDReadAhead final
{
public:
  static std::unique_ptr<SDReadAhead> Create(File::IOFile& card, bool allow_writes) noexcept;
  ~SDReadAhead();

  // Only successful demand reads train the predictor. No guest buffer crosses this API.
  void Observe(u64 offset, u64 length);

private:
  friend class SDReadAheadTest;
  // Per-instance fault injection for the worker tests.
  enum class Stage
  {
    Allocate,
    Start,
    Read
  };
  using Hook = std::function<void(Stage)>;
  static std::unique_ptr<SDReadAhead> Start(File::IOFile& card, Hook hook) noexcept;

  struct Reader;
  struct Worker
  {
    void Run() noexcept;
    void Stop();
    std::unique_ptr<Reader> reader;
    std::mutex mutex;
    std::condition_variable wake;
    bool stop = false;
    std::optional<u64> pending;
    std::optional<u64> loading;
    std::array<std::optional<u64>, 4> warmed{};
  };

  explicit SDReadAhead(std::shared_ptr<Worker> worker);
  static constexpr size_t WINDOW = 256 * 1024;

  std::shared_ptr<Worker> m_worker;
  // Keep a few independent streams (e.g. file data interspersed with FAT sectors).
  std::array<u64, 4> m_stream_ends{};
  size_t m_next_stream = 0;
};
}  // namespace IOS::HLE
