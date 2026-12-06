// Match results with a fake computer: every results log gets the receipt, a log that is away keeps it on disk until
// it lands, a log that refuses it lets it go, and the queue's caps hold. Exits 0 when all pass.
#include <cstdio>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "host.hpp"

using namespace ygonline;

namespace {
int failures = 0;
#define CHECK(what)                                                    \
  do {                                                                 \
    if (!(what)) {                                                     \
      std::printf("FAIL line %d: %s\n", __LINE__, #what);              \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

class TestLoop final : public Loop {
public:
  int64_t clock = 0, wallClock = 1'800'000'000'000;
  int64_t now() const override { return clock; }
  int64_t wall() const override { return wallClock; }
  void pass(int64_t ms) {
    for (int64_t step = 0; step < ms; step += 500) {
      clock += 500;
      wallClock += 500;
      turn();
      turn();
    }
  }
};

class FakePlatform final : public Platform {
public:
  explicit FakePlatform(Loop& loop) : loop(&loop) {}
  Loop* loop;
  std::vector<HttpRequest> sent;
  std::map<std::string, std::deque<int>> replies;  // by URL; 0 (no answer) when none is left
  std::map<std::string, std::string> files, variables, other;
  bool blocked = false;

  void http(HttpRequest request, std::function<void(HttpReply)> done) override {
    sent.push_back(request);
    HttpReply reply;
    auto& next = replies[request.url];
    if (!next.empty()) {
      reply.status = next.front();
      next.pop_front();
    }
    loop->post([done, reply] { done(reply); });
  }
  std::unique_ptr<Ws> connect(const std::string&, size_t, WsHandlers) override { return nullptr; }
  bool openBrowser(const std::string&) override { return false; }
  std::string random(size_t bytes) override { return std::string(bytes, '\x5a'); }
  std::string loadSecret(const std::string&) override { return {}; }
  void saveSecret(const std::string&, const std::string&) override {}
  std::shared_ptr<void> lock(const std::string&) override { return blocked ? nullptr : std::make_shared<int>(0); }
  std::string programSha256() override { return {}; }
  bool startLinks(Handles*, Handles*, std::function<void(std::string)>) override { return false; }
  void links(const std::string&) override {}
  void log(const std::string& text) override { std::printf("  log: %s\n", text.c_str()); }
  std::vector<std::string> queued(const std::string& folder) override {
    std::vector<std::string> out;
    for (const auto& [key, _] : files)
      if (key.rfind(folder + "/", 0) == 0) out.push_back(key.substr(folder.size() + 1));
    return out;
  }
  std::string loadQueued(const std::string& folder, const std::string& name) override {
    const auto it = files.find(folder + "/" + name);
    return it == files.end() ? "" : it->second;
  }
  bool saveQueued(const std::string& folder, const std::string& name, const std::string& bytes) override {
    files[folder + "/" + name] = bytes;
    return true;
  }
  void dropQueued(const std::string& folder, const std::string& name) override { files.erase(folder + "/" + name); }
  std::string env(const std::string& name) override { return variables.count(name) ? variables[name] : ""; }
  std::string readFile(const std::string& path, size_t most) override {
    return other.count(path) && other[path].size() <= most ? other[path] : "";
  }
};

const std::string YOUGAME = "https://yougame.co/api/results/receipts";
const std::string MM = "http://100.64.0.7:7000/results/receipts";
const std::string ONE = "https://one.example/results/receipts", TWO = "https://two.example/log/receipts";

size_t sentTo(const FakePlatform& p, const std::string& url) {
  size_t n = 0;
  for (const auto& r : p.sent) n += r.url == url;
  return n;
}
std::string request(int id, const std::string& receiptHex) {
  return "yg {\"id\":" + std::to_string(id) + ",\"type\":\"matchReceipt\",\"receipt\":\"" + receiptHex + "\"}\n";
}
std::string entry(const std::string& url, const std::string& hex, int64_t added, int64_t next) {
  return Object().str("url", url).str("receipt", hex).num("added", added).num("tries", 1).num("next", next).text();
}
}  // namespace

int main() {
  // Every log, then a 503 that is kept and lands on a later try, and a 400 that is let go.
  {
    TestLoop loop;
    FakePlatform p(loop);
    std::vector<std::string> said;
    p.other["/tmp/omc-session.json"] = R"({"matchmaker":"mm","results":"http://100.64.0.7:7000/results/"})";
    p.variables["OMC_SESSION"] = "/tmp/omc-session.json";
    // A refused URL (an account in it, not http) and one past the four logs never get it.
    p.variables["YOUGAME_RESULTS_LOGS"] = ONE + ", https://me@bad.example/r ftp://x/y\n" + TWO + "," + YOUGAME + " https://five.example/r";
    p.replies[YOUGAME] = {201};
    p.replies[MM] = {503, 201};
    p.replies[ONE] = {400};
    p.replies[TWO] = {200};
    Host host(loop, p, false, [&](const std::string& line) { said.push_back(line); });
    host.line(request(1, "0a0b0c0d"));  // no hello: results need none
    loop.turn();
    loop.turn();
    CHECK(p.sent.size() == 4);
    CHECK(sentTo(p, YOUGAME) == 1 && sentTo(p, MM) == 1 && sentTo(p, ONE) == 1 && sentTo(p, TWO) == 1);
    CHECK(sentTo(p, "https://five.example/r") == 0);
    for (const auto& r : p.sent) CHECK(r.body == std::string("\x0a\x0b\x0c\x0d", 4) && r.bearer.empty());
    CHECK(said.size() == 1 && said[0].find("\"re\":1,\"ok\":true") != std::string::npos &&
          said[0].find("\"added\":true") != std::string::npos);
    CHECK(p.files.size() == 1);  // only the 503's copy waits
    CHECK(p.files.begin()->second.find(MM) != std::string::npos);
    loop.pass(29'000);
    CHECK(sentTo(p, MM) == 1);
    loop.pass(2'000);
    CHECK(sentTo(p, MM) == 2);
    CHECK(p.files.empty());
  }
  // YouGame away: the game hears unavailable with the receipt queued, and the next run sends it.
  {
    TestLoop loop;
    FakePlatform p(loop);
    std::vector<std::string> said;
    {
      Host host(loop, p, false, [&](const std::string& line) { said.push_back(line); });
      host.line(request(7, "ff"));
      loop.turn();
      loop.turn();
      CHECK(said.size() == 1 && said[0].find("\"code\":\"unavailable\"") != std::string::npos &&
            said[0].find("\"queued\":1") != std::string::npos);
      CHECK(p.files.size() == 1);
    }
    TestLoop restarted;  // the next run of the game
    restarted.wallClock = loop.wallClock + 3'600'000;
    p.loop = &restarted;
    p.replies[YOUGAME] = {201};
    Host next(restarted, p, false, [](const std::string&) {});
    restarted.pass(11'000);
    CHECK(sentTo(p, YOUGAME) == 2);
    CHECK(p.files.empty());
  }
  // Another copy holds the queue: this one leaves it alone.
  {
    TestLoop loop;
    FakePlatform p(loop);
    p.blocked = true;
    p.files["results/00000000000000aa-11111111"] = entry(YOUGAME, "aa", loop.wallClock, 0);
    Host host(loop, p, false, [](const std::string&) {});
    loop.pass(11'000);
    CHECK(p.sent.empty() && p.files.size() == 1);
  }
  // The caps: 14 days, 64 receipts, 2 MB.
  {
    TestLoop loop;
    FakePlatform p(loop);
    const int64_t later = loop.wallClock + 86'400'000;
    char name[40];
    for (int i = 0; i < 70; ++i) {
      std::snprintf(name, sizeof name, "results/%016x-00000000", i + 1);
      p.files[name] = entry(YOUGAME, "aa", loop.wallClock - 1000 + i, later);
    }
    p.files["results/00000000000000ff-00000000"] = entry(YOUGAME, "aa", loop.wallClock - 15LL * 86'400'000, later);
    Host host(loop, p, false, [](const std::string&) {});
    loop.pass(11'000);
    CHECK(p.files.size() == 64);
    CHECK(!p.files.count("results/00000000000000ff-00000000"));  // too old
    CHECK(!p.files.count("results/0000000000000001-00000000"));  // the oldest went first
    CHECK(p.files.count("results/0000000000000046-00000000"));   // the newest stays
    CHECK(p.sent.empty());                                       // none was due

    p.files.clear();
    const std::string big(65'536, 'a');  // 32 KB receipts
    for (int i = 0; i < 40; ++i) {
      std::snprintf(name, sizeof name, "results/%016x-00000000", i + 1);
      p.files[name] = entry(YOUGAME, big, loop.wallClock - 1000 + i, later);
    }
    p.replies[YOUGAME] = {201};
    host.line(request(2, "bb"));
    loop.turn();
    loop.turn();
    size_t bytes = 0;
    for (const auto& [_, body] : p.files) bytes += body.size();
    CHECK(bytes <= 2 * 1024 * 1024 && p.files.size() < 40 && p.files.size() > 25);
    CHECK(!p.files.count("results/0000000000000001-00000000"));
  }
  std::printf(failures ? "%d failed\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
