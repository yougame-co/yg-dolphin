// YouGame's own Dolphin plugin link ring (YouGameLink), extended to the existing POSIX directAttach contract.
#include "match.hpp"
#include "ring.hpp"
#include <chrono>
#include <cstring>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <cerrno>
#include <unistd.h>
#endif
namespace ygonline {
namespace {
namespace S = yglink::section;
class Ring final : public MatchChannel {
public:
  uint8_t* memory = nullptr;
#ifdef _WIN32
  uint64_t section = 0, wake = 0, wait = 0;
#else
  int section = -1, wake = -1, wait = -1;
#endif
  uint32_t sent = 0, readAt = 0;
  ~Ring() override {
#ifdef _WIN32
    if (memory) UnmapViewOfFile(memory);
    for (auto h : {section, wake, wait}) if (h) CloseHandle(reinterpret_cast<HANDLE>(uintptr_t(h)));
#else
    if (memory) munmap(memory, S::SIZE);
    for (auto h : {section, wake, wait}) if (h >= 0) ::close(h);
#endif
  }
  State state(uint16_t id) const override {
    if (S::load_acquire(memory + S::OFF_CLOSED)) return Closed;
    for (int i = 0; i < S::HEADER_LINKS; ++i) {
      if (S::get16le(memory + S::OFF_LINK_ID + 2*i) != id) continue;
      const auto at = memory + S::OFF_LINK_STATE + i;
#ifdef _MSC_VER
      const uint8_t s = uint8_t(_InterlockedOr8(reinterpret_cast<volatile char*>(at), 0));
#else
      const uint8_t s = __atomic_load_n(at, __ATOMIC_ACQUIRE);
#endif
      return s == S::UP ? Up : s == S::CLOSED ? Closed : Connecting;
    }
    return Connecting;
  }
  void send(uint16_t id, const void* bytes, size_t len) override {
    if (!bytes || !len || len > S::MAX_DATAGRAM || state(id) != Up) return;
    auto* ring = memory + S::OUT_RING;
    if (sent - S::load_acquire(ring + 64) >= S::SLOTS) return;
    auto* slot = ring + S::RING_HEADER + sent % S::SLOTS * S::STRIDE;
    S::put16le(slot, uint16_t(len)); S::put16le(slot+2, id); S::put32le(slot+4, 0);
    std::memcpy(slot+8, bytes, len);
    S::store_release(ring, ++sent);
#ifdef _WIN32
    SetEvent(reinterpret_cast<HANDLE>(uintptr_t(wake)));
#else
    // A closed doorbell pipe must not deliver SIGPIPE to the game's frame thread. Block only
    // around this nonblocking write, consume only the signal this write produced, then restore.
    sigset_t pipe, old, pending;
    sigemptyset(&pipe); sigaddset(&pipe,SIGPIPE);
    if (pthread_sigmask(SIG_BLOCK,&pipe,&old)==0) {
      sigpending(&pending); const bool already=sigismember(&pending,SIGPIPE)==1;
      const uint8_t byte=1; const auto sent=::write(int(wake),&byte,1);
      if (sent<0 && errno==EPIPE && !already && sigismember(&old,SIGPIPE)!=1) {
        sigpending(&pending);
        if (sigismember(&pending,SIGPIPE)==1) { int signal=0; sigwait(&pipe,&signal); }
      }
      pthread_sigmask(SIG_SETMASK,&old,nullptr);
    }
#endif
  }
  size_t read(uint16_t id, uint8_t* bytes, uint32_t us) override {
    const auto end = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    auto* ring = memory + S::IN_RING;
    for (;;) {
      const auto n = S::load_acquire(ring) - readAt;
      if (n > S::SLOTS) return 0;
      if (n) {
        const auto* slot = ring + S::RING_HEADER + readAt % S::SLOTS * S::STRIDE;
        const auto len = S::get16le(slot);
        const bool ours = S::get16le(slot+2) == id && len && len <= S::MAX_DATAGRAM;
        if (ours) std::memcpy(bytes, slot+8, len);
        S::store_release(ring+64, ++readAt);
        if (ours) return len;
        continue;
      }
      const auto left = std::chrono::duration_cast<std::chrono::microseconds>(end-std::chrono::steady_clock::now()).count();
      if (left <= 0 || state(id) == Closed) return 0;
#ifdef _WIN32
      WaitForSingleObject(reinterpret_cast<HANDLE>(uintptr_t(wait)), DWORD((left+999)/1000));
#else
      pollfd fd{int(wait), POLLIN, 0};
      ::poll(&fd, 1, int((left+999)/1000));
      if (fd.revents & (POLLHUP|POLLERR|POLLNVAL)) return 0;
      uint8_t drain[128];
      if (fd.revents & POLLIN) while (::read(int(wait), drain, sizeof drain) > 0) {}
#endif
    }
  }
};
}
std::shared_ptr<MatchChannel> MatchChannel::open(const json::Value& v) {
  const auto id = [](const json::Value& value, const char* k) { return uint64_t(value.integer(k, 1, 9007199254740991LL).value_or(0)); };
#ifdef _WIN32
  const auto section = id(v, "section"), wake = id(v, "toApp"), wait = id(v, "toGame");
  if (!section || !wake || !wait) return {};
  const auto copy = [](uint64_t h) {
    HANDLE out = nullptr;
    DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(uintptr_t(h)), GetCurrentProcess(), &out, 0, FALSE, DUPLICATE_SAME_ACCESS);
    return uint64_t(uintptr_t(out));
  };
  const auto valid = [](uint64_t h) { return h != 0; };
#else
  const auto* p = v.get("posix");
  if (!p || p->integer("version",1,1) != 1 || p->integer("size",S::SIZE,S::SIZE) != S::SIZE) return {};
  const auto section = id(*p,"section"), wake = id(*p,"wake"), wait = id(*p,"wait");
  if (!section || !wake || !wait || section > INT32_MAX || wake > INT32_MAX || wait > INT32_MAX) return {};
  struct stat st{};
  const int wb=fcntl(int(wake),F_GETFL), wc=fcntl(int(wait),F_GETFL);
  if (fstat(int(section),&st) || st.st_size != S::SIZE ||
      wb < 0 || wc < 0 || !(wb & O_NONBLOCK) || !(wc & O_NONBLOCK)) return {};
  const auto copy = [](uint64_t h) { return ::dup(int(h)); };
  const auto valid = [](int h) { return h >= 0; };
#endif
  // Links keeps advertising its cached handles. Each Ring owns only duplicates, including when
  // validation fails, and publishes them only after all three copies have succeeded.
  auto r = std::make_shared<Ring>();
  const auto a=copy(section), b=copy(wake), c=copy(wait);
  const auto close = [](auto h) {
#ifdef _WIN32
    if (h) CloseHandle(reinterpret_cast<HANDLE>(uintptr_t(h)));
#else
    if (h >= 0) ::close(h);
#endif
  };
  if (!valid(a) || !valid(b) || !valid(c)) { close(a); close(b); close(c); return {}; }
#ifdef _WIN32
  r->memory = static_cast<uint8_t*>(MapViewOfFile(reinterpret_cast<HANDLE>(uintptr_t(a)), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, S::SIZE));
#else
  void* mapping = mmap(nullptr,S::SIZE,PROT_READ|PROT_WRITE,MAP_SHARED,a,0);
  if (mapping != MAP_FAILED) r->memory = static_cast<uint8_t*>(mapping);
#endif
  if (!r->memory) { close(a); close(b); close(c); return {}; }
  const auto* m = r->memory;
  if (std::memcmp(m,"YGDL",4) || S::load_acquire(m+4)!=1 || S::load_acquire(m+8)!=S::SLOTS ||
      S::load_acquire(m+12)!=S::STRIDE || S::load_acquire(m+16)!=S::MAX_DATAGRAM ||
      S::load_acquire(m+20)!=S::OUT_RING || S::load_acquire(m+24)!=S::IN_RING) { close(a); close(b); close(c); return {}; }
  r->section=a; r->wake=b; r->wait=c;
  r->sent = S::load_acquire(m+S::OUT_RING); r->readAt = S::load_acquire(m+S::IN_RING+64);
  return r;
}
} // namespace ygonline
