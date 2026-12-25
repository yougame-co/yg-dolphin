#include "rooms.hpp"

#include <cassert>
#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <vector>

using namespace ygonline;
namespace {
using V = json::Value;
using T = V::Type;
V value(const std::string &text) {
  auto v = json::parse(text);
  assert(v);
  return *v;
}
std::string str(const V &v, const char *k) { return v.str(k).value_or(""); }
int64_t num(const V &v, const char *k) { return v.integer(k, 0, 9007199254740991LL).value_or(0); }
void set(V &v, const std::string &key, V item) {
  for (auto &p : v.object)
    if (p.first == key) {
      p.second = std::move(item);
      return;
    }
  v.object.emplace_back(key, std::move(item));
}
std::string b64(const std::string &bytes) {
  static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  uint32_t bits = 0;
  int count = 0;
  std::string out;
  for (unsigned char c : bytes) {
    bits = bits << 8 | c;
    count += 8;
    while (count >= 6) {
      count -= 6;
      out += alphabet[bits >> count & 63];
    }
  }
  if (count) out += alphabet[bits << (6 - count) & 63];
  return out;
}
std::string ticket(const std::string &me = "alice", bool queue = false, const std::string &patch = "{}") {
  auto fields = value(Object()
                          .str("p", me)
                          .str("g", "game")
                          .str("m", "default")
                          .str("q", "casual")
                          .num("k", 2)
                          .num("exp", 1300)
                          .text());
  if (!queue) set(fields, "c", value("\"abcdef\""));
  for (const auto &item : value(patch).object)
    set(fields, item.first, item.second);
  return b64(dump(fields)) + ".fixture";
}
const std::string desc = "a=ice-ufrag:fixture\na=ice-pwd:fixture-only\n";
const std::string pub(43, 'A');
const std::string publicCandidate = "candidate:1 1 UDP 100 203.0.113.8 20000 typ srflx";
const std::string privateCandidate = "candidate:2 1 UDP 100 10.0.0.2 20000 typ host";
const std::string relayCandidate = "candidate:3 1 UDP 100 203.0.113.9 20001 typ relay";
std::string strings(const std::vector<std::string> &items) {
  std::string out = "[";
  for (const auto &s : items)
    out += (out.size() > 1 ? "," : "") + json::quote(s);
  return out + "]";
}
V offer(const std::string &generation = "peer-generation", bool relay = false) {
  return value(Object()
                   .str("kind", "yg.direct")
                   .num("v", 1)
                   .str("op", "offer")
                   .str("g", generation)
                   .str("pub", pub)
                   .str("desc", desc)
                   .flag("relay", relay)
                   .flag("t", true)
                   .text());
}
V welcome(const std::string &me = "alice", const std::string &patch = "{}") {
  auto v = value(Object()
                     .str("t", "welcome")
                     .str("me", me)
                     .raw("room", "{\"code\":\"abcdef\",\"round\":1}")
                     .str("matchId", "match-1")
                     .flag("playing", true)
                     .raw("players", "[{\"id\":\"alice\",\"seat\":0},{\"id\":\"bob\",\"seat\":1}]")
                     .text());
  for (const auto &item : value(patch).object)
    set(v, item.first, item.second);
  return v;
}
struct TestLoop : Loop {
  int64_t clock = 1000000;
  int64_t now() const override { return clock; }
  void pump() {
    for (int i = 0; i < 24; ++i)
      turn();
  }
  void advance(int64_t ms) {
    clock += ms;
    pump();
  }
};
struct Wire {
  WsHandlers on;
  std::vector<std::string> sent;
  std::string url;
  size_t max = 0;
  bool open = false, sendOK = true;
  int closeCode = 0;
  std::function<void(const std::string &)> forwarded;
  void opened() {
    open = true;
    on.open();
  }
  void message(const V &v) { on.message(dump(v)); }
  void incoming(const V &d, const std::string &from = "bob") {
    message(value(Object().str("t", "msg").str("from", from).raw("d", dump(d)).text()));
  }
  void drop() {
    open = false;
    on.close(1006, "connection lost", true);
  }
};
struct Socket : Ws {
  std::shared_ptr<Wire> wire;
  explicit Socket(std::shared_ptr<Wire> w) : wire(std::move(w)) {}
  bool send(const std::string &text) override {
    if (!wire->open || !wire->sendOK) return false;
    wire->sent.push_back(text);
    if (wire->forwarded) wire->forwarded(text);
    return true;
  }
  void close(int code, const std::string &reason) override {
    wire->closeCode = code;
    wire->open = false;
    wire->on.close(code, reason, false);
  }
};
struct FakePlatform : Platform {
  std::vector<std::shared_ptr<Wire>> sockets;
  std::vector<V> commands;
  std::vector<std::function<void(std::string)>> engines;
  std::function<void(const std::string &)> line;
  bool inlineOpen = true, startOK = true, attachOK = true, answerAttach = true, answerOffer = true;
  bool autoUp = false, throwConnect = false, throwLinks = false;
  bool done = true;
  std::string localPub = pub, localDesc = desc;
  int starts = 0, stopped = 0, randomCount = 0;
  std::vector<std::string> localCandidates = {publicCandidate, privateCandidate,
                                              relayCandidate + " raddr 10.0.0.2 rport 20000"};
  std::map<int64_t, bool> handshaken;
  std::function<void(std::shared_ptr<Wire>)> connected;
  void http(HttpRequest, std::function<void(HttpReply)>) override { assert(false); }
  bool openBrowser(const std::string &) override {
    assert(false);
    return false;
  }
  std::string random(size_t n) override { return std::string(n, static_cast<char>(++randomCount)); }
  std::shared_ptr<void> lock(const std::string &) override { return std::make_shared<int>(0); }
  std::string loadSecret(const std::string &) override {
    assert(false);
    return "";
  }
  void saveSecret(const std::string &, const std::string &) override { assert(false); }
  std::string programSha256() override {
    assert(false);
    return "";
  }
  // Only the links' NOTICE lines, which name paths and codes, never an address (no digit-dot-digit run).
  void log(const std::string &text) override {
    assert(text.rfind("direct link ", 0) == 0);
    for (size_t i = 1; i + 1 < text.size(); ++i) assert(!(text[i] == '.' && isdigit(text[i - 1]) && isdigit(text[i + 1])));
    logs.push_back(text);
  }
  std::vector<std::string> logs;
  std::unique_ptr<Ws> connect(const std::string &url, size_t max, WsHandlers on) override {
    if (throwConnect) throw std::runtime_error("fixture");
    auto wire = std::make_shared<Wire>();
    wire->on = std::move(on);
    wire->url = url;
    wire->max = max;
    sockets.push_back(wire);
    if (connected) connected(wire);
    if (inlineOpen) wire->opened();
    return std::make_unique<Socket>(wire);
  }
  bool startLinks(Handles *game, Handles *engine, std::function<void(std::string)> on) override {
    ++starts;
    *game = Handles{uint64_t(100 + starts), uint64_t(200 + starts), uint64_t(300 + starts)};
    *engine = Handles{uint64_t(400 + starts), uint64_t(500 + starts), uint64_t(600 + starts)};
    line = std::move(on);
    engines.push_back(line);
    return startOK;
  }
  void event(const std::string &event, int64_t link = 1, const std::string &extra = "") {
    line(Object()
             .str("event", event)
             .num("link", link)
             .text()
             .substr(0, Object().str("event", event).num("link", link).text().size() - 1) +
         extra + "}");
  }
  void links(const std::string &text) override {
    if (throwLinks) throw std::runtime_error("fixture");
    const auto v = value(text);
    commands.push_back(v);
    const auto op = str(v, "op");
    if (op == "attach" && answerAttach) {
      line(Object()
               .num("re", num(v, "id"))
               .flag("ok", attachOK)
               .num("section", 999)
               .num("toApp", 998)
               .num("toGame", 997)
               .num("version", 99)
               .text());
    } else if (op == "offer" && answerOffer) {
      line(Object()
               .num("re", num(v, "id"))
               .flag("ok", true)
               .str("desc", localDesc)
               .str("pub", localPub)
               .raw("candidates", strings(localCandidates))
               .flag("done", done)
               .text());
    } else if (op == "handshake")
      handshaken[num(v, "link")] = true;
    else if (op == "candidates" && autoUp && handshaken[num(v, "link")])
      event("up", num(v, "link"), ",\"path\":\"direct\",\"rttMs\":18");
    else if (op == "stop")
      ++stopped;
  }
  std::vector<V> withOp(const std::string &op) const {
    std::vector<V> out;
    for (const auto &v : commands)
      if (str(v, "op") == op) out.push_back(v);
    return out;
  }
};
struct Fixture {
  TestLoop loop;
  FakePlatform platform;
  std::vector<V> pushes;
  std::vector<std::string> rawPushes;
  Rooms rooms;
  explicit Fixture()
      : rooms(loop, platform, [this](const std::string &text) {
          rawPushes.push_back(text);
          if (const auto v = json::parse(text)) pushes.push_back(*v);
        }) {}
  Answer ask(const std::string &type, const V &v = value("{}")) {
    auto out = std::make_shared<std::optional<Answer>>();
    rooms.request(type, v, [out](Answer a) { *out = std::move(a); });
    loop.pump();
    assert(*out);
    return **out;
  }
  std::string remember(const std::string &me = "alice", bool queue = false, const std::string &patch = "{}",
                       const std::string &url = "wss://rooms.yougame.co") {
    auto token = ticket(me, queue, patch);
    rooms.remember(value(
        Object()
            .str("ticket", token)
            .str("url", url)
            .raw("ice",
                 "{\"urls\":[\"turn:fixture.invalid\"],\"username\":\"fixture\",\"credential\":\"fixture\"}")
            .text()));
    return token;
  }
  int64_t open(const std::string &me = "alice", bool queue = false, const std::string &patch = "{}") {
    const auto token = remember(me, queue, patch);
    const auto a = ask("netOpen", value(Object().str("ticket", token).text()));
    assert(a.ok);
    return num(value(a.result), "conn");
  }
  std::shared_ptr<Wire> wire() const { return platform.sockets.back(); }
  void welcomeRoom(const std::string &me = "alice", const std::string &patch = "{}") {
    wire()->message(welcome(me, patch));
    loop.pump();
  }
  int64_t ready(const std::string &patch = "{}") {
    const auto conn = open();
    welcomeRoom("alice", patch);
    assert(ask("directAttach").ok);
    const auto a = ask("directOpen", value(Object().num("conn", conn).str("peer", "bob").text()));
    assert(a.ok);
    return conn;
  }
  void remote(bool relay = false) {
    wire()->incoming(offer("peer-generation", relay));
    loop.pump();
  }
  void up() {
    remote();
    platform.event("up", 1, ",\"path\":\"direct\",\"rttMs\":18");
    loop.pump();
  }
  std::vector<V> events(const std::string &type, const std::string &event) const {
    std::vector<V> out;
    for (const auto &p : pushes)
      if (str(p, "type") == type && str(p, "event") == event) out.push_back(p);
    return out;
  }
  std::vector<V> signals(const std::string &op) const {
    std::vector<V> out;
    for (const auto &text : wire()->sent) {
      const auto frame = value(text);
      const auto *d = frame.get("d");
      if (d && str(*d, "op") == op) out.push_back(*d);
    }
    return out;
  }
  void healthy(int64_t ms) {
    while (ms > 0) {
      const auto step = std::min<int64_t>(5000, ms);
      loop.advance(step);
      platform.event("alive");
      loop.pump();
      ms -= step;
    }
  }
};
void brokerTests() {
  Fixture f;
  auto hello = value(f.rooms.hello());
  assert(str(hello, "mode") == "internet" && num(hello, "version") == 1);
  assert(num(*hello.get("direct"), "maxLinks") == 3);
  assert(num(*hello.get("limits"), "openBurst") == 8);
  assert(!f.ask("netOpen", value(Object().str("ticket", ticket()).text())).ok);
  for (const auto &patch : {"{\"pd\":null}", "{\"sv\":{\"e\":1}}", "{\"sv\":false}", "{\"w\":\"Bad World\"}",
                            "{\"rw\":\"abcdef\"}", "{\"c\":\"BAD\"}"}) {
    const auto t = f.remember("alice", false, patch);
    assert(!f.ask("netOpen", value(Object().str("ticket", t).text())).ok);
  }
  for (const auto &url :
       {"ws://rooms.yougame.co", "http://rooms.yougame.co", "wss://other.invalid",
        "wss://rooms.yougame.co.evil.invalid", "wss://user@rooms.yougame.co", "wss://rooms.yougame.co:0"}) {
    Fixture invalid;
    const auto t = invalid.remember("alice", false, "{}", url);
    assert(!invalid.ask("netOpen", value(Object().str("ticket", t).text())).ok);
  }
  const auto t = f.remember("alice", false, "{}", "WSS://ROOMS-STAGING.YOUGAME.CO:443/branch?ignored=1");
  assert(f.ask("netOpen", value(Object().str("ticket", t).str("pass", "hello é").text())).ok);
  assert(f.wire()->url.find("wss://rooms-staging.yougame.co/room/abcdef?") == 0);
  assert(f.wire()->url.find("&pass=hello%20%C3%A9") != std::string::npos);
  assert(f.wire()->max == 1048576);
  assert(f.events("net", "open").size() == 1);
  assert(!f.ask("netOpen", value(Object().str("ticket", t).str("room", "ghijkl").text())).ok);
  assert(!f.ask("netOpen", value(Object().str("ticket", t).str("session", "bad space").text())).ok);
  assert(!f.ask("netOpen", value(Object().str("ticket", t).str("pass", std::string(25, 'a')).text())).ok);
  assert(
      !f.ask("netOpen", value(Object().str("ticket", t).str("pass", std::string("\xed\xa0\x80")).text())).ok);
  const auto conn = 1;
  assert(f.ask("netSend", value(Object().num("conn", conn).str("data", "text").text())).ok);
  assert(f.ask("netSend", value(Object().num("conn", conn).raw("data", "{}").text())).code == "protocol");
  V huge = value(Object().num("conn", conn).text());
  V text;
  text.type = T::String;
  text.string = std::string(16385, 'x');
  set(huge, "data", text);
  assert(f.ask("netSend", huge).code == "too_large");
  assert(!f.ask("netClose", value(Object().num("conn", conn).num("code", 1001).text())).ok);
  assert(
      !f.ask("netClose", value(Object().num("conn", conn).str("reason", std::string(124, 'x')).text())).ok);
  assert(f.ask("netSend", value(Object().num("conn", conn).str("data", "{\"t\":\"leave\"}").text())).ok);
  const auto n = f.wire()->sent.size();
  assert(f.ask("netClose", value(Object().num("conn", conn).text())).ok);
  assert(f.wire()->sent.size() == n && f.wire()->closeCode == 1000);
  assert(f.events("net", "close").size() == 1);

  Fixture connecting;
  connecting.platform.inlineOpen = false;
  const auto c = connecting.open();
  assert(connecting.ask("netSend", value(Object().num("conn", c).str("data", "x").text())).code ==
         "not_open");
  connecting.wire()->opened();
  connecting.loop.pump();
  assert(connecting.events("net", "open").size() == 1);
  assert(connecting.ask("netClose", value(Object().num("conn", c).text())).ok);
  assert(str(value(connecting.wire()->sent.back()), "t") == "leave");
}
// Watching a match and playing in a world use the same connections as a room, with their own rules.
void watchAndWorlds() {
  Fixture w;
  auto t = w.remember("alice", true, "{\"rw\":\"abcdef\"}");
  for (const auto &extra : {"room", "session", "pass", "name"})
    assert(!w.ask("netOpen", value(Object().str("ticket", t).str(extra, "abcdef").text())).ok);
  assert(w.ask("netOpen", value(Object().str("ticket", t).text())).ok);
  assert(w.wire()->url.rfind("wss://rooms.yougame.co/watch/abcdef?", 0) == 0);
  // A watcher has no seat, so nothing it hears opens a direct link.
  w.welcomeRoom();
  assert(w.ask("directOpen", value("{\"conn\":1,\"peer\":\"bob\"}")).code == "not_room");

  Fixture f;
  t = f.remember("alice", true, "{\"w\":\"overworld\",\"sv\":{\"s\":\"script\"}}");
  assert(!f.ask("netOpen", value(Object().str("ticket", t).str("pass", "x").text())).ok);
  assert(!f.ask("netOpen", value(Object().str("ticket", t).str("name", std::string(41, 'a')).text())).ok);
  const auto a = f.ask("netOpen", value(Object().str("ticket", t).str("name", "Ada L").text()));
  assert(a.ok);
  const auto conn = num(value(a.result), "conn");
  assert(f.wire()->url.rfind("wss://rooms.yougame.co/world/overworld?", 0) == 0);
  assert(f.wire()->url.find("&name=Ada%20L") != std::string::npos);
  const auto send = [&](Fixture &x, int64_t to, const std::string &data) {
    return x.ask("netSend", value(Object().num("conn", to).str("data", data).text()));
  };
  for (int i = 0; i < 108; ++i)
    assert(send(f, conn, "x").ok);
  assert(send(f, conn, "x").code == "rate_messages");
  f.loop.advance(1000);
  assert(send(f, conn, "x").ok);
  // The server moves the player to another world: only its own ticket for exactly that world counts.
  const auto there = ticket("alice", true, "{\"w\":\"caves\",\"sv\":{\"s\":\"script\"}}");
  const auto other = ticket("alice", true, "{\"w\":\"caves\",\"g\":\"other\",\"sv\":{\"s\":\"script\"}}");
  const auto move = [&](const std::string &to, const std::string &with) {
    f.wire()->message(value(Object().str("t", "transfer").str("to", to).str("ticket", with).text()));
    f.loop.pump();
  };
  move("attic", there);
  move("caves", other);
  assert(!f.ask("netOpen", value(Object().str("ticket", there).text())).ok);
  assert(!f.ask("netOpen", value(Object().str("ticket", other).text())).ok);
  move("caves", there);
  assert(f.ask("netOpen", value(Object().str("ticket", there).text())).ok);
  assert(f.wire()->url.rfind("wss://rooms.yougame.co/world/caves?", 0) == 0);

  Fixture relay;
  const auto c = relay.open("alice", true, "{\"w\":\"plain\"}");
  assert(send(relay, c, std::string(32768, 'x')).ok);
  assert(send(relay, c, std::string(32769, 'x')).code == "too_large");
  for (int i = 0; i < 53; ++i)
    assert(send(relay, c, "x").ok);
  assert(send(relay, c, "x").code == "rate_messages");
}
void matchingAndRegistry() {
  Fixture f;
  const auto t = f.remember("alice", true, "{\"exp\":1100}");
  assert(f.ask("netOpen", value(Object().str("ticket", t).text())).ok);
  assert(!f.ask("netOpen", value(Object().str("ticket", t).str("room", "abcdef").text())).ok);
  const auto renewed = ticket("alice", true, "{\"exp\":1300,\"rn\":1100}");
  f.wire()->message(value(Object().str("t", "matched").str("room", "abcdef").str("ticket", renewed).text()));
  f.loop.pump();
  assert(f.ask("netOpen", value(Object().str("ticket", t).str("room", "abcdef").str("session", "s1").text()))
             .ok);
  assert(f.wire()->url.find("ticket=" + renewed + "&session=s1") != std::string::npos);
  assert(!f.ask("netOpen", value(Object().str("ticket", renewed).text())).ok);
  // A game may open its room with the renewed ticket itself; no other room takes it.
  assert(f.ask("netOpen", value(Object().str("ticket", renewed).str("room", "abcdef").text())).ok);
  assert(f.wire()->url.find("/room/abcdef?ticket=" + renewed) != std::string::npos);
  assert(!f.ask("netOpen", value(Object().str("ticket", renewed).str("room", "bcdefg").text())).ok);
  for (const auto &patch : {"{\"exp\":1400,\"rn\":1099}", "{\"exp\":1400,\"rn\":1100,\"g\":\"other\"}",
                            "{\"exp\":1400,\"rn\":1100,\"c\":\"abcdef\"}", "{\"exp\":900,\"rn\":1100}"}) {
    Fixture g;
    auto original = g.remember("alice", true, "{\"exp\":1100}");
    assert(g.ask("netOpen", value(Object().str("ticket", original).text())).ok);
    g.wire()->message(value(Object()
                                .str("t", "matched")
                                .str("room", "abcdef")
                                .str("ticket", ticket("alice", true, patch))
                                .text()));
    g.loop.pump();
    assert(g.ask("netOpen", value(Object().str("ticket", original).str("room", "abcdef").text())).ok);
    assert(g.wire()->url.find("ticket=" + original) != std::string::npos);
  }
  Fixture cap;
  auto first = cap.remember("first");
  for (int i = 0; i < 64; ++i)
    cap.remember("p" + std::to_string(i));
  assert(!cap.ask("netOpen", value(Object().str("ticket", first).text())).ok);
  Fixture expiry;
  const auto old = expiry.remember("old", false, "{\"exp\":1}");
  expiry.remember("new");
  assert(!expiry.ask("netOpen", value(Object().str("ticket", old).text())).ok);
  Fixture longMatch;
  auto queue = longMatch.open("alice", true);
  longMatch.wire()->message(value("{\"t\":\"matched\",\"room\":\"abcdef\"}"));
  longMatch.loop.pump();
  longMatch.loop.advance(10800001);
  assert(
      !longMatch
           .ask("netOpen", value(Object().str("ticket", ticket("alice", true)).str("room", "abcdef").text()))
           .ok);
  assert(queue == 1);
}
void limitsAndReserved() {
  Fixture opens;
  for (int i = 0; i < 8; ++i) {
    const auto conn = opens.open();
    assert(opens.ask("netClose", value(Object().num("conn", conn).text())).ok);
  }
  const auto t = opens.remember();
  assert(opens.ask("netOpen", value(Object().str("ticket", t).text())).code == "rate_opens");
  opens.loop.advance(1000);
  assert(opens.ask("netOpen", value(Object().str("ticket", t).text())).ok);
  Fixture cap;
  for (int i = 0; i < 4; ++i)
    cap.open();
  auto token = cap.remember();
  assert(!cap.ask("netOpen", value(Object().str("ticket", token).text())).ok);
  Fixture rate;
  auto c = rate.open();
  for (int i = 0; i < 600; ++i)
    assert(rate.ask("netSend", value(Object().num("conn", c).str("data", "x").text())).ok);
  assert(rate.ask("netSend", value(Object().num("conn", c).str("data", "x").text())).code == "rate_messages");
  rate.loop.advance(1000);
  assert(rate.ask("netSend", value(Object().num("conn", c).str("data", "x").text())).ok);
  Fixture bytes;
  c = bytes.open();
  for (int i = 0; i < 32; ++i)
    assert(
        bytes.ask("netSend", value(Object().num("conn", c).str("data", std::string(16384, 'x')).text())).ok);
  assert(bytes.ask("netSend", value(Object().num("conn", c).str("data", "x").text())).code == "rate_bytes");
  Fixture lite;
  c = lite.open("alice", false, "{\"sv\":{\"s\":\"script\"},\"k\":200}");
  assert(lite.wire()->max == 65536);
  for (int i = 0; i < 50; ++i)
    assert(lite.ask("netSend", value(Object().num("conn", c).str("data", "x").text())).ok);
  assert(lite.ask("netSend", value(Object().num("conn", c).str("data", "x").text())).code == "rate_messages");

  Fixture f;
  c = f.open();
  for (const auto &text : {"{\"d\":{\"kind\":\"yg.direct\"}}", "{\"d\":{\"kind\":\"yg.\\u0064irect\"}}",
                           "{\"nested\":[{\"kind\":\"yg.direct\"}]}"})
    assert(f.ask("netSend", value(Object().num("conn", c).str("data", text).text())).code == "protocol");
  for (const auto &text : {"{\"d\":{\"kind\":\"yg.direct\",\"kind\":\"safe\"}}",
                           "{\"d\":{\"kind\":\"yg.direct\"},\"d\":{}}", "malformed yg.direct"})
    assert(f.ask("netSend", value(Object().num("conn", c).str("data", text).text())).ok);
  const auto deep = std::string(1000, '[') + "\"yg.\\u0064irect\"" + std::string(1000, ']');
  assert(f.ask("netSend", value(Object().num("conn", c).str("data", deep).text())).code == "protocol");
  f.welcomeRoom();
  const auto before = f.pushes.size();
  f.wire()->incoming(offer());
  f.wire()->message(value("{\"kind\":\"yg.direct\",\"v\":1,\"op\":\"proof\"}"));
  f.wire()->message(value("{\"kind\":\"yg.direct\",\"v\":1,\"op\":\"net\",\"same\":true,\"peer\":\"bob\"}"));
  f.loop.pump();
  assert(f.pushes.size() == before && f.platform.starts == 0);
  for (const auto &text : {std::string(65537, 'x'), std::string(20, '[') + "0" + std::string(20, ']'),
                           std::string("{\"t\":\"state\",\"d\":{\"kind\":\"yg.direct\"}}")}) {
    f.wire()->on.message(text);
    f.loop.pump();
    assert(f.rawPushes.back() ==
           Object().str("type", "net").num("conn", c).str("event", "message").str("data", text).text());
  }
}
void attachAndLifetime() {
  Fixture f;
  auto a = f.ask("directAttach");
  assert(a.ok && num(value(a.result), "section") == 101 && num(value(a.result), "toApp") == 201);
  assert(f.ask("directAttach").result == a.result && f.platform.starts == 1);
  const auto cmd = f.platform.withOp("attach").front();
  assert(num(cmd, "section") == 401 && num(cmd, "toApp") == 501 && num(cmd, "toGame") == 601);
  f.platform.event("crash");
  f.loop.pump();
  assert(f.ask("directAttach").ok && f.platform.starts == 2);
  f.platform.engines[0]("{\"event\":\"crash\"}");
  f.loop.pump();
  assert(f.ask("directAttach").ok && f.platform.starts == 2);
  f.rooms.end();
  f.platform.engines.back()("{\"event\":\"crash\"}");
  f.loop.pump();
  assert(f.ask("directAttach").ok && f.platform.starts == 3);
  assert(num(value(f.ask("directAttach").result), "section") == 103);
  Fixture unavailable;
  unavailable.platform.startOK = false;
  for (int i = 0; i < 4; ++i)
    assert(unavailable.ask("directAttach").code == "no_direct");
  assert(unavailable.platform.starts == 3);
  Fixture timeout;
  timeout.platform.answerAttach = false;
  std::optional<Answer> pending;
  timeout.rooms.request("directAttach", value("{}"), [&](Answer x) { pending = x; });
  timeout.loop.advance(8000);
  assert(pending && pending->code == "no_direct");
  Fixture corrupt;
  corrupt.ready();
  corrupt.platform.event("close", 1, ",\"code\":\"corrupt\"");
  corrupt.loop.pump();
  assert(corrupt.ask("directAttach").code == "no_direct");
  assert(str(corrupt.events("direct", "close").front(), "code") == "corrupt");
  TestLoop loop;
  FakePlatform platform;
  size_t pushes = 0;
  {
    Rooms rooms(loop, platform, [&](const std::string &) { ++pushes; });
    rooms.remember(value(Object().str("ticket", ticket()).str("url", "wss://rooms.yougame.co").text()));
    rooms.request("netOpen", value(Object().str("ticket", ticket()).text()), [](Answer a) { assert(a.ok); });
    rooms.request("directAttach", value("{}"), [](Answer) {});
    loop.pump();
  }
  auto count = pushes;
  platform.sockets.front()->opened();
  platform.sockets.front()->message(welcome());
  platform.sockets.front()->drop();
  platform.engines.front()("{\"event\":\"crash\"}");
  loop.advance(30000);
  assert(pushes == count);
}
void directCases() {
  Fixture f;
  const auto c = f.open();
  assert(f.ask("directOpen", value(Object().num("conn", c).str("peer", "bob").text())).code == "not_room");
  f.welcomeRoom();
  for (const auto &peer : {"alice", "stranger"})
    assert(f.ask("directOpen", value(Object().num("conn", c).str("peer", peer).text())).code == "not_peer");
  assert(f.ask("directOpen", value(Object().num("conn", c).str("peer", "bob").text())).code == "no_direct");
  f.wire()->incoming(offer());
  f.loop.pump();
  assert(f.platform.starts == 0);
  assert(f.ask("directAttach").ok);
  assert(f.ask("directOpen", value(Object().num("conn", c).str("peer", "bob").text())).ok);
  assert(f.ask("directOpen", value(Object().num("conn", c).str("peer", "bob").text())).code == "exists");
  assert(f.platform.withOp("handshake").size() == 1);
  const auto o = f.platform.withOp("offer").front();
  assert(num(o, "localSeat") == 0 && num(o, "peerSeat") == 1 && o.flag("controlling") == true);
  assert(o.flag("lanAllowed") == false && o.flag("turn") == true && o.get("ice"));
  const auto sent = f.signals("cand").front().get("c")->array;
  assert(sent.size() == 2);
  for (const auto &cand : sent)
    assert(cand.string.find("raddr") == std::string::npos);
  assert(f.events("net", "message").size() == 1);
  f.platform.event("up", 1, ",\"path\":\"lan\",\"rttMs\":18");
  f.loop.pump();
  assert(f.events("direct", "up").empty());
  f.platform.event("up", 1, ",\"path\":\"direct\",\"rttMs\":18.5");
  f.loop.pump();
  assert(f.events("direct", "up").size() == 1);
  assert(f.events("direct", "up").front().num("rttMs") == 18.5);
  // The helper's counters reach the log every fifth stats event while up, and once more when the link ends.
  const auto traffic = [&f](const std::string &needle) {
    size_t n = 0;
    for (const auto &line : f.platform.logs)
      if (line.find(needle) != std::string::npos) ++n;
    return n;
  };
  for (int i = 1; i <= 5; ++i)
    f.platform.event("stats", 1, ",\"counters\":{\"rttP50Ms\":18.500,\"inDatagrams\":" + std::to_string(i * 10) +
                                     ",\"outDatagrams\":40,\"rate\":0,\"not_up\":3}");
  f.loop.pump();
  assert(traffic("direct link 1: traffic: in 50 / out 40 datagrams, drops: not_up 3") == 1);
  assert(traffic("traffic: in 40 ") == 0);
  // Packets on a pair this side had not selected: said at once when the count rises, not on the 10 s cadence.
  f.platform.event("stats", 1, ",\"counters\":{\"inDatagrams\":51,\"outDatagrams\":41,\"offPair\":7}");
  f.platform.event("stats", 1, ",\"counters\":{\"inDatagrams\":52,\"outDatagrams\":42,\"offPair\":7}");
  f.loop.pump();
  assert(traffic("direct link 1: packets on a path this side had not picked (the two sides picked different paths), 7 so far") == 1);
  f.platform.event("stats", 1, ",\"counters\":{\"inDatagrams\":50,\"outDatagrams\":40,\"not_up\":3}");
  f.loop.pump();
  f.ask("directClose", value("{\"link\":1}"));
  f.ask("directClose", value("{\"link\":1}"));
  f.platform.event("close", 1, ",\"code\":\"lost\"");
  f.loop.pump();
  assert(f.events("direct", "close").size() == 1 && f.signals("bye").size() == 1);
  assert(traffic("traffic at the end: in 50 / out 40 datagrams, drops: not_up 3") == 1);
  Fixture silence;
  silence.ready();
  silence.platform.event("up", 1, ",\"path\":\"direct\",\"rttMs\":0");
  silence.loop.pump();
  assert(silence.events("direct", "up").empty());
  silence.loop.advance(10000);
  assert(str(silence.events("direct", "close").front(), "code") == "peer_silent");
  Fixture expired;
  auto conn = expired.open();
  expired.welcomeRoom();
  expired.wire()->incoming(offer());
  expired.loop.pump();
  expired.loop.advance(15001);
  assert(expired.ask("directAttach").ok);
  assert(expired.ask("directOpen", value(Object().num("conn", conn).str("peer", "bob").text())).ok);
  assert(expired.platform.withOp("handshake").empty());
  for (const auto &why : {"declined", "unsupported"}) {
    Fixture g;
    g.ready();
    g.wire()->incoming(value(Object()
                                 .str("kind", "yg.direct")
                                 .num("v", 1)
                                 .str("op", "bye")
                                 .str("g", "older")
                                 .str("why", why)
                                 .text()));
    g.loop.pump();
    assert(str(g.events("direct", "close").front(), "code") == "peer_" + std::string(why));
  }
  Fixture generation;
  generation.ready();
  generation.remote();
  generation.wire()->incoming(offer("new-generation"));
  generation.loop.pump();
  assert(str(generation.events("direct", "close").front(), "code") == "peer_left");
}
// Two players in one house may link over their own network, once the server says they share an address.
void homeNetwork() {
  const auto net = [](const std::string &peer, bool same) {
    return value(Object().str("kind", "yg.direct").num("v", 1).str("op", "net").raw("peer", peer).flag("same", same).text());
  };
  const auto offers = [](Fixture &f) { return f.platform.withOp("offer"); };
#ifdef __linux__
  const bool allowed = false;
#else
  const bool allowed = true;
#endif
  for (const std::string &peer : {std::string("\"bob\""), std::string("1")}) {
    Fixture f;
    f.ready();
    f.remote();
    assert(offers(f).size() == 1 && f.signals("cand").front().get("c")->array.size() == 2);
    // Inside a player's message it means nothing, and neither does a stranger's name.
    f.wire()->incoming(net("\"bob\"", true));
    f.wire()->message(net("\"stranger\"", true));
    f.wire()->message(net("\"alice\"", true));
    f.loop.pump();
    assert(offers(f).size() == 1);
    f.wire()->message(net(peer, true));
    f.loop.pump();
    if (!allowed) {
      assert(offers(f).size() == 1);
      continue;
    }
    assert(offers(f).size() == 2 && offers(f).back().flag("lanAllowed") == true);
    assert(f.signals("cand").back().get("c")->array.size() == 1);
    assert(f.signals("cand").back().get("c")->array[0].string == privateCandidate);
    f.wire()->incoming(value(Object()
                                 .str("kind", "yg.direct")
                                 .num("v", 1)
                                 .str("op", "cand")
                                 .str("g", "peer-generation")
                                 .raw("c", strings({privateCandidate, publicCandidate}))
                                 .flag("done", true)
                                 .text()));
    f.loop.pump();
    assert(f.platform.withOp("candidates").back().get("candidates")->array.size() == 2);
    f.platform.event("up", 1, ",\"path\":\"lan\",\"rttMs\":1");
    f.loop.pump();
    assert(str(f.events("direct", "up").front(), "path") == "lan");
    // The same answer again changes nothing; a different one ends the link so the game opens a new one.
    f.wire()->message(net(peer, true));
    f.loop.pump();
    assert(f.events("direct", "close").empty());
    f.wire()->message(net(peer, false));
    f.loop.pump();
    assert(str(f.events("direct", "close").front(), "code") == "closed");
  }
  if (!allowed) return;
  // Marked before the link opens, and kept while the other player is only away.
  Fixture early;
  const auto conn = early.open();
  early.welcomeRoom();
  early.wire()->message(net("\"bob\"", true));
  early.wire()->message(value(
      "{\"t\":\"players\",\"players\":[{\"id\":\"alice\",\"seat\":0},{\"id\":\"bob\",\"seat\":1}]}"));
  early.loop.pump();
  assert(early.ask("directAttach").ok);
  assert(early.ask("directOpen", value(Object().num("conn", conn).str("peer", "bob").text())).ok);
  assert(offers(early).back().flag("lanAllowed") == true);
  // A player who hides their address never gets a home-network link.
  early.remote(true);
  assert(offers(early).back().flag("lanAllowed") == false && offers(early).back().flag("relayOnly") == true);
}
void timingAndRecovery() {
  for (bool allocated : {false, true}) {
    Fixture f;
    f.ready();
    f.remote();
    f.loop.advance(4900);
    if (allocated) {
      f.platform.event("state", 1, ",\"turnAllocation\":200");
      f.loop.pump();
      f.loop.advance(4999);
      f.platform.event("state", 1, ",\"turnAllocation\":200");
      f.platform.event("no_path");
      f.loop.pump();
    } else
      f.loop.advance(99);
    assert(f.events("direct", "close").empty());
    f.loop.advance(1);
    assert(str(f.events("direct", "close").front(), "code") == "unreachable");
    assert(f.platform.withOp("offer").size() == 1);
  }
  Fixture late;
  late.ready();
  late.remote();
  late.loop.advance(4900);
  late.platform.event("state", 1, ",\"turnAllocation\":200");
  late.loop.pump();
  late.loop.advance(4999);
  late.platform.event("up", 1, ",\"path\":\"relay\",\"rttMs\":18");
  late.loop.pump();
  assert(late.events("direct", "up").size() == 1);
  late.loop.advance(10000);
  assert(str(late.events("direct", "close").front(), "code") == "lost");
  Fixture drop;
  drop.ready();
  drop.up();
  drop.wire()->drop();
  drop.loop.pump();
  drop.healthy(19999);
  assert(drop.events("direct", "close").empty());
  drop.loop.advance(1);
  assert(str(drop.events("direct", "close").front(), "code") == "room_closed");
  Fixture recover;
  recover.ready();
  recover.up();
  auto old = recover.wire();
  old->drop();
  recover.loop.pump();
  recover.open();
  recover.welcomeRoom();
  recover.healthy(20001);
  assert(recover.events("direct", "close").empty());
  assert(recover.ask("directOpen", value("{\"conn\":2,\"peer\":\"bob\"}")).code == "exists");
  assert(recover.ask("netClose", value("{\"conn\":2}")).ok);
  assert(str(recover.events("direct", "close").front(), "code") == "room_closed");
  Fixture invalid;
  invalid.ready();
  invalid.up();
  invalid.wire()->drop();
  invalid.loop.pump();
  invalid.open();
  invalid.welcomeRoom("alice", "{\"players\":[{\"id\":\"alice\",\"seat\":0},{\"id\":\"bob\",\"seat\":2}]}");
  invalid.healthy(20000);
  assert(str(invalid.events("direct", "close").front(), "code") == "room_closed");
  for (const auto &reason : {"dropped", "left", "kicked"}) {
    Fixture leave;
    leave.ready();
    leave.up();
    leave.wire()->message(value(Object()
                                    .str("t", "leave")
                                    .raw("player", "{\"id\":\"bob\"}")
                                    .str("reason", reason)
                                    .raw("players", "[{\"id\":\"alice\",\"seat\":0}]")
                                    .text()));
    leave.loop.pump();
    if (std::string(reason) == "dropped") {
      assert(leave.events("direct", "close").empty());
      leave.healthy(20000);
    }
    assert(str(leave.events("direct", "close").front(), "code") == "peer_left");
  }
}
void candidatesAndCaps() {
  Fixture f;
  f.ready();
  f.remote(true);
  assert(f.platform.withOp("offer").size() == 2);
  assert(f.platform.withOp("offer").back().flag("relayOnly") == true);
  assert(f.platform.withOp("handshake").back().flag("relayOnly") == true);
  auto cand = [&](const std::string &g, const std::vector<std::string> &c, bool done = true) {
    f.wire()->incoming(value(Object()
                                 .str("kind", "yg.direct")
                                 .num("v", 1)
                                 .str("op", "cand")
                                 .str("g", g)
                                 .raw("c", strings(c))
                                 .flag("done", done)
                                 .text()));
    f.loop.pump();
  };
  cand("wrong", {relayCandidate});
  assert(f.platform.withOp("candidates").empty());
  cand("peer-generation", {publicCandidate, privateCandidate, relayCandidate});
  assert(f.platform.withOp("candidates").back().get("candidates")->array.size() == 1);
  cand("peer-generation", {"candidate:1 1 UDP 100 127.0.0.1 20000 typ relay"});
  assert(f.platform.withOp("candidates").size() == 1);
  cand("peer-generation", std::vector<std::string>(6, relayCandidate));
  assert(f.platform.withOp("candidates").size() == 1);
  for (const auto &signal : f.signals("cand"))
    for (const auto &item : signal.get("c")->array)
      assert(item.string.find("raddr") == std::string::npos);
  Fixture invalid;
  invalid.platform.localCandidates = {"candidate:1 1 UDP 100 127.0.0.1 20000 typ host"};
  invalid.ready();
  assert(str(invalid.events("direct", "close").front(), "code") == "helper_failed");
  Fixture cap;
  const auto conn = cap.open();
  cap.welcomeRoom("alice", "{\"matchId\":null,\"players\":[{\"id\":\"alice\"},{\"id\":\"bob\"},"
                           "{\"id\":\"carol\"},{\"id\":\"dave\"},{\"id\":\"eve\"}]}");
  assert(cap.ask("directAttach").ok);
  for (const auto &peer : {"bob", "carol", "dave"})
    assert(cap.ask("directOpen", value(Object().num("conn", conn).str("peer", peer).text())).ok);
  assert(cap.ask("directOpen", value(Object().num("conn", conn).str("peer", "eve").text())).code ==
         "rate_links");
  for (int i = 1; i <= 3; ++i)
    cap.ask("directClose", value(Object().num("link", i).text()));
  assert(cap.ask("directOpen", value(Object().num("conn", conn).str("peer", "bob").text())).ok);
  cap.ask("directClose", value("{\"link\":4}"));
  assert(cap.ask("directOpen", value(Object().num("conn", conn).str("peer", "bob").text())).code ==
         "rate_links");
  cap.loop.advance(1000);
  assert(num(value(cap.ask("directOpen", value(Object().num("conn", conn).str("peer", "bob").text())).result),
             "link") == 5);
}
void faultsAndReentrancy() {
  Fixture outgoing;
  outgoing.ready();
  outgoing.remote();
  for (int i = 0; i < 12; ++i) {
    outgoing.platform.event("candidates", 1,
                            i % 2 ? ",\"candidates\":[],\"done\":false" : ",\"candidates\":[],\"done\":true");
    outgoing.loop.pump();
  }
  assert(outgoing.signals("cand").size() == 9);
  assert(str(outgoing.events("direct", "close").front(), "code") == "unreachable");
  assert(outgoing.signals("bye").empty());
  Fixture incoming;
  incoming.ready();
  incoming.remote();
  for (int i = 0; i < 9; ++i)
    incoming.wire()->incoming(
        value("{\"kind\":\"yg.direct\",\"v\":1,\"op\":\"unknown\",\"g\":\"peer-generation\"}"));
  auto final = value(Object()
                         .str("kind", "yg.direct")
                         .num("v", 1)
                         .str("op", "cand")
                         .str("g", "peer-generation")
                         .raw("c", strings({relayCandidate}))
                         .flag("done", true)
                         .text());
  incoming.wire()->incoming(final);
  incoming.loop.pump();
  assert(incoming.platform.withOp("candidates").empty());
  incoming.loop.advance(1000);
  incoming.wire()->incoming(final);
  incoming.loop.pump();
  assert(incoming.platform.withOp("candidates").size() == 1);
  for (const auto &text :
       {std::string("{\"x\":\"\\ud800\",\"d\":\"yg.direct\"}"), std::string("[1e309,\"yg.direct\"]"),
        std::string("{\"é\":{},\"\\u00e9\":\"yg.direct\"}")})
    assert(incoming.ask("netSend", value(Object().num("conn", 1).str("data", text).text())).code ==
           "protocol");
  assert(incoming
             .ask("netSend",
                  value(Object().num("conn", 1).str("data", "{\"é\":\"yg.direct\",\"\\u00e9\":{}}").text()))
             .ok);
  for (const auto &bad : {std::string(42, 'A'), std::string(44, 'A'), std::string(43, '+')}) {
    Fixture invalid;
    invalid.platform.localPub = bad;
    invalid.ready();
    assert(str(invalid.events("direct", "close").front(), "code") == "helper_failed");
    assert(invalid.signals("offer").empty());
  }
  Fixture description;
  description.ready();
  auto badOffer = offer();
  set(badOffer, "desc", value(json::quote(desc + publicCandidate)));
  description.wire()->incoming(badOffer);
  description.loop.pump();
  assert(description.platform.withOp("handshake").empty());
  Fixture changedKey;
  changedKey.ready();
  changedKey.platform.localPub = std::string(43, 'B');
  changedKey.remote(true);
  assert(str(changedKey.events("direct", "close").front(), "code") == "helper_failed");
  Fixture throwing;
  throwing.platform.throwLinks = true;
  assert(throwing.ask("directAttach").code == "no_direct");
  throwing.platform.throwConnect = true;
  const auto token = throwing.remember();
  assert(!throwing.ask("netOpen", value(Object().str("ticket", token).text())).ok);
  Fixture dropInSend;
  dropInSend.open();
  auto wire = dropInSend.wire();
  wire->forwarded = [wire](const std::string &) { wire->drop(); };
  assert(dropInSend.ask("netSend", value("{\"conn\":1,\"data\":\"x\"}")).ok);
  wire->forwarded = {};
  assert(dropInSend.events("net", "close").size() == 1);
  TestLoop loop;
  FakePlatform platform;
  std::unique_ptr<Rooms> doomed;
  size_t opened = 0;
  doomed = std::make_unique<Rooms>(loop, platform, [&](const std::string &text) {
    if (str(value(text), "event") == "open") {
      ++opened;
      doomed.reset();
    }
  });
  doomed->remember(value(Object().str("ticket", ticket()).str("url", "wss://rooms.yougame.co").text()));
  doomed->request("netOpen", value(Object().str("ticket", ticket()).text()), [](Answer a) { assert(a.ok); });
  loop.pump();
  assert(!doomed && opened == 1);
  platform.sockets.front()->drop();
  loop.pump();
  Rooms callbackThrows(loop, platform, [](const std::string &) { throw std::runtime_error("fixture"); });
  callbackThrows.request("directClose", value("{}"), [](Answer) { throw std::runtime_error("fixture"); });
}
void rosterTransitions() {
  Fixture f;
  f.ready("{\"matchId\":null,\"playing\":false,\"lifecycle\":\"game\","
          "\"players\":[{\"id\":\"alice\"},{\"id\":\"bob\"}],\"participants\":["
          "{\"id\":\"alice\",\"connectionId\":\"alice\",\"slot\":1},"
          "{\"id\":\"bob\",\"connectionId\":\"bob\",\"slot\":0}]}");
  f.up();
  assert(num(f.platform.withOp("offer").front(), "localSeat") == 1);
  const auto binding = dump(*f.platform.withOp("handshake").front().get("binding"));
  assert(str(value(binding), "match") == "lobby");
  f.wire()->message(
      value("{\"t\":\"start\",\"matchId\":\"next\",\"players\":[{\"id\":\"bob\"},"
            "{\"id\":\"alice\"}],\"matchParticipants\":[{\"id\":\"bob\",\"connectionId\":\"bob\",\"slot\":0},"
            "{\"id\":\"alice\",\"connectionId\":\"alice\",\"slot\":1}]}"));
  f.loop.pump();
  assert(f.events("direct", "close").empty());
  f.platform.event("candidates", 1, ",\"candidates\":[],\"done\":true");
  f.loop.pump();
  assert(dump(*f.platform.withOp("handshake").front().get("binding")) == binding);
  f.wire()->message(value("{\"t\":\"lobby\",\"players\":[{\"id\":\"alice\"},{\"id\":\"bob\"}]}"));
  f.loop.pump();
  assert(f.events("direct", "close").empty());
  f.wire()->message(value("{\"t\":\"lobby\",\"players\":[{\"id\":\"alice\",\"seat\":0},"
                          "{\"id\":\"bob\",\"seat\":1}]}"));
  f.loop.pump();
  assert(str(f.events("direct", "close").front(), "code") == "room_closed");
  Fixture account;
  const auto token = ticket("alice", false, "{\"u\":\"raw\",\"gu\":\"game-user\"}");
  account.rooms.remember(value(Object()
                                   .str("ticket", token)
                                   .str("url", "wss://rooms.yougame.co")
                                   .raw("player", "{\"user\":\"alias\"}")
                                   .text()));
  assert(account.ask("netOpen", value(Object().str("ticket", token).text())).ok);
  account.welcomeRoom("alice", "{\"players\":[{\"id\":\"alice\",\"user\":\"game-user\"},{\"id\":\"bob\"}]}");
  assert(account.ask("directOpen", value("{\"conn\":1,\"peer\":\"bob\"}")).code == "not_room");
  account.welcomeRoom("alice", "{\"players\":[{\"id\":\"alice\",\"user\":\"alias\"},{\"id\":\"bob\"}]}");
  assert(account.ask("directAttach").ok);
  assert(account.ask("directOpen", value("{\"conn\":1,\"peer\":\"bob\"}")).ok);
}
void pairTest() {
  // The fake server forwards only the reserved peer envelopes, as rooms does.
  Fixture a, b;
  a.platform.autoUp = b.platform.autoUp = true;
  a.open("alice");
  b.open("bob");
  a.welcomeRoom("alice");
  b.welcomeRoom("bob");
  a.wire()->forwarded = [&](const std::string &text) {
    const auto m = value(text);
    if (m.get("d")) b.wire()->incoming(*m.get("d"), "alice");
  };
  b.wire()->forwarded = [&](const std::string &text) {
    const auto m = value(text);
    if (m.get("d")) a.wire()->incoming(*m.get("d"), "bob");
  };
  assert(a.ask("directAttach").ok);
  assert(a.ask("directOpen", value("{\"conn\":1,\"peer\":\"bob\"}")).ok);
  b.loop.pump();
  assert(b.platform.starts == 0);
  assert(b.ask("directAttach").ok);
  assert(b.ask("directOpen", value("{\"conn\":1,\"peer\":\"alice\"}")).ok);
  for (int i = 0; i < 4; ++i) {
    a.loop.pump();
    b.loop.pump();
  }
  assert(a.events("direct", "up").size() == 1 && b.events("direct", "up").size() == 1);
  const auto ac = a.platform.withOp("handshake").front(), bc = b.platform.withOp("handshake").front();
  const auto &ab = *ac.get("binding");
  const auto &bb = *bc.get("binding");
  for (const char *key : {"room", "game", "match"})
    assert(str(ab, key) == str(bb, key));
  assert(str(ab, "localId") == str(bb, "peerId") && str(ab, "peerId") == str(bb, "localId"));
  assert(str(ab, "localGeneration") == str(bb, "peerGeneration"));
  assert(str(ab, "peerGeneration") == str(bb, "localGeneration"));
  assert(a.platform.withOp("offer").front().flag("controlling") == true);
  assert(b.platform.withOp("offer").front().flag("controlling") == false);
  assert(num(b.platform.withOp("offer").front(), "localSeat") == 1);
  assert(num(b.platform.withOp("offer").front(), "peerSeat") == 0);
  a.wire()->forwarded = {};
  b.wire()->forwarded = {};
}
// Only fingerprints leave this test process; the compatibility runner never prints signaling.
std::string canonical(V v) {
  if (v.type == T::Object) {
    std::sort(v.object.begin(), v.object.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    for (auto &p : v.object)
      if (p.first == "g" || p.first == "localGeneration" || p.first == "peerGeneration")
        p.second = value("\"generation\"");
  }
  if (v.type == T::Array) {
    std::string out = "[";
    for (const auto &item : v.array)
      out += (out.size() > 1 ? "," : "") + canonical(item);
    return out + "]";
  }
  if (v.type != T::Object) return dump(v);
  std::string out = "{";
  for (const auto &p : v.object)
    out += (out.size() > 1 ? "," : "") + json::quote(p.first) + ":" + canonical(p.second);
  return out + "}";
}
void fingerprint(const char *name, const V &v) {
  uint64_t hash = 14695981039346656037ULL;
  for (unsigned char c : canonical(v)) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  std::cout << name << " " << std::hex << hash << std::dec << "\n";
}
void compatibility() {
  Fixture f;
  f.ready();
  f.remote();
  f.up();
  fingerprint("hello", value(f.rooms.hello()));
  fingerprint("offer", f.signals("offer").front());
  fingerprint("cand", f.signals("cand").front());
  auto command = f.platform.withOp("offer").front();
  command.object.erase(
      std::remove_if(command.object.begin(), command.object.end(),
                     [](const auto &item) { return item.first == "op" || item.first == "id"; }),
      command.object.end());
  fingerprint("helperOffer", command);
  command = f.platform.withOp("handshake").front();
  command.object.erase(std::remove_if(command.object.begin(), command.object.end(),
                                      [](const auto &item) { return item.first == "op"; }),
                       command.object.end());
  fingerprint("handshake", command);
  fingerprint("up", f.events("direct", "up").front());
  f.ask("directClose", value("{\"link\":1}"));
  fingerprint("bye", f.signals("bye").front());
  fingerprint("close", f.events("direct", "close").front());
}
} // namespace
void replayRooms() {
  Fixture f;
  assert(f.rooms.recordRoom().code.empty());
  f.open("alice", true); // queue is never a replay room
  assert(f.rooms.recordRoom().code.empty());
  const auto conn = f.open();
  assert(f.rooms.recordRoom().code == "abcdef" && !f.rooms.recordRoom().over);
  assert(f.ask("netClose", value(Object().num("conn", conn).text())).ok);
  assert(f.rooms.recordRoom().code == "abcdef" && f.rooms.recordRoom().over);
  f.loop.advance(900000);
  assert(f.rooms.recordRoom().code == "abcdef");
  f.loop.advance(1);
  assert(f.rooms.recordRoom().code.empty());
  f.open("alice", false, R"({"c":"ghijkl","exp":3000})");
  assert(f.rooms.recordRoom().code == "ghijkl" && !f.rooms.recordRoom().over);
  f.wire()->drop(); f.loop.pump();
  assert(f.rooms.recordRoom().code == "ghijkl" && !f.rooms.recordRoom().over); // reconnect is not match end
  f.open("alice", false, R"({"c":"mnopqr","exp":3000})");
  assert(f.rooms.recordRoom().code == "mnopqr" && !f.rooms.recordRoom().over);
  f.rooms.end();
  assert(f.rooms.recordRoom().code == "mnopqr" && f.rooms.recordRoom().over);
}
int main(int argc, char **argv) {
  if (argc == 2 && std::string(argv[1]) == "--compat") {
    compatibility();
    return 0;
  }
  brokerTests();
  watchAndWorlds();
  matchingAndRegistry();
  limitsAndReserved();
  attachAndLifetime();
  directCases();
  homeNetwork();
  timingAndRecovery();
  candidatesAndCaps();
  faultsAndReentrancy();
  rosterTransitions();
  pairTest();
  replayRooms();
  std::cout << "rooms: 13 test groups passed\n";
}
