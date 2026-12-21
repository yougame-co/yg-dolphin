// Directional budgets shared by every link of a run (docs/NATIVE_NET_DIRECT.md, "Caps"). Both a
// packet token and the packet's charged bytes must be available, or the datagram is dropped
// (`rate`). Buckets start full. KB = 1024 B.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace yglink {
constexpr double PACKETS_PER_SECOND = 600, PACKET_BURST = 1200;
constexpr double BYTES_PER_SECOND = 262144, BYTE_BURST = 524288;
// Before authentication, inbound gets twice both budgets, shared by all the run's pairs (a CPU
// guard: excess is dropped without decrypting it).
constexpr double PREAUTH_FACTOR = 2;
constexpr uint32_t IPV4_UDP_HEADERS = 28;
constexpr uint32_t CHANNEL_DATA_HEADER = 4;

// What one sealed datagram costs: the sealed bytes, IPv4 + UDP headers, and through TURN the
// ChannelData header and its padding to 4 bytes.
inline uint32_t charged_sealed(size_t sealed, bool turn) {
  const size_t extra = turn ? CHANNEL_DATA_HEADER + (4 - sealed % 4) % 4 : 0;
  return uint32_t(sealed + IPV4_UDP_HEADERS + extra);
}
// The same for a game datagram of `game` bytes (ENet's bytes): plus 28 B of sealing.
inline uint32_t charged_game(size_t game, bool turn) { return charged_sealed(game + 28, turn); }

struct Bucket {
  double rate = 0, burst = 0, tokens = 0;
  int64_t at = 0;  // ns, monotonic
  void init(double r, double b, int64_t now) { rate = r; burst = b; tokens = b; at = now; }
  void refill(int64_t now) {
    if (now > at) {
      tokens = std::min(burst, tokens + double(now - at) * 1e-9 * rate);
      at = now;
    }
  }
};

struct Budget {
  Bucket packets, bytes;
  void init(int64_t now, double factor = 1) {
    packets.init(PACKETS_PER_SECOND * factor, PACKET_BURST * factor, now);
    bytes.init(BYTES_PER_SECOND * factor, BYTE_BURST * factor, now);
  }
  // Takes one packet and `cost` bytes, or nothing.
  bool take(int64_t now, uint32_t cost) {
    packets.refill(now);
    bytes.refill(now);
    if (packets.tokens < 1 || bytes.tokens < double(cost)) return false;
    packets.tokens -= 1;
    bytes.tokens -= double(cost);
    return true;
  }
};
}  // namespace yglink
