// The section shared with the game (docs/NATIVE_NET_DIRECT.md, "The datagram channel"). The game is
// untrusted and can write any byte of it at any time, so the helper:
//   - keeps its own ring counters privately and only ever reads the game's counter;
//   - copies a slot's header once into private memory, checks it, then copies the payload;
//   - never reads back a header field it wrote.
// Little-endian, naturally aligned u32 counters.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace yglink::section {
constexpr uint32_t VERSION = 1, SLOTS = 256, STRIDE = 1280, MAX_DATAGRAM = 1200;
constexpr uint32_t RING_HEADER = 128;  // head (writer) at 0, tail (reader) at 64
constexpr uint32_t RING_BYTES = RING_HEADER + SLOTS * STRIDE;
constexpr uint32_t OUT_RING = 128;  // game -> helper
constexpr uint32_t IN_RING = OUT_RING + RING_BYTES;  // helper -> game
constexpr uint32_t SIZE = IN_RING + RING_BYTES;
constexpr uint32_t OFF_CLOSED = 28, OFF_LINK_ID = 32, OFF_LINK_STATE = 38;
// Additive to the v1 table: each header slot's virtual IPv4 (4 bytes in address order) and port,
// the stable fake address the game hands ENet for that link. Never a real address.
constexpr uint32_t OFF_FAKE_IP = 44, OFF_FAKE_PORT = 56, OFF_DROPPED = 64;
constexpr int HEADER_LINKS = 3;
enum Drop { RATE, TOO_LARGE, NO_LINK, NOT_UP, RING_FULL, AUTH, REPLAY, CORRUPT, DROP_REASONS };
enum LinkState : uint8_t { FREE = 0, CONNECTING = 1, UP = 2, CLOSED = 3 };

inline void put16le(uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
inline void put32le(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }
inline uint16_t get16le(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }

inline uint32_t load_acquire(const uint8_t* p) {
#if defined(_MSC_VER)
  return uint32_t(_InterlockedOr(reinterpret_cast<volatile long*>(const_cast<uint8_t*>(p)), 0));
#else
  return __atomic_load_n(reinterpret_cast<const uint32_t*>(p), __ATOMIC_ACQUIRE);
#endif
}
inline void store_release(uint8_t* p, uint32_t v) {
#if defined(_MSC_VER)
  _InterlockedExchange(reinterpret_cast<volatile long*>(p), long(v));
#else
  __atomic_store_n(reinterpret_cast<uint32_t*>(p), v, __ATOMIC_RELEASE);
#endif
}
inline void store_byte(uint8_t* p, uint8_t v) {
#if defined(_MSC_VER)
  _InterlockedExchange8(reinterpret_cast<volatile char*>(p), char(v));
#else
  __atomic_store_n(p, v, __ATOMIC_RELEASE);
#endif
}

// Writes a fresh header (the section is zeroed): no links, empty rings, nothing dropped.
inline void init(uint8_t* m) {
  std::memset(m, 0, RING_HEADER);
  std::memcpy(m, "YGDL", 4);
  put32le(m + 4, VERSION);
  put32le(m + 8, SLOTS);
  put32le(m + 12, STRIDE);
  put32le(m + 16, MAX_DATAGRAM);
  put32le(m + 20, OUT_RING);
  put32le(m + 24, IN_RING);
}

enum class Pop { Empty, Ok, TooLarge, Corrupt };
// The helper's end of the out ring.
struct Reader {
  uint8_t* ring = nullptr;
  uint32_t tail = 0;  // private: never read back from shared memory
  // Copies the next slot into private memory and releases it. Corrupt: the game's head is more than
  // SLOTS ahead (or behind) of what this side consumed; the slot is not touched.
  Pop pop(uint16_t* link, uint8_t* data, uint16_t* size) {
    const uint32_t head = load_acquire(ring);
    const uint32_t fill = head - tail;
    if (fill == 0) return Pop::Empty;
    if (fill > SLOTS) return Pop::Corrupt;
    const volatile uint8_t* slot = ring + RING_HEADER + (tail % SLOTS) * STRIDE;
    uint8_t header[8];
    for (int i = 0; i < 8; ++i) header[i] = slot[i];  // once: a later rewrite is never seen
    std::atomic_signal_fence(std::memory_order_seq_cst);
    *size = get16le(header);
    *link = get16le(header + 2);
    Pop result = Pop::Ok;
    if (*size > MAX_DATAGRAM) result = Pop::TooLarge;
    else std::memcpy(data, const_cast<const uint8_t*>(slot + 8), *size);
    std::atomic_thread_fence(std::memory_order_acquire);
    store_release(ring + 64, ++tail);
    return result;
  }
};

enum class Push { Ok, Full, Corrupt };
// The helper's end of the in ring.
struct Writer {
  uint8_t* ring = nullptr;
  uint32_t head = 0;  // private
  // Corrupt: the game's tail is not within SLOTS behind this side's head.
  Push state() const {
    const uint32_t fill = head - load_acquire(ring + 64);
    return fill > SLOTS ? Push::Corrupt : fill == SLOTS ? Push::Full : Push::Ok;
  }
  // How many datagrams the game has read so far (its tail), for timing only; never trusted for writes.
  uint32_t consumed() const { return load_acquire(ring + 64); }
  // Drops the newest (this one) when full; never waits for the game.
  Push push(uint16_t link, const uint8_t* data, uint16_t size) {
    const Push s = state();
    if (s != Push::Ok) return s;
    uint8_t* slot = ring + RING_HEADER + (head % SLOTS) * STRIDE;
    put16le(slot, size);
    put16le(slot + 2, link);
    put32le(slot + 4, 0);
    std::memcpy(slot + 8, data, size);
    store_release(ring, ++head);
    return Push::Ok;
  }
};
}  // namespace yglink::section
