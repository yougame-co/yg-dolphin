// The game's datagram channel: one section and two doorbells per run, plus the helper's own wake.
//   Windows: adopts only broker-created unnamed mapping/event handles valid in this process.
//   POSIX: adopts a parent-created, unlinked section and nonblocking anonymous pipe ends.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstddef>
#include "ring.hpp"
#include <string>

namespace yglink {
class Channel {
public:
  Channel();
  ~Channel();
  Channel(const Channel&) = delete;
  Channel& operator=(const Channel&) = delete;

  // POSIX test stand-in only. Windows requires adoption from the app broker.
  bool attach(long pid, const std::string& dir, std::string* error);
#ifdef _WIN32
  bool adopt(uint64_t section, uint64_t toApp, uint64_t toGame);
#else
  // Ownership transfers only on success. wait = g2h read; wake = h2g write.
  bool adopt(int section, int wait, int wake);
#endif
  bool dead() const { return dead_.load(); }
  // All helper accesses go through this boundary. The callback must be noexcept, contain only
  // bounded memory operations and have no automatic objects needing destruction (SIGBUS jumps).
  bool access(void (*operation)(uint8_t*, void*), void* context);
  bool read(size_t offset, void* data, size_t size);
  bool write(size_t offset, const void* data, size_t size);
  void store32(size_t offset, uint32_t value);
  void store8(size_t offset, uint8_t value);
  section::Pop pop(section::Reader&, uint16_t*, uint8_t*, uint16_t*);
  section::Push push(section::Writer&, uint16_t, const uint8_t*, uint16_t);
  section::Push state(section::Writer&);
  // The game's read count on the in ring (timing only). False when the section is gone.
  bool consumed(section::Writer&, uint32_t*);
  bool attached() const { return mem_ != nullptr; }
  uint8_t* mem() const { return mem_; }
  uint64_t sectionHandle = 0, toAppHandle = 0, toGameHandle = 0;

  void ringGame();  // the in ring has something new
  void wake();      // from any thread: the pump has work
  // Waits up to `ms` for the game's doorbell (when `game`) or a wake. Bit 1: the game rang; bit 2:
  // woken. Drains both.
  int wait(int ms, bool game);

private:
  uint8_t* mem_ = nullptr;
  std::atomic<bool> dead_{false};
#ifdef _WIN32
  void* section_ = nullptr;
  void* toApp_ = nullptr;
  void* toGame_ = nullptr;
  void* wake_ = nullptr;
#else
  int section_ = -1, toApp_ = -1, toGame_ = -1, wakeRead_ = -1, wakeWrite_ = -1;
#endif
};
}  // namespace yglink
