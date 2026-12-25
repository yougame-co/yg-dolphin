// The real host and together component against a site, clock and sockets entirely in memory.
#include "host.hpp"
#include <cassert>
#include <cstdio>
#include <map>

using namespace ygonline;
using V = json::Value;
static V value(const std::string& text) { auto v = json::parseLoose(text); assert(v); return *v; }
static std::string str(const V& v, const char* key) { return v.str(key).value_or(""); }
static int64_t num(const V& v, const char* key) { return v.integer(key, 0, 9007199254740991LL).value_or(-1); }
struct Clock : Loop {
  int64_t at = 1000;
  int64_t now() const override { return at; }
  void pump() { for (int n = 0; n < 12; ++n) turn(); }
  void pass(int64_t ms) { at += ms; pump(); }
};
struct Wire {
  WsHandlers on;
  std::vector<V> sent;
  std::vector<std::string>& events;
  int number, closed = 0;
  bool open = false, sendOK = true;
  Wire(std::vector<std::string>& e, int n) : events(e), number(n) {}
  std::string tag(const std::string& what) { return std::to_string(number) + ":" + what; }
  void opened() { open = true; events.push_back(tag("open")); on.open(); }
  void message(const V& v) { on.message(dump(v)); }
  void close(int code) { open = false; on.close(code, "fixture", code == 1006); }
  void answer(const V& m, const std::string& fields = R"("ok":true,"result":{})") {
    message(value("{\"id\":" + std::to_string(num(m, "id")) + "," + fields + "}"));
  }
};
struct Socket : Ws {
  std::shared_ptr<Wire> wire;
  explicit Socket(std::shared_ptr<Wire> w) : wire(std::move(w)) {}
  bool send(const std::string& text) override {
    if (!wire->open || !wire->sendOK) return false;
    auto m = value(text);
    wire->events.push_back(wire->tag("send " + str(m, "op")));
    wire->sent.push_back(m);
    return true;
  }
  void close(int code, const std::string&) override {
    wire->closed = code;
    wire->events.push_back(wire->tag("close"));
    wire->close(code);
  }
};
static HttpReply pass(const std::string& party = "p1", const std::string& lobby = "l1") {
  const auto entry = [](const std::string& id, const char* kind) {
    return id.empty() ? "null" : Object().str("id", id)
      .str("url", "wss://rooms-staging.yougame.co/" + std::string(kind) + "/" + id + "?pass=fixture")
      .str("expires_at", "2026-12-04T20:00:00Z").text();
  };
  return {200, Object().flag("ok", true).raw("party", entry(party, "party")).raw("lobby", entry(lobby, "lobby")).text(), 0};
}
static V push(const std::string& kind, const std::string& data, int rev = 1) {
  Object p;
  p.str("type", "together").num("v", 1).str("kind", kind);
  if (kind == "party" || kind == "lobby") p.num("rev", rev);
  return value(Object().raw("push", p.raw("data", data).text()).text());
}
static std::string party(const std::string& id = "p1", const std::string& lobby = "l1") {
  return Object().str("id", id).str("you", "m_me").str("leader", "m_me").raw("members", "[]")
    .raw("destination", lobby.empty() ? "null" : Object().str("kind", "lobby").str("id", lobby).text()).text();
}
static std::string chat(const std::string& id) {
  return Object().str("id", id).str("to", "game").str("from", "u-" + std::string(43, 'a'))
    .str("name", "Ada").str("body", "hello").num("at", 1796400000000).str("username", "not-for-together").text();
}
struct Site : Platform {
  std::vector<HttpRequest> asked;
  std::vector<std::shared_ptr<Wire>> wires;
  std::vector<std::string> events;
  std::map<std::string, std::string> secrets;
  HttpReply entry = pass(), history{200, R"({"messages":[],"newer":"2026-12-04T12:00:00Z","wait":15})", 0};
  bool holdPass = false, holdSay = false;
  int expired = 0;
  std::vector<std::function<void(HttpReply)>> held;
  void http(HttpRequest r, std::function<void(HttpReply)> done) override {
    asked.push_back(r);
    const auto path = r.url.substr(r.url.find('/', 8));
    if (path == "/api/parties/game-pass") {
      if (expired && expired--) return done({401, "{}", 0});
      if (holdPass) held.push_back(done); else done(entry);
    } else if (path == "/oauth/token") {
      done({200, R"({"access_token":"fixture-access","refresh_token":"fixture-refresh","expires_in":3600})", 0});
    } else if (path == "/oauth/device_authorization") {
      done({200, R"({"device_code":"fixture-code","user_code":"TEST","verification_uri_complete":"https://staging.yougame.co/link?code=fixture","expires_in":600,"interval":5})", 0});
    } else if (path == "/api/multiplayer/code") {
      done({200, R"({"account":"next-player","name":"Next"})", 0});
    } else if (path.rfind("/api/games/smash/chat", 0) == 0) {
      if (r.method == "POST") {
        if (holdSay) held.push_back(done);
        else done({200, Object().raw("message", chat("own")).text(), 0});
      } else done(history);
    } else if (path == "/api/parties/chat") {
      assert(r.method == "POST");  // history isn't allowed for game tokens
      if (holdSay) held.push_back(done); else done({200, R"({"ok":true})", 0});
    } else if (path == "/oauth/revoke") done({200, "{}", 0});
    else assert(false);
  }
  std::unique_ptr<Ws> connect(const std::string& url, size_t max, WsHandlers on) override {
    assert(url.rfind("wss://rooms-staging.yougame.co/", 0) == 0 && max == 200 * 1024);
    auto w = std::make_shared<Wire>(events, int(wires.size()));
    w->on = std::move(on); wires.push_back(w); events.push_back(w->tag("connect"));
    return std::make_unique<Socket>(w);
  }
  bool openBrowser(const std::string&) override { return true; }
  std::string random(size_t n) override { return std::string(n, char(128)); }
  std::string loadSecret(const std::string& name) override { return secrets[name]; }
  void saveSecret(const std::string& name, const std::string& v) override { secrets[name] = v; }
  std::shared_ptr<void> lock(const std::string&) override { return std::make_shared<int>(0); }
  std::string programSha256() override { assert(false); return ""; }
  bool startLinks(Handles*, Handles*, std::function<void(std::string)>) override { assert(false); return false; }
  void links(const std::string&) override { assert(false); }
  void log(const std::string& text) override { assert(text == "signed in"); }  // host's fixed event; together logs nothing
  size_t passes() const {
    return size_t(std::count_if(asked.begin(), asked.end(), [](const auto& r) { return r.url.find("/game-pass") != std::string::npos; }));
  }
};
struct Fixture {
  Clock loop;
  Site site;
  std::vector<V> out;
  std::unique_ptr<Host> host;
  Fixture() {
    site.secrets["https://staging.yougame.co/smash"] = R"({"refresh":"fixture-kept","client":"fixture-client","id":"fixture-player","name":"Ada"})";
    host = std::make_unique<Host>(loop, site, true, [this](const std::string& line) { out.push_back(value(line.substr(3))); });
    host->line(R"(yg {"id":1,"type":"hello","game":"smash"})");
  }
  ~Fixture() { if (host) host->end(); }
  void call(int id, const std::string& fields) {
    host->line("yg {\"id\":" + std::to_string(id) + ",\"type\":\"together\",\"v\":1," + fields + "}"); loop.pump();
  }
  void hello(const std::string& kinds = R"(["party","lobby","match","chat"])", int level = 2, int id = 2) {
    call(id, "\"op\":\"hello\",\"level\":" + std::to_string(level) + ",\"kinds\":" + kinds);
  }
  const V* answer(int id) const { for (const auto& m : out) if (num(m, "re") == id) return &m; return nullptr; }
  int pushes(const std::string& k) const {
    return int(std::count_if(out.begin(), out.end(), [&](const V& m) { const auto* p = m.get("push"); return p && str(*p, "kind") == k; }));
  }
  void greet(size_t n, const std::string& k, const std::string& data = "") {
    auto w = site.wires.at(n); w->opened();
    w->message(push(k, data.empty() ? k == "party" ? party() : R"({"id":"l1","you":"m_me"})" : data)); loop.pump();
  }
  void start() { hello(); greet(0, "party"); greet(1, "lobby"); assert(answer(2)); }
};

int main() {
  {
    Fixture f;
    const auto* descriptor = f.answer(1)->get("result")->get("together");
    assert(descriptor && num(*descriptor, "v") == 1 && num(*descriptor, "level") == 2);
    f.hello();
    assert(!f.answer(2) && f.site.wires.size() == 2);
    const auto& asked = f.site.asked.back();
    assert(asked.bearer == "fixture-access" && str(value(asked.body), "slug") == "smash" && !value(asked.body).get("enter"));
    f.greet(0, "party"); assert(!f.answer(2));
    f.greet(1, "lobby");
    assert(f.answer(2)->flag("ok") == true && f.pushes("party") == 1 && f.pushes("lobby") == 1);
    const auto* h = f.answer(2)->get("result");
    assert(str(*h->get("party"), "id") == "p1" && str(*h->get("lobby"), "id") == "l1");
    assert(h->get("ops")->array.size() == 11 && h->get("kinds")->array.size() == 5);
    assert(num(f.out[1], "re") == 2);  // answer precedes every first push

    f.call(41, R"("op":"ready")");
    f.call(42, R"("op":"rotation","value":"everyone")");
    auto p = f.site.wires[0], l = f.site.wires[1];
    const auto ready = p->sent.back(), rotate = l->sent.back();
    assert(str(ready, "op") == "ready" && ready.flag("on") == true && !f.answer(41));
    l->answer(rotate, R"("ok":false,"code":"not_host","error":"together: not_host")");
    p->message(value(R"({"id":900,"ok":true,"result":{}})")); f.loop.pump();
    assert(!f.answer(41) && str(*f.answer(42), "code") == "not_host");
    p->answer(ready); f.loop.pump(); assert(f.answer(41)->flag("ok") == true);
    p->answer(ready); f.loop.pump(); // a repeated answer is ignored
    assert(std::count_if(f.out.begin(), f.out.end(), [](const V& m) { return num(m, "re") == 41; }) == 1);
    const auto before = f.site.asked.size();
    int id = 50;
    for (const auto& op : {R"("op":"open","mode":"default")", R"("op":"watch")", R"("op":"start")", R"("op":"share","body":"x")", R"("op":"new-op")"}) {
      f.call(++id, op); assert(str(*f.answer(id), "code") == "unsupported");
    }
    assert(f.site.asked.size() == before);
    f.call(60, R"("op":"ready","on":1)");
    assert(str(*f.answer(60), "code") == "bad_request" && str(*f.answer(60), "field") == "on");
    f.call(61, R"("op":"ready","extra":true)"); assert(str(*f.answer(61), "field") == "fields");
    f.call(67, R"("op":"rotation","value":"everyone|host-picks")"); assert(str(*f.answer(67), "field") == "value");
    f.call(62, R"("op":"search","queue":"casual")");
    assert(str(p->sent.back(), "mode") == "default");
    f.call(63, R"("op":"host","member":"m_friend")"); assert(str(l->sent.back(), "op") == "host");
    f.call(64, R"("op":"place","member":"m_friend","to":"seat","seat":0)"); assert(num(l->sent.back(), "seat") == 0);
    f.call(65, R"("op":"sit","on":false)"); assert(l->sent.back().flag("on") == false);
    const auto match = push("match", R"({"match":"m1","room":"abcdef","seat":0,"accept":"fixture","deadline":1796400000000,"ms":15000,"why":"next"})");
    l->message(match); l->message(match); f.loop.pump(); assert(f.pushes("match") == 1);
    f.call(66, R"("op":"leave")"); assert(str(p->sent.back(), "op") == "leave");
  }
  {
    Fixture f; f.hello(R"(["party"])"); f.greet(0, "party"); f.greet(1, "lobby");
    f.site.wires[1]->message(push("match", R"({"match":"ignored"})"));
    f.site.wires[0]->message(push("chat", R"({"id":"line","to":"party","from":"m_friend","name":"Friend","body":"gg","at":1})")); f.loop.pump();
    assert(f.pushes("party") == 1 && !f.pushes("lobby") && !f.pushes("match") && !f.pushes("chat"));
    f.host->line(R"(yg {"id":70,"type":"signOut"})");
    assert(f.pushes("stopped") == 1 && f.site.wires[0]->closed && f.site.wires[1]->closed);
    f.host->line(R"(yg {"id":71,"type":"hello","game":"smash"})");
    assert(!f.answer(71)->get("result")->get("together"));
  }
  {
    Fixture f; f.hello("[]", 1); f.greet(0, "party"); f.greet(1, "lobby");
    assert(num(*f.answer(2)->get("result"), "level") == 1 && !f.pushes("party") && !f.pushes("lobby"));
  }
  {
    Fixture f; f.start(); auto p = f.site.wires[0], l = f.site.wires[1];
    f.call(80, R"("op":"away")"); p->answer(p->sent.back()); l->answer(l->sent.back()); f.loop.pump();
    f.loop.pass(55 * 60000 - 1); assert(f.site.wires.size() == 2);
    f.loop.pass(1); assert(f.site.wires.size() == 4 && !p->closed && !l->closed);
    f.site.wires[2]->opened(); f.loop.pump(); assert(!p->closed); // waits for the new socket's first snapshot
    f.site.wires[2]->message(push("party", party())); f.loop.pump();
    assert(p->closed && str(f.site.wires[2]->sent.front(), "op") == "away");
    const auto& e = f.site.events;
    assert(std::find(e.begin(), e.end(), "2:send away") < std::find(e.begin(), e.end(), "0:close"));
    f.greet(3, "lobby"); assert(l->closed);
    const auto before = f.out.size(); p->message(push("party", party("old"), 999)); f.loop.pump(); assert(f.out.size() == before);
    for (const auto& r : f.site.asked) if (r.url.find("/game-pass") != std::string::npos) assert(!value(r.body).get("enter"));
  }
  {
    Fixture f; f.start(); const auto count = f.site.passes();
    f.site.wires[0]->close(4003); f.loop.pump();
    assert(f.site.passes() == count + 1 && f.site.wires.size() == 3 && !f.site.wires[1]->closed);
    f.greet(2, "party");
    const auto now = f.site.passes(); f.site.wires[2]->close(4002); f.loop.pump();
    assert(f.site.passes() == now + 1 && f.site.wires.size() == 3 && f.pushes("stopped") == 1);
    f.hello(); // the protocol asks the game to say hello again after stopped
    f.loop.pass(30000); assert(f.site.wires.size() == 3); // even a stale site copy cannot reconnect a removal
    f.site.entry = pass("p2", "l1"); f.loop.pass(30000); assert(f.site.wires.size() == 4);
    f.greet(3, "party", party("p2"));
    f.site.wires[1]->close(4000); f.loop.pump(); assert(f.site.wires.size() == 4);
  }
  for (const int status : {401, 403}) {
    Fixture f; f.start();
    f.site.entry = {status, R"({"code":"not_allowed","error":"Disconnected."})", 0};
    f.site.wires[0]->close(4003); f.loop.pump();
    assert(f.pushes("stopped") == 1 && f.site.wires[1]->closed);
    const auto before = f.site.passes(); f.loop.pass(4 * 3600000); f.hello();
    assert(f.site.passes() == before);
  }
  {
    Fixture f; f.site.entry = {403, R"({"code":"not_allowed"})", 0}; f.hello();
    // A sign-in from before the consent named parties: nothing to join, and the game's own chat still works.
    assert(f.answer(2)->flag("ok") == true && !f.pushes("stopped") && f.site.wires.empty());
    const auto before = f.site.passes(); f.loop.pass(3600000); assert(f.site.passes() == before);
    f.call(3, R"("op":"ready")"); assert(str(*f.answer(3), "code") == "not_allowed");
    f.call(4, R"("op":"say","to":"game","body":"hello")"); assert(f.answer(4)->flag("ok") == true);
  }
  {
    Fixture f; f.start();  // the lobby closes: the party goes on, and its destination says so
    f.site.entry = pass("p1", ""); f.site.wires[1]->message(push("stopped", R"({"reason":"ended"})"));
    f.site.wires[1]->close(4000); f.loop.pump(); f.loop.pass(90000);
    assert(f.pushes("lobby") == 1 && !f.pushes("stopped") && !f.site.wires[0]->closed);
  }
  {
    Fixture f; f.start(); f.site.expired = 1;  // one expired bearer is renewed, not a sign-out
    f.site.wires[0]->close(4003); f.loop.pump(); assert(!f.pushes("stopped") && f.site.wires.size() == 3);
  }
  {
    Fixture f; f.start(); f.site.entry = {0, "", 0};
    const auto before = f.site.passes(); f.site.wires[0]->close(1006); f.loop.pump();
    for (int ms : {1000, 2000, 4000, 8000, 16000, 30000, 30000}) {
      const auto n = f.site.passes(); f.loop.pass(ms - 1); assert(f.site.passes() == n); f.loop.pass(1); assert(f.site.passes() == n + 1);
    }
    assert(f.site.passes() == before + 7);
  }
  {
    Fixture f; f.site.entry = pass("", ""); f.hello(R"(["party"])");
    assert(f.answer(2) && !f.pushes("party") && f.site.wires.empty());
    const auto before = f.site.passes(); f.loop.pass(29999); assert(f.site.passes() == before);
    f.site.entry = pass("p1", ""); f.loop.pass(1); assert(f.site.wires.size() == 1); f.greet(0, "party", party("p1", ""));
  }
  {
    Fixture f; f.site.entry = pass("", ""); f.hello(R"(["party"])");
    for (int n = 0; n < 20; ++n) f.loop.pass(30000);
    const auto before = f.site.passes(); f.loop.pass(299999); assert(f.site.passes() == before);
    f.loop.pass(1); assert(f.site.passes() == before + 1);
  }
  {
    Fixture f; f.site.entry = pass("p1", ""); f.hello(); f.greet(0, "party"); f.loop.pass(1500);
    f.site.entry = pass(); f.call(90, R"("op":"sit")");
    assert(value(f.site.asked.back().body).flag("enter") == true); f.greet(1, "lobby"); f.loop.pass(1500);
    assert(str(f.site.wires[1]->sent.back(), "op") == "sit");
    f.site.wires[1]->answer(f.site.wires[1]->sent.back()); f.loop.pump(); assert(f.answer(90)->flag("ok") == true);
  }
  {
    Fixture f; f.site.entry = pass("p1", ""); f.hello(); f.greet(0, "party"); f.loop.pass(1500);
    f.site.entry.body = R"({"ok":true,"party":null,"lobby":null,"missed":"full"})";
    f.call(90, R"("op":"sit")"); assert(str(*f.answer(90), "code") == "lobby_full");
  }
  {
    Fixture f;
    f.site.history.body = Object().raw("messages", "[" + chat("old") + "]").str("newer", "2026-12-04T12:00:00Z").num("wait", 15).text();
    f.start(); assert(!f.pushes("chat"));
    f.site.history.body = Object().raw("messages", "[" + chat("old") + "," + chat("new") + "]").str("newer", "2026-12-04T12:00:01Z").num("wait", 15).text();
    f.loop.pass(15000); assert(f.pushes("chat") == 1);
    f.call(91, R"("op":"say","to":"game","body":"hello")");
    assert(str(*f.answer(91)->get("result"), "id") == "own" && !f.answer(91)->get("result")->get("username"));
    f.call(92, R"("op":"say","to":"party","body":"hello")"); assert(f.answer(92)->flag("ok") == true);
    f.site.history.body = Object().raw("messages", "[" + chat("missed") + "]").str("newer", "2026-12-04T12:00:02Z").num("wait", 15).text();
    f.site.wires[0]->close(4003); f.loop.pump(); f.greet(2, "party"); assert(f.pushes("chat") == 2);
    bool after = false;
    for (const auto& r : f.site.asked) after = after || r.url.find("?after=2026-12-04T12%3A00%3A01Z") != std::string::npos;
    assert(after);
  }
  for (bool passPending : {true, false}) {
    Fixture f;
    if (passPending) { f.site.holdPass = true; f.hello(); }
    else { f.start(); f.site.holdSay = true; f.call(95, R"("op":"say","to":"game","body":"old player")"); }
    assert(f.site.held.size() == 1);
    f.host->line(R"(yg {"id":96,"type":"signOut"})");
    f.site.holdPass = f.site.holdSay = false;
    f.host->line(R"(yg {"id":97,"type":"signIn"})"); f.loop.pass(5000);
    f.site.entry = pass("p2", ""); f.hello(R"(["party"])", 2, 98);
    f.greet(f.site.wires.size() - 1, "party", party("p2", ""));
    f.out.clear(); const auto n = f.site.wires.size();
    f.site.held[0](passPending ? pass("old-player", "old-lobby") : HttpReply{200, Object().raw("message", chat("old-player")).text(), 0});
    f.loop.pump(); assert(f.out.empty() && f.site.wires.size() == n);
  }
  {
    Fixture f; f.start(); f.call(99, R"("op":"ready")");
    const auto old = f.site.wires[0]; const auto request = old->sent.back();
    f.host->line(R"(yg {"id":100,"type":"signOut"})"); f.out.clear();
    old->answer(request); f.loop.pass(10000); assert(f.out.empty());
  }
  {
    Fixture f; f.site.holdPass = true; f.hello();
    f.host->end(); f.host.reset(); f.out.clear();
    f.site.held[0](pass()); f.loop.pass(3600000);
    assert(f.out.empty() && f.site.wires.empty());
  }
  {  // sit waits for the lobby's first snapshot, however long names take, and an unreachable lobby is an answer too
    Fixture f; f.site.entry = pass("p1", ""); f.hello(); f.greet(0, "party", party("p1", "")); f.loop.pass(1500);
    f.site.entry = pass(); f.call(90, R"("op":"sit")"); f.site.wires[1]->opened(); f.loop.pass(5000); assert(!f.answer(90));
    f.greet(1, "lobby"); f.site.wires[1]->answer(f.site.wires[1]->sent.back()); f.loop.pump();
    assert(f.answer(90)->flag("ok") == true);
  }
  {
    Fixture f; f.site.entry = pass("p1", ""); f.hello(); f.greet(0, "party", party("p1", "")); f.loop.pass(1500);
    f.site.entry = pass(); f.call(90, R"("op":"sit")"); f.site.wires[1]->close(1006); f.loop.pump();
    assert(str(*f.answer(90), "code") == "network");
  }
  {  // a sign-out answers what the game still waits for
    Fixture f; f.start(); f.site.holdSay = true;
    f.call(91, R"("op":"ready")"); f.call(92, R"("op":"say","to":"game","body":"hi")");
    f.host->line(R"(yg {"id":93,"type":"signOut"})"); f.loop.pump();
    assert(str(*f.answer(91), "code") == "signedOut" && str(*f.answer(92), "code") == "signedOut");
  }
  {  // a failed send leaves the socket's other requests and its own close code alone
    Fixture f; f.start(); auto p = f.site.wires[0];
    f.call(91, R"("op":"ready")"); p->sendOK = false; f.call(92, R"("op":"leave")");
    assert(!f.answer(91) && str(*f.answer(92), "code") == "network");
    p->close(4001); f.loop.pump(); assert(str(*f.answer(91), "code") == "network" && f.pushes("stopped") == 1);
    f.loop.pass(3000); assert(f.site.wires.size() == 2);
  }
  {  // leaving a lobby and joining it again in the browser reconnects; revs go on rising
    Fixture f; f.start(); f.site.wires[1]->close(4001); f.loop.pump(); f.loop.pass(30000); assert(f.site.wires.size() == 2);
    f.loop.pass(30000); assert(f.site.wires.size() == 3); f.greet(2, "lobby"); assert(f.pushes("lobby") == 2);
    int64_t rev = 0;
    for (const auto& m : f.out) if (const auto* q = m.get("push"); q && str(*q, "kind") == "lobby") { assert(num(*q, "rev") > rev); rev = num(*q, "rev"); }
  }
  {  // a lobby that won't admit the player is only tried again at the polling rate
    Fixture f; f.hello(R"(["party"])"); f.greet(0, "party");
    size_t at = 1;
    const auto refuse = [&] { for (; at < f.site.wires.size(); ++at) f.site.wires[at]->close(1006); f.loop.pump(); };
    refuse();
    for (int n = 0; n < 60; ++n) { f.loop.pass(10000); refuse(); }
    const auto before = f.site.passes();
    for (int n = 0; n < 240; ++n) { f.loop.pass(10000); refuse(); }
    assert(f.site.passes() - before <= 9);
  }
  {  // the party leaves its lobby: the pass is read at once
    Fixture f; f.start(); f.site.entry = pass("p1", "");
    f.site.wires[0]->message(push("party", party("p1", ""), 2)); f.loop.pump(); assert(f.site.wires[1]->closed);
  }
  {  // a sit that came while an older sign-in's first pass was refused is answered
    Fixture f; f.site.entry = {403, R"({"code":"not_allowed"})", 0}; f.site.holdPass = true;
    f.hello(); f.call(90, R"("op":"sit")"); f.site.held[0](f.site.entry); f.loop.pump();
    assert(f.answer(2)->flag("ok") == true && str(*f.answer(90), "code") == "not_allowed");
  }
  std::puts("together_test: ok");
}
