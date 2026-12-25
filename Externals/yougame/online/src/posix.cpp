// macOS and Linux. The network is the system's own libcurl, opened when the game starts it, so one build of the
// library works with whichever libcurl the computer has (7.66 or later).
#include "agent_test.hpp"
#include "replays.hpp"
#include <filesystem>
#include <fstream>
#include "win.hpp"

#include <curl/curl.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#ifdef __APPLE__
#include <crt_externs.h>
#include <mach-o/dyld.h>
#ifndef YGONLINE_FILE_SECRETS
#include <Security/Security.h>
#endif
#else
#include <sys/syscall.h>
#include <linux/stat.h>
extern char** environ;
#endif

namespace ygonline {
namespace {
struct ReplayFd {
  int fd = -1;
  explicit ReplayFd(int f = -1) : fd(f) {}
  ~ReplayFd() { if (fd >= 0) ::close(fd); }
  ReplayFd(const ReplayFd&) = delete;
  ReplayFd& operator=(const ReplayFd&) = delete;
};
std::string replayHandlePath(int fd) {
#ifdef __APPLE__
  char path[4096];
  return fcntl(fd, F_GETPATH, path) == 0 ? path : "";
#else
  char path[4096];
  const auto n = readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), path, sizeof path - 1);
  if (n <= 0 || n >= ssize_t(sizeof path - 1)) return {};
  const std::string out(path, size_t(n));
  return out.size() >= 10 && out.compare(out.size() - 10, 10, " (deleted)") == 0 ? "" : out;
#endif
}
bool replayPathSame(std::string a, std::string b) {
#ifdef __APPLE__
  for (auto* s : {&a, &b}) for (auto& c : *s) if (c >= 'A' && c <= 'Z') c = char(c + 32);
#endif
  return !a.empty() && a == b;
}
struct ReplayDir {
  ReplayFd root, dir;
  std::string path;
  bool refused = false;
  ReplayDir(const std::string& data, const std::string& folder) {
    if (data.empty() || data[0] != '/' || data.find('\0') != std::string::npos) { refused = true; return; }
    // As in the app: resolve {data} once; every component below it must be a real folder.
    root.fd = open(data.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root.fd < 0) return;
    path = replayHandlePath(root.fd);
    if (path.empty()) { refused = true; return; }
    int parent = root.fd;
    for (size_t at = 0; at <= folder.size();) {
      const auto end = std::min(folder.find('/', at), folder.size());
      const auto name = folder.substr(at, end - at);
      if (name.empty() || name == "." || name == ".." || name.find('\0') != std::string::npos) { refused = true; return; }
      const int next = openat(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (next < 0) {
        struct stat st{};
        refused = fstatat(parent, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0;
        // Not there yet: never leave a parent folder open as if it were the declared one.
        if (dir.fd >= 0) { ::close(dir.fd); dir.fd = -1; }
        return;
      }
      if (dir.fd >= 0) ::close(dir.fd);
      dir.fd = next; parent = next;
      if (path.back() != '/') path += '/';
      path += name;
      if (!replayPathSame(replayHandlePath(next), path)) { refused = true; return; }
      path = replayHandlePath(next);
      at = end + 1;
    }
  }
  bool ok() const { return !refused && dir.fd >= 0 && replayPathSame(replayHandlePath(dir.fd), path); }
};
bool replayStat(int fd, const std::string& name, ReplayFile& out) {
  struct stat st{};
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0) return false;
  out.plain = st.st_nlink == 1;
  out.name = name;
  out.id = std::to_string(st.st_dev) + ":" + std::to_string(st.st_ino);
  out.size = uint64_t(st.st_size);
#ifdef __APPLE__
  out.modified = uint64_t(st.st_mtimespec.tv_sec) * 1000000000 + st.st_mtimespec.tv_nsec;
  out.birth = int64_t(st.st_birthtimespec.tv_sec) * 1000 + st.st_birthtimespec.tv_nsec / 1000000;
#else
  out.modified = uint64_t(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
  out.birth = 0;
#ifdef SYS_statx
  struct statx sx{};
  if (syscall(SYS_statx, fd, "", AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW, STATX_BTIME, &sx) == 0 && (sx.stx_mask & STATX_BTIME))
    out.birth = int64_t(sx.stx_btime.tv_sec) * 1000 + sx.stx_btime.tv_nsec / 1000000;
#endif
#endif
  out.id += ":" + std::to_string(out.birth);
  return true;
}
bool replaySame(const ReplayFile& a, const ReplayFile& b) {
  return a.id == b.id && a.size == b.size && a.modified == b.modified;
}
bool replayBase(const std::string& name) {
  return !name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos && name.find('\0') == std::string::npos;
}
}
ReplayScan scanReplayFiles(const std::string& data, const std::string& folder, const ReplayExpired& expired) {
  ReplayScan out;
  ReplayDir dir(data, folder);
  out.refused = dir.refused;
  if (!dir.ok()) return out;
  DIR* entries = fdopendir(dup(dir.dir.fd));
  if (!entries) return out;
  size_t count = 0;
  errno = 0;
  while (const auto* e = readdir(entries)) {
    if (expired && expired()) { closedir(entries); return {}; }
    const std::string name = e->d_name;
    if (!replayBase(name)) continue;
    if (++count > 20000) { out.refused = true; break; }
    ReplayFd file(openat(dir.dir.fd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    ReplayFile st;
    if (file.fd >= 0 && replayStat(file.fd, name, st) && replayPathSame(replayHandlePath(file.fd), dir.path + "/" + name))
      out.files.push_back(std::move(st));
    else if (file.fd < 0 && errno != ENOENT && errno != ELOOP) out.incomplete = true;
    errno = 0;
  }
  const bool whole = errno == 0;
  closedir(entries);
  out.available = whole && !out.refused && dir.ok();
  if (!out.available) out.files.clear();
  return out;
}
bool readReplayFile(const std::string& data, const std::string& folder, const ReplayFile& expected, std::string& bytes, const ReplayExpired& expired) {
  bytes.clear();
  if (!replayBase(expected.name) || !finishedFits(recordFileName(expected.name), expected.size)) return false;
  ReplayDir dir(data, folder);
  if (!dir.ok()) return false;
  ReplayFd file(openat(dir.dir.fd, expected.name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  ReplayFile st;
  if (file.fd < 0 || !replayStat(file.fd, expected.name, st) || !st.plain || !replaySame(st, expected) ||
      !replayPathSame(replayHandlePath(file.fd), dir.path + "/" + expected.name)) return false;
  std::string out(size_t(st.size), '\0');
  size_t at = 0;
  while (at < out.size()) {
    if (expired && expired()) return false;
    const auto n = read(file.fd, out.data() + at, std::min<size_t>(out.size() - at, 256 * 1024));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    at += size_t(n);
  }
  if (!dir.ok() || !replayStat(file.fd, expected.name, st) || !st.plain || !replaySame(st, expected) ||
      !replayPathSame(replayHandlePath(file.fd), dir.path + "/" + expected.name)) return false;
  bytes = std::move(out); return true;
}
bool removeReplayFile(const std::string& data, const std::string& folder, const ReplayFile& expected) {
  if (!replayBase(expected.name)) return false;
  ReplayDir dir(data, folder);
  if (!dir.ok()) return false;
  ReplayFd file(openat(dir.dir.fd, expected.name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  ReplayFile st;
  struct stat named{}, opened{};
  return file.fd >= 0 && replayStat(file.fd, expected.name, st) && st.plain && replaySame(st, expected) &&
         replayPathSame(replayHandlePath(file.fd), dir.path + "/" + expected.name) && dir.ok() &&
         fstat(file.fd, &opened) == 0 && fstatat(dir.dir.fd, expected.name.c_str(), &named, AT_SYMLINK_NOFOLLOW) == 0 &&
         named.st_dev == opened.st_dev && named.st_ino == opened.st_ino &&
         unlinkat(dir.dir.fd, expected.name.c_str(), 0) == 0;
}
ReplayJournalFile openReplayJournal(const std::string& dir, const std::string& key) {
  if (dir.empty() || dir[0] != '/' || key.size() != 64 || key.find_first_not_of("0123456789abcdef") != std::string::npos) return {};
  mkdir(dir.c_str(), 0700);
  auto root = std::make_shared<ReplayFd>(open(dir.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
  struct stat st{};
  if (root->fd < 0 || fstat(root->fd, &st) || st.st_uid != getuid() || (st.st_mode & 077)) return {};
  const auto name = key + ".replays.json";
  const int flags = O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
  auto lock = std::make_shared<ReplayFd>(openat(root->fd, (name + ".lock").c_str(), O_RDWR | O_CREAT | flags, 0600));
  if (lock->fd < 0 || fstat(lock->fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1) return {};
  ReplayJournalFile file;
  if (flock(lock->fd, LOCK_EX | LOCK_NB)) { file.busy = errno == EWOULDBLOCK; return file; }
  ReplayFd in(openat(root->fd, name.c_str(), O_RDONLY | flags));
  if (in.fd < 0) {
    if (errno != ENOENT) return {};
  } else {
    if (fstat(in.fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size < 0 ||
        uint64_t(st.st_size) > file.limit) return {};
    file.text.resize(size_t(st.st_size));
    if (read(in.fd, file.text.data(), file.text.size()) != st.st_size) return {};
  }
  file.replace = [root, lock, name](const std::string& text) {
    const auto temp = name + ".tmp";
    // Only this writer owns the scratch name, including a leftover from a crash.
    unlinkat(root->fd, temp.c_str(), 0);
    ReplayFd out(openat(root->fd, temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | flags, 0600));
    if (out.fd < 0) return false;
    const bool whole = write(out.fd, text.data(), text.size()) == ssize_t(text.size());
    const bool closed = close(out.fd) == 0;
    out.fd = -1;
    if (whole && closed && !renameat(root->fd, temp.c_str(), root->fd, name.c_str())) return true;
    unlinkat(root->fd, temp.c_str(), 0);
    return false;
  };
  return file;
}
} // namespace ygonline

#ifndef YGONLINE_REPLAY_FILES_ONLY
#include "broker-posix.hpp"
#include "embed.hpp"

extern "C" {  // libjuice's own, compiled in already
void juice_hash_sha1(const void* message, size_t size, void* digest);
void juice_hash_sha256(const void* message, size_t size, void* digest);
int juice_base64_encode(const void* data, size_t size, char* out, size_t outSize);
}

namespace {
using namespace ygonline;
using Clock = std::chrono::steady_clock;
using std::chrono::seconds;
constexpr size_t LIMIT = 1024 * 1024;

struct Curl {
  decltype(&curl_easy_init) init;
  decltype(&curl_easy_setopt) set;
  decltype(&curl_easy_perform) perform;
  decltype(&curl_easy_getinfo) info;
  decltype(&curl_easy_send) send;
  decltype(&curl_easy_recv) recv;
  decltype(&curl_easy_cleanup) cleanup;
  decltype(&curl_slist_append) append;
  decltype(&curl_slist_free_all) freeAll;
  decltype(&curl_global_init) global;
  bool ready;
};
const Curl& curl() {
  static const Curl api = [] {
    Curl c{};
    void* library = nullptr;
#ifdef __APPLE__
    library = dlopen("/usr/lib/libcurl.4.dylib", RTLD_NOW | RTLD_LOCAL);
#else
    for (const char* name : {"libcurl.so.4", "libcurl-gnutls.so.4"})
      if (!library) library = dlopen(name, RTLD_NOW | RTLD_LOCAL);
#endif
    if (!library) return c;
    const auto find = [library](auto& f, const char* name) {
      f = reinterpret_cast<std::decay_t<decltype(f)>>(dlsym(library, name));
      return f != nullptr;
    };
    c.ready = find(c.init, "curl_easy_init") && find(c.set, "curl_easy_setopt") &&
              find(c.perform, "curl_easy_perform") && find(c.info, "curl_easy_getinfo") &&
              find(c.send, "curl_easy_send") && find(c.recv, "curl_easy_recv") &&
              find(c.cleanup, "curl_easy_cleanup") && find(c.append, "curl_slist_append") &&
              find(c.freeAll, "curl_slist_free_all") && find(c.global, "curl_global_init") &&
              c.global(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    return c;
  }();
  return api;
}

// A lost connection may signal the thread that writes to it. The game's own threads never see that.
template <class F> void start(F work) {
  std::thread([work = std::move(work)]() mutable {
    sigset_t pipe;
    sigemptyset(&pipe);
    sigaddset(&pipe, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe, nullptr);
    try { work(); } catch (...) {}
  }).detach();
}

bool oneLine(const std::string& text) {
  for (const unsigned char c : text) if (c < 32 || c == 127) return false;
  return true;
}
struct Url {
  std::string host, path;  // host: with its port, if any
  bool parse(const std::string& text, const std::string& scheme) {
    if (text.compare(0, scheme.size(), scheme) != 0 || !oneLine(text) || text.find_first_of(" #") != std::string::npos)
      return false;
    const size_t end = std::min(text.find_first_of("/?", scheme.size()), text.size());
    host = text.substr(scheme.size(), end - scheme.size());
    path = text.substr(end);
    if (path.empty() || path[0] != '/') path = "/" + path;
    return !host.empty() && host.find('@') == std::string::npos;
  }
};
const char* userAgent() {
  static const auto ua = onlineUserAgent(std::getenv("YOUGAME_TEST_LABEL"), std::getenv("YOUGAME_TEST_POOL"));
  return ua.c_str();
}
CURL* request(const Url& url, const char* scheme = "https://") {
  CURL* c = curl().init();
  if (!c) return nullptr;
  curl().set(c, CURLOPT_URL, (scheme + url.host + url.path).c_str());
  curl().set(c, CURLOPT_USERAGENT, userAgent());
  curl().set(c, CURLOPT_HTTP_VERSION, long(CURL_HTTP_VERSION_1_1));
  curl().set(c, CURLOPT_NOSIGNAL, 1L);
  curl().set(c, CURLOPT_CONNECTTIMEOUT, 10L);
  curl().set(c, CURLOPT_TIMEOUT, 30L);
  return c;
}

size_t keep(char* data, size_t, size_t size, void* to) {
  auto& body = *static_cast<std::string*>(to);
  if (size > LIMIT - body.size()) return 0;
  try { body.append(data, size); } catch (...) { return 0; }
  return size;
}
HttpReply fetch(const HttpRequest& in) {
  HttpReply out;
  Url url;
  // Plain http only where the caller allows it, and never with the player's token.
  const char* scheme = in.plain && in.bearer.empty() && in.url.rfind("http://", 0) == 0 ? "http://" : "https://";
  if (!url.parse(in.url, scheme) || !oneLine(in.type) || !oneLine(in.bearer) || !headersOk(in.headers)) return out;
  CURL* c = request(url, scheme);
  if (!c) return out;
  curl_slist* headers = curl().append(nullptr, "Expect:");
  headers = curl().append(headers, ("Content-Type:" + (in.type.empty() ? "" : " " + in.type)).c_str());
  if (!in.bearer.empty()) headers = curl().append(headers, ("Authorization: Bearer " + in.bearer).c_str());
  for (const auto& [name, value] : in.headers) headers = curl().append(headers, (name + ": " + value).c_str());
  curl().set(c, CURLOPT_HTTPHEADER, headers);
  if (in.method != "GET") {
    curl().set(c, CURLOPT_POSTFIELDSIZE, long(in.body.size()));
    curl().set(c, CURLOPT_POSTFIELDS, in.body.data());
    curl().set(c, CURLOPT_CUSTOMREQUEST, in.method.c_str());
  }
  if (in.cancelled) {
    curl().set(c, CURLOPT_NOPROGRESS, 0L);
    curl().set(c, CURLOPT_XFERINFODATA, in.cancelled.get());
    curl().set(c, CURLOPT_XFERINFOFUNCTION, +[](void* arg, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
      return static_cast<std::atomic<bool>*>(arg)->load() ? 1 : 0;
    });
  }
  curl().set(c, CURLOPT_WRITEFUNCTION, keep);
  curl().set(c, CURLOPT_WRITEDATA, &out.body);
  if ((!in.cancelled || !*in.cancelled) && curl().perform(c) == CURLE_OK) {
    long status = 0;
    curl_off_t wait = 0;
    curl().info(c, CURLINFO_RESPONSE_CODE, &status);
    curl().info(c, CURLINFO_RETRY_AFTER, &wait);
    out.status = int(status);
    out.retryAfter = int(std::min<curl_off_t>(wait, 86400));
  } else {
    out = {};
  }
  curl().cleanup(c);
  curl().freeAll(headers);
  return out;
}

// To the loop's thread, until the platform ends.
struct Dispatch : std::enable_shared_from_this<Dispatch> {
  explicit Dispatch(Loop& l) : loop(&l) {}
  void post(Loop::Task task) {
    std::lock_guard lock(m);
    if (loop) loop->post([self = shared_from_this(), task = std::move(task)] { if (self->loop) task(); });
  }
  void stop() {
    std::lock_guard lock(m);
    loop = nullptr;
  }
private:
  std::mutex m;
  Loop* loop;
};

// A WebSocket (RFC 6455) over curl's TLS connection. One thread reads and writes it.
std::string frame(int kind, const std::string& data) {
  std::string out(1, char(0x80 | kind));
  if (data.size() < 126) {
    out += char(0x80 | data.size());
  } else {
    const int bytes = data.size() < 65536 ? 2 : 8;
    out += char(0x80 | (bytes == 2 ? 126 : 127));
    for (int i = bytes - 1; i >= 0; --i) out += char(uint64_t(data.size()) >> (8 * i));
  }
  char mask[4]{};
  yglink::random_bytes(mask, sizeof mask);
  out.append(mask, sizeof mask);
  for (size_t i = 0; i < data.size(); ++i) out += char(data[i] ^ mask[i % 4]);
  return out;
}
std::string closeFrame(int code, const std::string& reason = "") {
  return frame(8, std::string{char(code >> 8), char(code)} + reason);
}

struct End {
  int code = 1006;
  std::string reason;
  bool failed = true;
};
struct Socket : std::enable_shared_from_this<Socket> {
  Socket(std::shared_ptr<Dispatch> d, size_t limit, WsHandlers handlers)
      : on(std::move(handlers)), dispatch(std::move(d)), maximum(limit) {
    if (!yglink::PosixLease::pipeEnds(bell)) bell[0] = bell[1] = -1;
  }
  ~Socket() { for (const int fd : bell) if (fd >= 0) ::close(fd); }

  WsHandlers on;  // the loop's thread only; emptied when the game lets go of the socket

  bool send(const std::string& text) {
    std::lock_guard lock(m);
    if (!opened || closing || text.size() > maximum || text.size() > LIMIT - std::min(LIMIT, waiting)) return false;
    push(frame(1, text));
    return true;
  }
  void close(int code, const std::string& reason) {
    std::lock_guard lock(m);
    if (closing) return;
    closing = true;
    if (opened) push(closeFrame(code, reason));
    deadline = Clock::now() + seconds(opened ? 3 : 0);
    ring();
  }
  void run(const std::string& address) {
    End end;
    try {
      Url url;
      if (CURL* c = bell[0] >= 0 && url.parse(address, "wss://") ? request(url) : nullptr) {
        curl().set(c, CURLOPT_CONNECT_ONLY, 1L);
        curl().set(c, CURLOPT_NOPROGRESS, 0L);
        curl().set(c, CURLOPT_XFERINFOFUNCTION, stopConnecting);
        curl().set(c, CURLOPT_XFERINFODATA, this);
        try { if (curl().perform(c) == CURLE_OK) end = talk(c, url); } catch (...) {}
        curl().cleanup(c);
      }
    } catch (...) {}
    {
      std::lock_guard lock(m);
      opened = false;
      closing = finished = true;
      ended.notify_all();
    }
    deliver([end](WsHandlers& h) { if (const auto f = h.close) f(end.code, end.reason, end.failed); });
  }
  void waitEnd(Clock::time_point until) {
    std::unique_lock lock(m);
    ended.wait_until(lock, until, [this] { return finished; });
  }

private:
  std::shared_ptr<Dispatch> dispatch;
  const size_t maximum;
  std::mutex m;
  std::condition_variable ended;
  std::deque<std::string> queue;  // whole frames
  size_t waiting = 0, sent = 0;   // bytes in the queue, and of its first frame how many went out
  bool opened = false, closing = false, finished = false;
  Clock::time_point deadline = Clock::now() + seconds(30);  // to open, then to close
  int bell[2] = {-1, -1};
  std::string key, in, message;
  bool more = false;  // inside a message that comes in parts

  static int stopConnecting(void* self, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto& s = *static_cast<Socket*>(self);
    std::lock_guard lock(s.m);
    return s.closing;
  }
  void deliver(std::function<void(WsHandlers&)> call) {
    dispatch->post([self = shared_from_this(), call = std::move(call)] { call(self->on); });
  }
  void ring() { if (::write(bell[1], "", 1) < 0) {} }  // full: it is awake already
  void push(std::string bytes) {  // under m
    waiting += bytes.size();
    queue.push_back(std::move(bytes));
    ring();
  }

  End talk(CURL* c, const Url& url) {
    curl_socket_t fd = CURL_SOCKET_BAD;
    if (curl().info(c, CURLINFO_ACTIVESOCKET, &fd) != CURLE_OK || fd == CURL_SOCKET_BAD) return {};
    uint8_t nonce[16];
    char text[32]{};
    if (!yglink::random_bytes(nonce, sizeof nonce) || juice_base64_encode(nonce, sizeof nonce, text, sizeof text) < 0)
      return {};
    key = text;
    {
      std::lock_guard lock(m);
      push("GET " + url.path + " HTTP/1.1\r\nHost: " + url.host + "\r\nUser-Agent: " + userAgent() +
           "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " + key + "\r\n\r\n");
    }
    std::optional<End> end;  // how it ends, once known: what is queued still goes out first
    auto beat = Clock::now() + seconds(30);
    char buffer[16384];
    for (;;) {
      pollfd fds[2] = {{fd, POLLIN, 0}, {bell[0], POLLIN, 0}};
      int wait;
      {
        std::lock_guard lock(m);
        const auto now = Clock::now();
        if (opened && !closing && now >= beat) {  // an idle connection is cut off otherwise
          push(frame(9, ""));
          beat = now + seconds(30);
        }
        // A frame keeps its place in memory until all of it went out: TLS asks for that on a retry.
        while (!queue.empty()) {
          size_t n = 0;
          const CURLcode r = curl().send(c, queue.front().data() + sent, queue.front().size() - sent, &n);
          if (r == CURLE_AGAIN) break;
          if (r != CURLE_OK) return {};
          sent += n;
          if (sent < queue.front().size()) continue;
          waiting -= sent;
          sent = 0;
          queue.pop_front();
        }
        if (end && queue.empty()) return *end;
        const bool timed = !opened || closing;
        if (timed && now >= deadline) return {};
        if (end) fds[0].events = 0;
        if (!queue.empty()) fds[0].events |= POLLOUT;
        wait = int(std::chrono::duration_cast<std::chrono::milliseconds>((timed ? deadline : beat) - now).count()) + 1;
      }
      while (!end) {
        size_t n = 0;
        const CURLcode r = curl().recv(c, buffer, sizeof buffer, &n);
        if (r == CURLE_AGAIN) break;
        if (r != CURLE_OK || !n) return {};
        in.append(buffer, n);
        end = read();
        if (end) wait = 0;
      }
      poll(fds, 2, wait);
      while (::read(bell[0], buffer, sizeof buffer) > 0) {}
    }
  }

  // Ends the connection from here, saying why.
  End refuse(int code) {
    std::lock_guard lock(m);
    if (!closing) push(closeFrame(code));
    if (!closing) deadline = Clock::now() + seconds(3);
    closing = true;
    return {code, "", false};
  }
  // Everything that arrived whole.
  std::optional<End> read() {
    if (!key.empty()) {
      const size_t size = in.find("\r\n\r\n");
      if (size == std::string::npos) return in.size() > 65536 ? std::optional<End>(End{}) : std::nullopt;
      if (!accepted(in.substr(0, size + 2))) return End{};
      in.erase(0, size + 4);
      key.clear();
      {
        std::lock_guard lock(m);
        if (closing) return End{};
        opened = true;
      }
      deliver([](WsHandlers& h) { if (const auto f = h.open) f(); });
    }
    size_t at = 0;
    for (;;) {
      const auto* p = reinterpret_cast<const uint8_t*>(in.data()) + at;
      const size_t have = in.size() - at;
      if (have < 2) break;
      const int kind = p[0] & 15;
      const bool last = p[0] & 128, control = kind >= 8;
      uint64_t size = p[1] & 127;
      const size_t head = size == 127 ? 10 : size == 126 ? 4 : 2;
      if (have < head) break;
      if (head > 2) size = 0;
      for (size_t i = 2; i < head; ++i) size = size << 8 | p[i];
      if (kind == 2) return refuse(1003);
      if (p[0] & 0x70 || p[1] & 0x80 || kind > 10 || (control ? !last || size > 125 : kind > 1 || (kind == 0) != more))
        return refuse(1002);
      if (!control && size > maximum - message.size()) return refuse(1009);
      if (have - head < size) break;
      const std::string data = in.substr(at + head, size_t(size));
      at += head + size_t(size);
      if (kind == 8) {
        End end{1005, "", false};
        if (data.size() >= 2) end = {uint8_t(data[0]) << 8 | uint8_t(data[1]), data.substr(2), false};
        std::lock_guard lock(m);
        if (!closing) push(frame(8, data.substr(0, 2)));
        if (!closing) deadline = Clock::now() + seconds(3);
        closing = true;
        return end;
      }
      std::lock_guard lock(m);
      if (kind == 9 && !closing) push(frame(10, data));
      if (control) continue;
      message += data;
      more = !last;
      if (more) continue;
      if (!closing) deliver([text = std::move(message)](WsHandlers& h) { if (const auto f = h.message) f(text); });
      message.clear();
    }
    in.erase(0, at);
    return std::nullopt;
  }
  bool accepted(const std::string& reply) const {
    const std::string proof = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    uint8_t digest[24];
    char expected[40]{};
    juice_hash_sha1(proof.data(), proof.size(), digest);
    if (juice_base64_encode(digest, 20, expected, sizeof expected) < 0) return false;
    std::string lower = reply;
    for (char& c : lower) if (c >= 'A' && c <= 'Z') c += 32;
    const std::string name = "\r\nsec-websocket-accept:";
    const size_t at = lower.find(name), value = at == std::string::npos ? at : reply.find_first_not_of(' ', at + name.size());
    return reply.compare(0, 13, "HTTP/1.1 101 ") == 0 && value != std::string::npos &&
           reply.compare(value, reply.find('\r', value) - value, expected) == 0;
  }
};

class PosixWs final : public Ws {
public:
  explicit PosixWs(std::shared_ptr<Socket> s) : socket_(std::move(s)) {}
  ~PosixWs() override {
    socket_->on = {};
    try { socket_->close(1000, ""); } catch (...) {}
  }
  bool send(const std::string& text) override { return socket_->send(text); }
  void close(int code, const std::string& reason) override { socket_->close(code, reason.substr(0, 123)); }
private:
  std::shared_ptr<Socket> socket_;
};

std::string sha256(const void* data, size_t size) {
  uint8_t digest[32];
  juice_hash_sha256(data, size, digest);
  std::string out;
  for (const uint8_t b : digest) {
    out += "0123456789abcdef"[b >> 4];
    out += "0123456789abcdef"[b & 15];
  }
  return out;
}

// The library's own folder for this player, readable by them alone. Empty: there is nowhere to keep one.
std::string folder() {
  const char* state = std::getenv("XDG_STATE_HOME");
  const char* home = std::getenv("HOME");
  std::string path;
  if (state && *state == '/') path = state;
#ifdef __APPLE__
  else if (home && *home == '/') path = std::string(home) + "/Library/Application Support";
#else
  else if (home && *home == '/') path = std::string(home) + "/.local/state";
#endif
  else return {};
  path += "/yougame-online";
  for (size_t at = path.find('/', 1); at != std::string::npos; at = path.find('/', at + 1))
    mkdir(path.substr(0, at).c_str(), 0700);
  struct stat st{};
  mkdir(path.c_str(), 0700);
  return lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid() && !(st.st_mode & 077) ? path : "";
}
std::string fileFor(const std::string& name, const char* kind) {
  const std::string in = folder();
  return in.empty() ? in : in + "/" + sha256(name.data(), name.size()).substr(0, 32) + kind;
}

// Up to `most` bytes of one file, or nothing.
std::string readSmall(const std::string& path, size_t most, int flags) {
  const int fd = path.empty() ? -1 : open(path.c_str(), O_RDONLY | O_CLOEXEC | flags);
  if (fd < 0) return {};
  std::string out;
  char buffer[16384];
  for (;;) {
    const ssize_t n = read(fd, buffer, sizeof buffer);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    if (size_t(n) > most - out.size()) { out.clear(); break; }
    out.append(buffer, size_t(n));
  }
  close(fd);
  return out;
}
// Queue folders and their files: lower-case letters, digits and '-', so no name reaches outside its folder.
bool plainName(const std::string& name) {
  if (name.empty() || name.size() > 64) return false;
  for (const char c : name)
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
  return true;
}
std::string queueFolder(const std::string& name) {
  const std::string in = folder();
  if (in.empty() || !plainName(name)) return {};
  const std::string path = in + "/" + name;
  mkdir(path.c_str(), 0700);
  struct stat st{};
  return lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid() ? path : "";
}
constexpr size_t QUEUED_MOST = 256 * 1024;

#if defined(__APPLE__) && !defined(YGONLINE_FILE_SECRETS)
// The player's keychain: only items of this one service, which only this library makes.
struct Item {
  CFMutableDictionaryRef query = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  explicit Item(const std::string& name) {
    CFDictionarySetValue(query, kSecClass, kSecClassGenericPassword);
    CFDictionarySetValue(query, kSecAttrService, CFSTR("YouGame online play"));
    CFStringRef account = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(name.data()), CFIndex(name.size()), kCFStringEncodingUTF8, false);
    if (!account) return;
    CFDictionarySetValue(query, kSecAttrAccount, account);
    CFRelease(account);
    ok = true;
  }
  ~Item() { CFRelease(query); }
  bool ok = false;  // never ask with no name: that would match every item of the service
};
std::string load(const std::string& name) {
  Item item(name);
  if (!item.ok) return {};
  CFDictionarySetValue(item.query, kSecReturnData, kCFBooleanTrue);
  CFTypeRef found = nullptr;
  if (SecItemCopyMatching(item.query, &found) != errSecSuccess || !found) return {};
  const auto data = static_cast<CFDataRef>(found);
  std::string value(reinterpret_cast<const char*>(CFDataGetBytePtr(data)), size_t(CFDataGetLength(data)));
  CFRelease(found);
  return value;
}
void save(const std::string& name, const std::string& value) {
  Item item(name);
  if (!item.ok) return;
  SecItemDelete(item.query);
  if (value.empty()) return;
  CFDataRef data = CFDataCreate(nullptr, reinterpret_cast<const UInt8*>(value.data()), CFIndex(value.size()));
  if (!data) return;
  CFDictionarySetValue(item.query, kSecValueData, data);
  CFRelease(data);
  SecItemAdd(item.query, nullptr);
}
#else
std::string load(const std::string& name) {
  const std::string path = fileFor(name, "");
  const int fd = path.empty() ? -1 : open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return {};
  char buffer[4096];
  const ssize_t n = read(fd, buffer, sizeof buffer);
  close(fd);
  return n > 0 ? std::string(buffer, size_t(n)) : "";
}
void save(const std::string& name, const std::string& value) {
  const std::string path = fileFor(name, ""), fresh = path + ".new";
  if (path.empty() || value.size() > 4096) return;
  if (value.empty()) { unlink(path.c_str()); return; }
  unlink(fresh.c_str());
  const int fd = open(fresh.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) return;
  const bool whole = write(fd, value.data(), value.size()) == ssize_t(value.size());
  if (close(fd) == 0 && whole) rename(fresh.c_str(), path.c_str());
  else unlink(fresh.c_str());
}
#endif

class PosixPlatform final : public Platform {
public:
  PosixPlatform(Loop& loop, std::function<void(const std::string&)> log)
      : dispatch_(std::make_shared<Dispatch>(loop)), log_(std::move(log)) {}
  ~PosixPlatform() override {
    dispatch_->stop();
    if (engine_) yglink::embed::stop(*engine_);
    // A game may end right after this: what is on its way (leaving a room) gets a moment to go out.
    const auto until = Clock::now() + std::chrono::milliseconds(500);
    for (const auto& one : sockets_) if (const auto s = one.lock()) s->waitEnd(until);
  }
  void http(HttpRequest request, std::function<void(HttpReply)> done) override {
    start([dispatch = dispatch_, request = std::move(request), done = std::move(done)] {
      HttpReply reply;
      try { reply = fetch(request); } catch (...) { reply = {}; }
      dispatch->post([done, reply = std::move(reply)] { if (done) done(reply); });
    });
  }
  std::unique_ptr<Ws> connect(const std::string& url, size_t maximum, WsHandlers on) override {
    auto socket = std::make_shared<Socket>(dispatch_, maximum, std::move(on));
    sockets_.erase(std::remove_if(sockets_.begin(), sockets_.end(), [](const auto& one) { return one.expired(); }), sockets_.end());
    sockets_.push_back(socket);
    start([socket, url] { socket->run(url); });
    return std::make_unique<PosixWs>(std::move(socket));
  }
  bool openBrowser(const std::string& url) override {
    Url parsed;
    if (!parsed.parse(url, "https://")) return false;
#ifdef __APPLE__
    const char* program = "/usr/bin/open";
    char** environment = *_NSGetEnviron();
#else
    const char* program = "/usr/bin/xdg-open";
    char** environment = environ;
#endif
    char* const arguments[] = {const_cast<char*>(program), const_cast<char*>(url.c_str()), nullptr};
    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    for (int fd = 0; fd < 3; ++fd) posix_spawn_file_actions_addopen(&files, fd, "/dev/null", O_RDWR, 0);
    pid_t pid = 0;
    const bool opened = posix_spawn(&pid, program, &files, nullptr, arguments, environment) == 0;
    posix_spawn_file_actions_destroy(&files);
    // xdg-open may stay until the browser closes.
    if (opened) start([pid] { while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {} });
    return opened;
  }
  std::string random(size_t bytes) override {
    std::string out(bytes, '\0');
    return yglink::random_bytes(out.data(), bytes) ? out : "";
  }
  std::string loadSecret(const std::string& name) override { return load(name); }
  void saveSecret(const std::string& name, const std::string& value) override { save(name, value); }
  std::shared_ptr<void> lock(const std::string& name) override {
    const std::string path = fileFor(name, ".lock");
    const int fd = path.empty() ? -1 : open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return std::make_shared<int>(0);  // no such lock here: one copy alone works as ever
    if (flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK) { close(fd); return nullptr; }
    return std::shared_ptr<int>(new int(fd), [](int* held) { close(*held); delete held; });
  }
  std::string nativeConfig() override {
    char path[4096];
#ifdef __APPLE__
    uint32_t n=sizeof path;
    if (_NSGetExecutablePath(path,&n)) return "{}";
#else
    const auto n=readlink("/proc/self/exe",path,sizeof path-1);
    if (n<=0 || n>=int64_t(sizeof path-1)) return "{}";
    path[n]=0;
#endif
    std::ifstream file(std::filesystem::path(path).parent_path()/"yougame-native.json",std::ios::binary);
    std::string text(65537,'\0'); file.read(text.data(),std::streamsize(text.size()));
    if (file.gcount()>65536) return "{}";
    text.resize(size_t(file.gcount())); return text;
  }
  std::string replayDataDir(const std::string& overrideDir) override {
    char path[4096];
#ifdef __APPLE__
    uint32_t n = sizeof path;
    if (_NSGetExecutablePath(path, &n)) return {};
    char real[4096];
    if (!realpath(path, real)) return {};
    const std::string exe = std::filesystem::path(real).parent_path().u8string();
#else
    const auto n = readlink("/proc/self/exe", path, sizeof path - 1);
    if (n <= 0 || n >= ssize_t(sizeof path - 1)) return {};
    path[n] = 0;
    const std::string exe = std::filesystem::path(path).parent_path().u8string();
#endif
    const char* data = std::getenv("YOUGAME_DATA");
    return replayRoot(exe, data ? data : "", overrideDir);
  }
  ReplayScan scanReplays(const std::string& d, const std::string& f, const ReplayExpired& expired) override { return scanReplayFiles(d, f, expired); }
  bool readReplay(const std::string& d, const std::string& f, const ReplayFile& s, std::string& b, const ReplayExpired& expired) override { return readReplayFile(d, f, s, b, expired); }
  bool removeReplay(const std::string& d, const std::string& f, const ReplayFile& s) override { return removeReplayFile(d, f, s); }
  ReplayJournalFile replayJournal(const std::string& key) override {
    const char* data = std::getenv("YOUGAME_DATA");
    if (!data || !*data) return openReplayJournal(folder(), key);
    const auto root = replayDataDir("");
    return root.empty() ? ReplayJournalFile{} : openReplayJournal(root + "/.yougame-online", key);
  }
  std::string programSha256() override {
#ifdef __APPLE__
    char path[4096];
    uint32_t length = sizeof path;
    if (_NSGetExecutablePath(path, &length) != 0) return {};
#else
    const char* path = "/proc/self/exe";
#endif
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    struct stat st{};
    void* bytes = fstat(fd, &st) == 0 && st.st_size > 0 ? mmap(nullptr, size_t(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
    close(fd);
    if (bytes == MAP_FAILED) return {};
    const std::string out = sha256(bytes, size_t(st.st_size));
    munmap(bytes, size_t(st.st_size));
    return out;
  }
  bool startLinks(Handles* game, Handles* engine, std::function<void(std::string)> line) override {
    if (engine_) yglink::embed::stop(*engine_);
    engine_.reset();
    yglink::PosixLease ends;
    if (!ends.create(folder())) return false;
    const auto handles = [](const std::array<int, 3>& fds) { return Handles{uint64_t(fds[0]), uint64_t(fds[1]), uint64_t(fds[2])}; };
    *game = handles(ends.game);
    *engine = handles(ends.helper);
    engine_ = yglink::embed::start([dispatch = dispatch_, line = std::move(line)](std::string text) {
      dispatch->post([line, text = std::move(text)] { line(text); });
    }, engine->section, engine->toApp, engine->toGame);
    if (!engine_) return false;
    ends.game = ends.helper = {-1, -1, -1};  // the game's and the engine's now
    return true;
  }
  void links(const std::string& command) override { if (engine_) yglink::embed::command(*engine_, command); }
  void log(const std::string& text) override {
    dispatch_->post([callback = log_, text] { if (callback) callback(text); });
  }
  std::vector<std::string> queued(const std::string& name) override {
    std::vector<std::string> out;
    const std::string path = queueFolder(name);
    DIR* dir = path.empty() ? nullptr : opendir(path.c_str());
    if (!dir) return out;
    const time_t stale = time(nullptr) - 3600;
    while (const dirent* entry = readdir(dir)) {
      const std::string file = entry->d_name;
      if (plainName(file)) {
        out.push_back(file);
      } else if (file.find(".new-") != std::string::npos) {  // a save that never finished
        struct stat st{};
        const std::string full = path + "/" + file;
        if (lstat(full.c_str(), &st) == 0 && st.st_mtime < stale) unlink(full.c_str());
      }
    }
    closedir(dir);
    return out;
  }
  std::string loadQueued(const std::string& name, const std::string& file) override {
    const std::string path = queueFolder(name);
    return path.empty() || !plainName(file) ? "" : readSmall(path + "/" + file, QUEUED_MOST, O_NOFOLLOW);
  }
  bool saveQueued(const std::string& name, const std::string& file, const std::string& bytes) override {
    const std::string path = queueFolder(name);
    if (path.empty() || !plainName(file) || bytes.empty() || bytes.size() > QUEUED_MOST) return false;
    std::string mark;
    for (const unsigned char c : random(4)) {
      mark += "0123456789abcdef"[c >> 4];
      mark += "0123456789abcdef"[c & 15];
    }
    const std::string to = path + "/" + file, fresh = to + ".new-" + mark;
    const int fd = open(fresh.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    size_t done = 0;
    while (done < bytes.size()) {
      const ssize_t n = write(fd, bytes.data() + done, bytes.size() - done);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      done += size_t(n);
    }
    const bool whole = done == bytes.size() && fsync(fd) == 0;
    if (close(fd) == 0 && whole && rename(fresh.c_str(), to.c_str()) == 0) return true;
    unlink(fresh.c_str());
    return false;
  }
  void dropQueued(const std::string& name, const std::string& file) override {
    const std::string path = queueFolder(name);
    if (!path.empty() && plainName(file)) unlink((path + "/" + file).c_str());
  }
  std::string env(const std::string& name) override {
    const char* value = std::getenv(name.c_str());
    return value ? value : "";
  }
  std::string readFile(const std::string& path, size_t most) override { return readSmall(path, most, 0); }
private:
  std::shared_ptr<Dispatch> dispatch_;
  std::function<void(const std::string&)> log_;
  std::shared_ptr<yglink::embed::Engine> engine_;
  std::vector<std::weak_ptr<Socket>> sockets_;
};
}  // namespace

std::unique_ptr<ygonline::Platform> makePlatform(ygonline::Loop& loop, std::function<void(const std::string&)> log) {
  if (!curl().ready) return {};
  return std::make_unique<PosixPlatform>(loop, std::move(log));
}
#endif // YGONLINE_REPLAY_FILES_ONLY
