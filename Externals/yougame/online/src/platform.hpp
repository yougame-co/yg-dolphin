// What the library needs from the computer it runs on. win.cpp is the real one; the tests fake it.
// Every callback arrives on the loop's thread.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ygonline {
struct HttpRequest {
  std::string method = "GET", url, type, body;  // type: the body's content type
  std::string bearer;                           // the player's access token, or empty
  // May be plain http:// (a matchmaker's results log on a private network). Never with a bearer.
  bool plain = false;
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

class Platform {
public:
  virtual ~Platform() = default;
  virtual void http(HttpRequest request, std::function<void(HttpReply)> done) = 0;
  virtual std::unique_ptr<Ws> connect(const std::string& url, size_t maxMessageBytes, WsHandlers on) = 0;
  virtual bool openBrowser(const std::string& url) = 0;
  virtual std::string random(size_t bytes) = 0;  // raw bytes
  // Sign-ins and player seeds, in the operating system's own credential store.
  virtual std::string loadSecret(const std::string& name) = 0;
  virtual void saveSecret(const std::string& name, const std::string& value) = 0;  // empty: forget it
  // Held by one copy of the game at a time, until the last reference goes. Null: another copy has it.
  virtual std::shared_ptr<void> lock(const std::string& name) = 0;
  virtual std::string programSha256() = 0;  // lower-case hex of the running program's file
  // The link engine (the app's yougame-links, inside this process). One engine and one section per
  // call; `line` gets each answer and event. False: this computer can't run it.
  virtual bool startLinks(Handles* game, Handles* engine, std::function<void(std::string)> line) = 0;
  virtual void links(const std::string& command) = 0;  // one JSON object
  virtual void log(const std::string& text) = 0;       // never a token, code, ticket or address

  // A few small files kept between starts (match results on their way), in a folder beside the library's own
  // state. folder and name: lower-case letters, digits and '-' only. Saving writes a new file and renames it, so a
  // crash never leaves half of one.
  virtual std::vector<std::string> queued(const std::string& folder) = 0;  // the names, in no order
  virtual std::string loadQueued(const std::string& folder, const std::string& name) = 0;  // empty: none
  virtual bool saveQueued(const std::string& folder, const std::string& name, const std::string& bytes) = 0;
  virtual void dropQueued(const std::string& folder, const std::string& name) = 0;
  // An environment variable, empty when unset; and a small file the player's own tools wrote (a matchmaker
  // client's OMC_SESSION), empty when missing or bigger than `most`.
  virtual std::string env(const std::string& name) = 0;
  virtual std::string readFile(const std::string& path, size_t most) = 0;
};
}  // namespace ygonline
