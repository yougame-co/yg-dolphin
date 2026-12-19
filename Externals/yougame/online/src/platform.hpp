// What the library needs from the computer it runs on. win.cpp is the real one; the tests fake it.
// Every callback arrives on the loop's thread.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ygonline {
// More request headers, name and value. A name that isn't a token, or a value with a control character, fails the request.
using Headers = std::vector<std::pair<std::string, std::string>>;
inline bool headersOk(const Headers& headers) {
  for (const auto& [name, value] : headers) {
    if (name.empty()) return false;
    for (const char c : name) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-')) return false;
    for (const unsigned char c : value) if (c < 32 || c == 127) return false;
  }
  return true;
}
struct HttpRequest {
  std::string method = "GET", url, type, body;  // type: the body's content type
  std::string bearer;                           // the player's access token, or empty
  Headers headers;
  std::shared_ptr<std::atomic<bool>> cancelled; // abort an in-flight replay when its session ends
};
struct HttpReply {
  int status = 0;  // 0: no answer (offline, refused, timed out)
  std::string body;
  int retryAfter = 0;  // seconds, when the server says
};

struct WsHandlers {
  std::function<void()> open;
  std::function<void(std::string)> message;  // text frames; a binary frame closes with 1003
  // Exactly once. 1006 with `failed`: the connection dropped or never opened.
  std::function<void(int code, std::string reason, bool failed)> close;
  // Before that close, when the server answered the upgrade with an HTTP status instead: the status and up to 4 KB of
  // its body. Optional.
  std::function<void(int status, std::string body)> refused;
};
class Ws {
public:
  virtual ~Ws() = default;
  virtual bool send(const std::string& text) = 0;  // false: not open, or too much is waiting
  virtual void close(int code, const std::string& reason) = 0;
};

// The datagram section's handles, as values valid in this process (desktop/native/link/src/ring.hpp).
struct Handles {
  uint64_t section = 0, toApp = 0, toGame = 0;
};

// Optional monotonic shutdown deadline, shared by the whole final scan.
using ReplayExpired = std::function<bool()>;
struct ReplayFile {
  std::string name, id;
  uint64_t size = 0, modified = 0;
  int64_t birth = 0; // Unix milliseconds; 0 when unavailable
  bool plain = true; // regular, not a hard link; false entries are still judged once
  int64_t written = 0; // last write, Unix milliseconds
};
struct ReplayScan {
  bool available = false, refused = false;
  std::vector<ReplayFile> files;
  std::vector<std::string> inaccessible; // listed, but identity could not be established
};
// A short, nonblocking read/modify/replace transaction. The closure owns the lock on
// a separate file so renaming the journal never unlocks it. Never held over HTTP.
struct ReplayJournalFile {
  static constexpr size_t limit = 65536;
  std::string text;
  std::function<bool(const std::string&)> replace;
  bool busy = false;
};
struct RecordRoom { std::string code; bool over = false; };

class Platform {
public:
  virtual ~Platform() = default;
  virtual void http(HttpRequest request, std::function<void(HttpReply)> done) = 0;
  virtual std::unique_ptr<Ws> connect(const std::string& url, size_t maxMessageBytes, WsHandlers on) = 0;
  // The same, with more upgrade request headers (a signed queue socket's). A platform without them fails it.
  virtual std::unique_ptr<Ws> connectWith(const std::string& url, size_t maxMessageBytes, WsHandlers on, const Headers& headers) {
    if (headers.empty()) return connect(url, maxMessageBytes, std::move(on));
    if (on.close) on.close(1006, "", true);
    return nullptr;
  }
  virtual bool openBrowser(const std::string& url) = 0;
  virtual std::string random(size_t bytes) = 0;  // raw bytes
  // Sign-ins and player seeds, in the operating system's own credential store.
  virtual std::string loadSecret(const std::string& name) = 0;
  virtual void saveSecret(const std::string& name, const std::string& value) = 0;  // empty: forget it
  // Held by one copy of the game at a time, until the last reference goes. Null: another copy has it.
  virtual std::shared_ptr<void> lock(const std::string& name) = 0;
  virtual std::string nativeConfig() { return "{}"; } // yougame-native.json beside the executable
  std::string replayBase; // optional game data root, set before the first host session
  virtual std::string replayDataDir(const std::string&) { return {}; }
  virtual ReplayScan scanReplays(const std::string&, const std::string&, const ReplayExpired&) { return {}; }
  virtual bool readReplay(const std::string&, const std::string&, const ReplayFile&, std::string&, const ReplayExpired&) { return false; }
  virtual bool removeReplay(const std::string&, const std::string&, const ReplayFile&) { return false; }
  virtual ReplayJournalFile replayJournal(const std::string&) { return {}; }
  // Process registrations share the user's state folder, even for copies
  // with different YOUGAME_DATA values overriding the same replay path.
  virtual ReplayJournalFile replayWatch(const std::string& key) { return replayJournal(key); }
  virtual std::string programSha256() = 0;  // lower-case hex of the running program's file
  // The link engine (the app's yougame-links, inside this process). One engine and one section per
  // call; `line` gets each answer and event. False: this computer can't run it.
  virtual bool startLinks(Handles* game, Handles* engine, std::function<void(std::string)> line) = 0;
  virtual void links(const std::string& command) = 0;  // one JSON object
  virtual void log(const std::string& text) = 0;       // never a token, code, ticket or address
  // Files a match driver leaves for the library (its Receipts folder); UTF-8 paths. Defaults use
  // std::filesystem (match.cpp). listFiles: regular files ending in `suffix`, oldest name first.
  virtual std::vector<std::string> listFiles(const std::string& dir, const std::string& suffix);
  virtual std::string readFile(const std::string& path, size_t max);  // empty: missing or over max
  virtual bool removeFile(const std::string& path);
};
}  // namespace ygonline
