// App-side lease only. No mapped view survives creation: a hostile game can truncate the file
// without ever delivering SIGBUS to Electron. Spawn duplicates these CLOEXEC fds explicitly.
#pragma once
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#ifdef __linux__
#include <sys/mman.h>
#include <sys/syscall.h>
#endif
#include "ring.hpp"

namespace yglink {
bool random_bytes(void*, size_t);
struct PosixLease {
  std::array<int, 3> game{{-1, -1, -1}};   // section, g2h write, h2g read
  std::array<int, 3> helper{{-1, -1, -1}}; // section, g2h read, h2g write
  PosixLease() = default;
  PosixLease(const PosixLease&) = delete;
  PosixLease& operator=(const PosixLease&) = delete;
  ~PosixLease() { close(); }
  static void closeEnds(std::array<int, 3>& ends) {
    for (int& fd : ends) { if (fd >= 0) ::close(fd); fd = -1; }
  }
  void close() { closeEnds(game); closeEnds(helper); }
  static bool finishSpawn(std::array<int, 3>& ends) {
    // libuv clears O_NONBLOCK on inherited stdio's shared open-file descriptions. Restore the
    // child's pipe flags before dropping our copies. The peer must also set them at adoption.
    bool ok = true;
    for (int i = 1; i < 3; ++i) if (ends[i] >= 0) {
      const int flags = fcntl(ends[i], F_GETFL);
      if (flags < 0 || fcntl(ends[i], F_SETFL, flags | O_NONBLOCK)) ok = false;
    }
    closeEnds(ends);
    return ok;
  }
  static bool pipeEnds(int* fds) {
    if (::pipe(fds)) return false;
    for (int i = 0; i < 2; ++i) {
      const int flags = fcntl(fds[i], F_GETFL);
      if (flags < 0 || fcntl(fds[i], F_SETFL, flags | O_NONBLOCK) || fcntl(fds[i], F_SETFD, FD_CLOEXEC)) {
        ::close(fds[0]); ::close(fds[1]); return false;
      }
    }
    return true;
  }
  // The ring's backing: a file in a private per-run subdirectory of this game's data folder, opened and then
  // unlinked, so only the fd exists (pack-platform #17170). Returns the fd or -1. The one place a platform may
  // choose another backing (Linux: a sealed memfd, linux-lead).
  static int create_section_fd(const std::string& directory) {
    if (directory.empty() || directory[0] != '/') return -1;
    // Open the directory once, refusing a final symlink, so name lookup and unlink stay relative to it.
    const int dir = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) return -1;
    struct stat st{};
    if (fstat(dir, &st) || st.st_uid != getuid() || (st.st_mode & 0077)) { ::close(dir); return -1; }
#ifdef __linux__
    // Only ENOSYS permits the legacy backing. Seal the size before initializing the header;
    // both peers still need writable mappings, so deliberately omit F_SEAL_WRITE.
    const int memfd = int(syscall(SYS_memfd_create, "yougame-ring", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    if (memfd >= 0) {
      ::close(dir);
      if (ftruncate(memfd, section::SIZE) ||
          fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)) {
        ::close(memfd); return -1;
      }
      return memfd;
    }
    if (errno != ENOSYS) { ::close(dir); return -1; }
#endif
    uint8_t nonce[16];
    if (!random_bytes(nonce, sizeof nonce)) { ::close(dir); return -1; }
    std::string name = "links-";
    for (uint8_t b : nonce) { name += "0123456789abcdef"[b >> 4]; name += "0123456789abcdef"[b & 15]; }
    const int sectionFd = openat(dir, name.c_str(), O_CREAT | O_EXCL | O_NOFOLLOW | O_RDWR | O_CLOEXEC, 0600);
    if (sectionFd < 0) { ::close(dir); return -1; }
    const bool unlinked = unlinkat(dir, name.c_str(), 0) == 0;
    ::close(dir);
    if (!unlinked || ftruncate(sectionFd, section::SIZE)) { ::close(sectionFd); return -1; }
    return sectionFd;
  }
  bool create(const std::string& directory) {
    if (game[0] >= 0 || helper[0] >= 0) return false;
    const int sectionFd = create_section_fd(directory);
    if (sectionFd < 0) return false;
    game[0] = sectionFd;
    std::vector<uint8_t> bytes(section::SIZE, 0);
    section::init(bytes.data());
    size_t at = 0;
    while (at < bytes.size()) {
      const ssize_t n = pwrite(sectionFd, bytes.data() + at, bytes.size() - at, off_t(at));
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) { close(); return false; }
      at += size_t(n);
    }
    helper[0] = fcntl(sectionFd, F_DUPFD_CLOEXEC, 3);
    if (helper[0] < 0) { close(); return false; }
    int g2h[2], h2g[2];
    if (!pipeEnds(g2h)) { close(); return false; }
    helper[1] = g2h[0]; game[1] = g2h[1];
    if (!pipeEnds(h2g)) { close(); return false; }
    game[2] = h2g[0]; helper[2] = h2g[1];
    return true;
  }
};
} // namespace yglink
