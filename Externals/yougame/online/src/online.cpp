// yougame_online.dll's one function: the yg_host that yougame.h calls for a game started on its own.
#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <thread>

#include "yougame.h"
#include "host.hpp"
#include "json_write.hpp"
#include "win.hpp"

namespace {
using Say = void (*)(void* to, const char* line, size_t len);

struct Session {
  ygonline::Loop loop;
  std::unique_ptr<ygonline::Platform> platform;
  std::unique_ptr<ygonline::Host> host;
  std::thread thread;
  std::atomic<bool> own{false};  // the app left this game's connections to us
};
// Never freed at process exit: a game that ends without yg_shutdown() must not wait for a thread there.
Session* session = nullptr;

// All are called from yougame.h's own thread.
int open(void* context, int staging, Say say, void* to) {
  if (session) return 0;
  try {
    auto s = std::make_unique<Session>();
    const auto tell = [say, to](const std::string& line) { say(to, line.data(), line.size()); };
    // The library's own log (links, sign-in) reaches the game's yg_config.log as a "log" push.
    s->platform = makePlatform(s->loop, [tell](const std::string& text) {
      tell("yg {\"push\":" + ygonline::Object().str("type", "log").str("text", text).text() + "}\n");
    });
    if (!s->platform) return 0;
    // Orca sets the context of its own copy of HOST before starting the SDK.
    const auto* data = static_cast<const char*>(context);
    s->host = std::make_unique<ygonline::Host>(s->loop, *s->platform, staging != 0, tell, data ? data : "");
    s->thread = std::thread([loop = &s->loop] { loop->run(); });
    session = s.release();
    return 1;
  } catch (...) {
    return 0;
  }
}
int write(void*, const char* line, size_t len) {
  if (!session) return 0;
  try {
    session->loop.post([s = session, text = std::string(line, len)] { s->host->line(text); });
    return 1;
  } catch (...) {
    return 0;
  }
}
void close(void*) {
  if (!session) return;
  std::unique_ptr<Session> s(session);
  session = nullptr;
  // A new refresh token on its way is kept first; a game never waits longer than this for it.
  s->loop.post([&s] {
    s->loop.after(3000, [&s] { s->loop.stop(); });
    s->host->end([&s] { s->loop.stop(); });
  });
  s->thread.join();
  s->host.reset();
  s->platform.reset();
}
void heard(void*, const char* line, size_t len) {
  if (!session) return;
  try {
    const std::string text(line, len);
    // Once agreed it stays so: a later hello without it must not split one run's calls between the two.
    if (ygonline::Host::leaves(text) == 1) session->own = true;
    if (ygonline::Host::concerns(text)) session->loop.post([s = session, text] { s->host->heard(text); });
  } catch (...) {
  }
}
int connects(void*, const char* line, size_t len) {
  if (!session) return 0;
  // yougame.h and yougame_net.h write {"id":N,"type":"..." first.
  const std::string head(line, len < 64 ? len : 64);
  const size_t type = head.find(",\"type\":\"");
  if (type == std::string::npos) return 0;
  // Match results take one path, app open or not: this library's, which keeps them on disk until every log has them.
  if (head.compare(type + 9, 13, "matchReceipt\"") == 0) return 1;
  return session->own && (head.compare(type + 9, 3, "net") == 0 || head.compare(type + 9, 6, "direct") == 0);
}
const yg_host HOST = {nullptr, open, write, close, heard, connects};
}  // namespace

#ifdef _WIN32
#define YG_EXPORT __declspec(dllexport)
#else
#define YG_EXPORT __attribute__((visibility("default")))
#endif
extern "C" YG_EXPORT const yg_host* yougame_online_host(int version) { return version == 1 || version == 2 ? &HOST : nullptr; }
