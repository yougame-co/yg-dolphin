// The stdio relay test's platform: offline, no network, browser or credential store. Every request
// the library makes goes to the app through the game's stdio, so none of these is reached for one.
#include <chrono>
#include <thread>
#include <map>
#include <mutex>
#include "win.hpp"
std::string readNativeConfig() { return "{}"; }
namespace {
using namespace ygonline;
struct Offline : Platform {
  std::mutex m;
  std::map<std::string, std::string> kept;
  std::map<std::string, std::weak_ptr<void>> locks;
  int made = 0;
  void http(HttpRequest, std::function<void(HttpReply)> done) override { done({}); }
  std::unique_ptr<Ws> connect(const std::string&, size_t, WsHandlers) override { return nullptr; }
  bool openBrowser(const std::string&) override { return false; }
  std::string random(size_t n) override { std::lock_guard g(m); return std::string(n, static_cast<char>(++made)); }
  std::string loadSecret(const std::string& name) override {
    // A stalled I/O task already on the loop when the game quits.
    if (name.find("/stall-loop") != std::string::npos) std::this_thread::sleep_for(std::chrono::seconds(4));
    std::lock_guard g(m); return kept[name];
  }
  void saveSecret(const std::string& name, const std::string& value) override { std::lock_guard g(m); kept[name] = value; }
  std::shared_ptr<void> lock(const std::string& name) override {
    std::lock_guard g(m);
    if (locks[name].lock()) return nullptr;
    auto p = std::make_shared<int>(0); locks[name] = p; return p;
  }
  std::string programSha256() override { return ""; }
  bool startLinks(Handles*, Handles*, std::function<void(std::string)>) override { return false; }
  void links(const std::string&) override {}
  void log(const std::string&) override {}
};
}
std::unique_ptr<ygonline::Platform> makePlatform(ygonline::Loop&,std::function<void(const std::string&)>) { return std::make_unique<Offline>(); }
