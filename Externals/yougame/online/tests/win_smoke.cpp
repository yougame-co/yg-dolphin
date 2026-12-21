// Run on Windows. The output deliberately contains only status, lengths and booleans.
#include "win.hpp"

#ifdef _WIN32
#include <windows.h>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <thread>
#include "json.hpp"
#include "replays.hpp"

namespace {
bool longJournal() {
  namespace fs = std::filesystem;
  const auto root = fs::current_path() / ("replay-smoke-" + std::to_string(GetCurrentProcessId()));
  const fs::path extended(L"\\\\?\\" + root.wstring());
  if (!fs::create_directory(extended)) return false;
  auto dir = root;
  while (dir.native().size() < MAX_PATH) dir /= L"replay-data";
  fs::create_directories(fs::path(L"\\\\?\\" + dir.wstring()));
  const auto journal = dir.u8string() + "/.yougame-online";
  const std::string key(64, 'a');
  bool saved = false;
  {
    auto file = ygonline::openReplayJournal(journal, key);
    saved = file.replace && file.replace("{}");
  }
  const bool ok = saved && ygonline::openReplayJournal(journal, key).text == "{}";
  fs::remove_all(extended);
  return ok;
}
void closeHandles(ygonline::Handles h) {
  for (uint64_t value : {h.section, h.toApp, h.toGame})
    if (value) CloseHandle(reinterpret_cast<HANDLE>(uintptr_t(value)));
}
std::string attach(const ygonline::Handles& h) {
  return "{\"op\":\"attach\",\"id\":1,\"section\":" + std::to_string(h.section) +
      ",\"toApp\":" + std::to_string(h.toApp) + ",\"toGame\":" + std::to_string(h.toGame) + "}";
}
}  // namespace

int main() {
  try {
    const bool journalOk = longJournal();
    std::cout << "long_journal_ok=" << journalOk << '\n';
    ygonline::Loop loop;
    auto first = makePlatform(loop, [](const std::string&) {});
    auto second = makePlatform(loop, [](const std::string&) {});
    bool httpDone = false, wsDone = false;
    bool attachDone[2]{}, attachOk[2]{};
    int httpStatus = 0, wsCode = 1006;
    size_t bodyLength = 0;
    bool wsFailed = true;
    ygonline::HttpRequest get;
    get.url = "https://staging.yougame.co/oauth/game-client?game=project-rollback";
    first->http(std::move(get), [&](ygonline::HttpReply reply) {
      httpDone = true;
      httpStatus = reply.status;
      bodyLength = reply.body.size();
    });
    ygonline::Handles games[2], engines[2];
    for (size_t i = 0; i < 2; ++i) {
      auto& platform = i ? second : first;
      const bool started = platform->startLinks(&games[i], &engines[i], [&, i](std::string line) {
        const auto value = yglink::json::parse(line);
        if (value && value->integer("re", 1, 1)) {
          attachDone[i] = true;
          attachOk[i] = value->flag("ok").value_or(false);
        }
      });
      if (started) platform->links(attach(engines[i]));
      else attachDone[i] = true;
    }
    const std::string name = "online-win-smoke-" + std::to_string(GetCurrentProcessId());
    std::string test = "YouGame online smoke";
    first->saveSecret(name, test);
    std::string loaded = first->loadSecret(name);
    const bool secretOk = loaded == test;
    first->saveSecret(name, "");
    std::string erased = first->loadSecret(name);
    const bool eraseOk = erased.empty();
    for (auto* value : {&test, &loaded, &erased})
      if (!value->empty()) SecureZeroMemory(value->data(), value->size());
    // No loop is running here: hashing is allowed to block this console's main thread.
    const size_t hashLength = first->programSha256().size();
    ygonline::WsHandlers on;
    on.close = [&](int code, std::string, bool failed) {
      wsCode = code; wsFailed = failed; wsDone = true;
    };
    auto socket = first->connect("wss://rooms-staging.yougame.co/match", 1024 * 1024, std::move(on));
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(40);
    while (std::chrono::steady_clock::now() < until) {
      loop.turn();
      if (httpDone && wsDone && attachDone[0] && attachDone[1]) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!wsDone) {
      socket->close(1000, "");
      const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(4);
      while (!wsDone && std::chrono::steady_clock::now() < end) {
        loop.turn();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    socket.reset();
    second.reset();
    first.reset();
    for (const auto& game : games) closeHandles(game);
    std::cout << "http_status=" << httpStatus << " body_length=" << bodyLength << '\n';
    std::cout << "attach1_ok=" << attachOk[0] << " attach2_ok=" << attachOk[1] << '\n';
    std::cout << "secret_ok=" << secretOk << " erased=" << eraseOk << '\n';
    std::cout << "program_hash_length=" << hashLength << '\n';
    std::cout << "ws_close=" << wsCode << " failed=" << wsFailed << '\n';
    const bool ok = journalOk && httpDone && attachOk[0] && attachOk[1] && secretOk && eraseOk &&
        hashLength == 64 && wsDone;
    return ok ? 0 : 1;
  } catch (...) {
    std::cout << "smoke_failed=1\n";
    return 1;
  }
}
#else
int main() { return 1; }
#endif
