#include <cstdlib>
#include <fstream>
#include <map>
#include "player_key.hpp"
using namespace ygonline;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAILED line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
struct Clock : Loop { int64_t at = 0; int64_t now() const override { return at; } };
struct Store : Platform {
  std::map<std::string, std::string> kept;
  std::map<std::string, std::weak_ptr<void>> locks;
  int made = 0;
  std::string random(size_t n) override { return std::string(n, static_cast<char>(++made)); }
  std::string loadSecret(const std::string& name) override { return kept[name]; }
  void saveSecret(const std::string& name, const std::string& value) override { kept[name] = value; }
  std::shared_ptr<void> lock(const std::string& name) override {
    if (name.find('\\') != std::string::npos) return nullptr;
    if (locks[name].lock()) return nullptr;
    auto p = std::make_shared<int>(0); locks[name] = p; return p;
  }
  void http(HttpRequest, std::function<void(HttpReply)>) override {}
  std::unique_ptr<Ws> connect(const std::string&, size_t, WsHandlers) override { return nullptr; }
  bool openBrowser(const std::string&) override { return false; }
  std::string programSha256() override { return ""; }
  bool startLinks(Handles*, Handles*, std::function<void(std::string)>) override { return false; }
  void links(const std::string&) override {}
  void log(const std::string&) override {}
};
int main() {
  std::ifstream file("tests/player-seat-vector.json");  // run.sh runs from the online folder
  std::string data((std::istreambuf_iterator<char>(file)), {});
  auto vector = json::parseLoose(data); CHECK(vector);
  Clock loop; Store store;
  int64_t now = *vector->integer("now", 0, INT64_MAX);
  PlayerKeys keys(loop, store, "https://yougame.co", [&] { return now; });
  const auto request = *json::parseLoose(Object().str("profile", *vector->str("profile")).str("session", *vector->str("session")).text());
  Answer answer; int answers = 0, fetches = 0;
  auto done = [&](Answer a) { answer = a; ++answers; };
  auto offline = [&](std::string, std::function<void(HttpReply)> cb) { ++fetches; cb({}); };
  keys.seat("toy", request, "", offline, done);
  auto out = json::parseLoose(answer.result); CHECK(out && answer.ok && fetches == 0);
  // omc's complete receipt, host seat: seed 01 repeated, session seed 03, seat 0.
  CHECK(out->str("player") == vector->str("player"));
  CHECK(out->str("delegation") == vector->str("delegation"));
  CHECK(out->integer("notAfter", 0, INT64_MAX) == vector->integer("notAfter", 0, INT64_MAX));
  const std::string guest = *out->str("player");
  keys.seat("toy", request, "account-a", offline, done);
  out = json::parseLoose(answer.result); CHECK(out->str("player") != guest && !out->get("voucher"));
  const std::string account = *out->str("player");
  PlayerKeys second(loop, store, "https://yougame.co", [&] { return now; });
  second.seat("toy", request, "account-a", offline, done);
  CHECK(json::parseLoose(answer.result)->str("player") == account);
  keys.seat("toy", request, "account-b", offline, done);
  CHECK(json::parseLoose(answer.result)->str("player") != account);
  std::function<void(HttpReply)> late;
  keys.seat("toy", request, "account-a", [&](std::string body, auto cb) {
    CHECK(json::parseLoose(body)->str("proof")->size() == 128); late = cb;
  }, done);
  int before = answers; loop.at = 2999; loop.turn(); CHECK(answers == before);
  loop.at = 3000; loop.turn(); CHECK(answers == before + 1);
  CHECK(!json::parseLoose(answer.result)->get("voucher"));
  late({200, Object().flag("ok", true).str("voucher", "abcd").num("until", now + 30 * 86400 - 300).text(), 0});
  CHECK(answers == before + 1);
  int fetched = fetches;
  keys.seat("toy", request, "account-a", offline, done);
  CHECK(fetches == fetched && json::parseLoose(answer.result)->str("voucher") == "abcd");
  now += 20 * 86400; // renewed behind one that still holds
  keys.seat("toy", request, "account-a", [&](std::string, auto cb) { late = cb; }, done);
  before = answers; ++loop.at; loop.turn();
  CHECK(answers == before + 1 && json::parseLoose(answer.result)->str("voucher") == "abcd");
  late({200, Object().flag("ok", true).str("voucher", "ef01").num("until", now + 30 * 86400 - 300).text(), 0});
  keys.seat("toy", request, "account-a", offline, done);
  CHECK(fetches == fetched && json::parseLoose(answer.result)->str("voucher") == "ef01");
  now += 29 * 86400;
  keys.seat("toy", request, "account-a", offline, done);
  CHECK(fetches == fetched + 1 && !json::parseLoose(answer.result)->get("voucher"));
  // A wrong clock: the site says its time, and the proof is signed once more with it.
  const int64_t site = now + 4000;
  std::vector<int64_t> times;
  keys.seat("toy", request, "account-a", [&](std::string body, auto cb) {
    times.push_back(*json::parseLoose(body)->integer("time", 0, INT64_MAX));
    if (times.back() != site) return cb({400, Object().str("code", "clock").num("time", site).text(), 0});
    cb({200, Object().flag("ok", true).str("voucher", "cc").num("until", site + 30 * 86400 - 300).text(), 0});
  }, done);
  out = json::parseLoose(answer.result);
  CHECK((times == std::vector<int64_t>{now, site}) && out->str("voucher") == "cc");
  CHECK(out->integer("notAfter", 0, INT64_MAX) == site + 12 * 3600);
  const std::string lockName = "https://yougame.co/player/toy/toy@0/racing";
  auto held = store.lock(lockName);
  second.seat("toy", request, "racing", offline, done); before = answers;
  CHECK(answers == before);
  store.kept[lockName] = std::string(64, '1'); held.reset(); loop.at += 25; loop.turn();
  CHECK(answers == before + 1 && store.kept[lockName] == std::string(64, '1'));
  auto bad = *json::parseLoose(Object().str("profile", "bad\n").str("session", *vector->str("session")).text());
  keys.seat("toy", bad, "", offline, done); CHECK(!answer.ok);
  auto printable = *json::parseLoose(Object().str("profile", "pad\\profile").str("session", *vector->str("session")).text());
  keys.seat("toy", printable, "", offline, done); CHECK(answer.ok);
  CHECK(!store.kept["https://yougame.co/player/toy/pad\\profile/guest"].empty());
  // A signed-in test guest shares neither the offline guest nor the account key.
  // Relaunches in the same scope retain the seat. A different scope gets another.
  const int calls = fetches;
  const auto testSeat = [&](PlayerKeys& owner, char scope) {
    owner.seat("toy", request, "", offline, done, 3000, std::string(64, scope));
    const auto seat = json::parseLoose(answer.result);
    CHECK(answer.ok && seat && seat->flag("testReplaySeat") == true && !seat->get("voucher"));
    return *seat->str("player");
  };
  const auto test = testSeat(keys, 'a');
  CHECK(test != guest && test != account && testSeat(second, 'a') == test);
  CHECK(testSeat(keys, 'b') != test && fetches == calls);
  std::puts("player key: ok");
}
