#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
namespace yglink {
// At most ten replies in any rolling second, shared by Ping and Confirm on one link.
// Unlike a refillable burst bucket, this cannot permit a second burst across a boundary.
struct PongReplies {
  std::array<int64_t, 10> sent{};
  size_t next = 0;
  bool take(int64_t now) {
    if (sent[next] && now - sent[next] < 1'000'000'000LL) return false;
    sent[next] = now;
    next = (next + 1) % sent.size();
    return true;
  }
};
// Successful lookups live ten minutes; transient failures retry after twenty seconds.
inline int64_t resolver_ttl(bool ok) { return (ok ? 600'000LL : 20'000LL) * 1'000'000; }
inline uint64_t pong_sample(uint64_t now, uint64_t stamp) {
  if (stamp >= now) return 0;
  const uint64_t sample = now - stamp;
  return sample < 10'000'000'000ULL ? sample : 0;
}
}
