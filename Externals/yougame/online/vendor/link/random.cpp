// The OS's CSPRNG, for the per-link X25519 secret. No fallback: without randomness, no link.
#include <cstddef>
#include <cstdint>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/random.h>
#endif
#endif

namespace yglink {
bool random_bytes(void* out, size_t size) {
#ifdef _WIN32
  return BCryptGenRandom(nullptr, static_cast<PUCHAR>(out), static_cast<ULONG>(size),
                         BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
  auto* p = static_cast<uint8_t*>(out);
  while (size > 0) {
    const size_t chunk = size > 256 ? 256 : size;  // getentropy's limit
    if (getentropy(p, chunk) != 0) return false;
    p += chunk;
    size -= chunk;
  }
  return true;
#endif
}
}  // namespace yglink
