// Run on macOS or Linux, next to the built library. Talks to staging; its secrets and locks stay in a folder of its
// own, never in the player's. The two direct-link engines reach each other over this computer alone.
#include <stdlib.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <random>
#include <thread>
#include <vector>

#include "json.hpp"
#include "json_write.hpp"
#include "ring.hpp"
#include "win.hpp"
#include "yougame_online.h"

using namespace ygonline;
namespace sec = yglink::section;
using yglink::json::Value;

namespace {
int failures = 0;
void check(const char* what, bool ok) {
  std::cout << (ok ? "ok   " : "FAIL ") << what << '\n';
  failures += !ok;
}
template <class F> bool until(Loop& loop, int seconds, F done) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  while (!done() && std::chrono::steady_clock::now() < end) {
    loop.turn();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return done();
}
std::string text(const Value& v, const char* name) { return v.str(name).value_or(""); }

// One player: a platform, its link engine, and the game's end of the ring.
struct Player {
  std::unique_ptr<Platform> platform;
  Handles game, engine;
  Value offer;
  bool attached = false, offered = false, up = false;
  Player* peer = nullptr;
  bool start(Loop& loop) {
    platform = makePlatform(loop, [](const std::string&) {});
    return platform && platform->startLinks(&game, &engine, [this](std::string line) {
      const auto v = yglink::json::parse(line);
      if (!v) return;
      const auto re = v->integer("re", 1, 2);
      const bool ok = v->flag("ok").value_or(false);
      if (re == 1) attached = ok;
      if (re == 2 && ok) { offer = *v; offered = true; }
      if (text(*v, "event") == "up") up = true;
      if (text(*v, "event") == "candidates") {
        std::string list;
        for (const auto& c : v->get("candidates")->array) list += (list.empty() ? "" : ",") + yglink::json::quote(c.string);
        peer->platform->links(Object().str("op", "candidates").num("link", 1).raw("candidates", "[" + list + "]")
            .flag("done", v->flag("done").value_or(false)).text());
      }
    });
  }
  void handshake(const std::string& me, const std::string& them) {
    const auto binding = Object().str("room", "r").str("game", "g").str("match", "m").str("localId", me).str("peerId", them)
        .str("localGeneration", me).str("peerGeneration", them).text();
    platform->links(Object().str("op", "handshake").num("link", 1).str("desc", text(peer->offer, "desc"))
        .str("pub", text(peer->offer, "pub")).flag("relayOnly", false).raw("binding", binding).text());
  }
};
std::atomic<bool> said{false};
std::mutex heardLock;
std::vector<std::string> heard;  // every line the library's host said (guest smoke)
// The answer to request `id`, or a net event for `conn`, once it arrives.
std::optional<Value> heardOne(Loop& loop, int seconds, const std::function<bool(const Value&)>& want) {
  std::optional<Value> found;
  until(loop, seconds, [&] {
    std::lock_guard lock(heardLock);
    for (const auto& l : heard)
      if (const auto v = yglink::json::parse(l.substr(l.find('{')))) if (want(*v)) { found = *v; return true; }
    return false;
  });
  return found;
}
}  // namespace

int main() {
  // YGONLINE_SMOKE_GUEST=<listing name on staging>: also a guest queue search (POST /api/omc/queue, then its signed
  // socket) as an agent test seat in a pool of its own run tag. YGONLINE_SMOKE_PROFILE (default <name>@0) and
  // YGONLINE_SMOKE_FINGERPRINT (64 hex, default zeros) name the pool. Staging only.
  const char* guestGame = getenv("YGONLINE_SMOKE_GUEST");
  if (guestGame && *guestGame) {
    setenv("YOUGAME_STAGING", "1", 1);
    setenv("YOUGAME_AGENT_TEST", "1", 1);
    if (!getenv("YOUGAME_TEST_POOL")) setenv("YOUGAME_TEST_POOL", ("posix-smoke-" + std::to_string(std::random_device{}())).c_str(), 1);
  }
  char folder[] = "smoke-state.XXXXXX", here[4096];
  if (!mkdtemp(folder) || !getcwd(here, sizeof here)) return 1;
  const std::string state = std::string(here) + "/" + folder;
  setenv("XDG_STATE_HOME", state.c_str(), 1);

  Loop loop;
  Player a, b;
  a.peer = &b;
  b.peer = &a;
  const bool started = a.start(loop) && b.start(loop);
  check("link engines start", started);
  if (!started) return 1;

  int status = 0, refused = -1;
  size_t length = 0;
  HttpRequest get;
  get.url = "https://staging.yougame.co/oauth/game-client?game=project-rollback";
  a.platform->http(get, [&](HttpReply r) { status = r.status; length = r.body.size(); });
  get.url = "http://staging.yougame.co/";
  a.platform->http(get, [&](HttpReply r) { refused = r.status; });
  check("https answers", until(loop, 30, [&] { return status && refused >= 0; }) && status == 200 && length > 0);
  check("http is refused", refused == 0);

  // Two players of a made-up game in one staging room: what one says reaches the other.
  const auto token = [&] {
    std::string hex;
    for (const char c : a.platform->random(5)) { hex += char('a' + (c & 15)); hex += char('a' + (c >> 4 & 15)); }
    return hex;
  };
  const std::string room = token(), secret = token() + token(), message(9000, 'y');
  struct Seat { std::unique_ptr<Ws> ws; bool opened = false, closed = false, welcome = false, heard = false; int code = 0; } seats[2];
  for (int i = 0; i < 2; ++i) {
    HttpRequest ask;
    ask.method = "POST";
    ask.url = "https://staging.yougame.co/api/multiplayer/ticket";
    ask.type = "application/json";
    ask.body = Object().str("dev", "posix-smoke-" + room).str("player_id", "smoke-" + secret + std::to_string(i)).str("name", "Agent test")
        .num("players", 2).str("mode", "duel").str("room", room).text();
    a.platform->http(std::move(ask), [&, i](HttpReply r) {
      Seat& seat = seats[i];
      const auto v = yglink::json::parse(r.body);
      if (!v || r.status != 200) { std::cout << "     ticket status " << r.status << '\n'; seat.closed = true; return; }
      WsHandlers on;
      on.open = [&seat] { seat.opened = true; };
      on.message = [&](std::string t) {
        seat.welcome |= t.find("\"t\":\"welcome\"") != std::string::npos;
        seat.heard |= t.find(message) != std::string::npos;
      };
      on.close = [&seat](int c, std::string, bool failed) { seat.closed = true; seat.code = failed ? -1 : c; };
      std::string url = text(*v, "url");
      url.replace(0, url.find(':'), "wss");
      seat.ws = a.platform->connect(url + "/room/" + room + "?ticket=" + text(*v, "ticket"), 1024 * 1024, std::move(on));
    });
  }
  check("two websockets open", until(loop, 30, [&] { return (seats[0].opened && seats[1].opened) || seats[0].closed || seats[1].closed; }) &&
      seats[0].opened && seats[1].opened);
  until(loop, 10, [&] { return seats[0].welcome && seats[1].welcome; });
  if (seats[0].ws) seats[0].ws->send(Object().str("t", "msg").str("d", message).text());
  check("a long message crosses the room", until(loop, 10, [&] { return seats[1].heard; }));
  for (Seat& seat : seats) if (seat.ws) seat.ws->close(1000, "left");
  check("they close cleanly", until(loop, 10, [&] { return seats[0].closed && seats[1].closed; }) && seats[0].code == 1000 && seats[1].code == 1000);

  a.platform->saveSecret("smoke", "first");
  a.platform->saveSecret("smoke", "second");
  const bool kept = b.platform->loadSecret("smoke") == "second";
  a.platform->saveSecret("smoke", "");
  check("secret kept, replaced and erased", kept && b.platform->loadSecret("smoke").empty());
  auto held = a.platform->lock("smoke");
  const bool second = bool(b.platform->lock("smoke"));
  held.reset();
  check("lock held by one at a time", !second && b.platform->lock("smoke"));
  check("program hash", a.platform->programSha256().size() == 64);
  check("random", a.platform->random(16) != a.platform->random(16));

  for (Player* p : {&a, &b}) {
    p->platform->links(Object().str("op", "attach").num("id", 1).num("section", int64_t(p->engine.section))
        .num("toApp", int64_t(p->engine.toApp)).num("toGame", int64_t(p->engine.toGame)).text());
    p->platform->links(Object().str("op", "offer").num("id", 2).num("link", 1).str("host", "10.255.0.1").num("port", 7777)
        .num("localSeat", p == &b).num("peerSeat", p == &a).flag("controlling", p == &a).flag("relayOnly", false)
        .flag("turn", false).raw("ice", "[]").text());
  }
  check("link engines attach and offer", until(loop, 10, [&] { return a.offered && b.offered; }) && a.attached && b.attached);
  a.handshake("a", "b");
  b.handshake("b", "a");
  check("direct link comes up", until(loop, 20, [&] { return a.up && b.up; }));
  // What the game does: one datagram into its ring, a byte to wake the engine, and the other game reads it.
  uint8_t slot[16]{}, got[16]{}, head[4]{1, 0, 0, 0};
  sec::put16le(slot, 4);
  sec::put16le(slot + 2, 1);
  memcpy(slot + 8, "ping", 4);
  const bool sent = pwrite(int(a.game.section), slot, sizeof slot, sec::OUT_RING + sec::RING_HEADER) > 0 &&
      pwrite(int(a.game.section), head, sizeof head, sec::OUT_RING) > 0 && write(int(a.game.toApp), "", 1) > 0;
  check("a datagram crosses it", sent && until(loop, 5, [&] {
    return pread(int(b.game.section), got, sizeof got, sec::IN_RING + sec::RING_HEADER) > 0 && memcmp(got + 8, "ping", 4) == 0;
  }));
  for (Seat& seat : seats) seat.ws.reset();
  b.platform.reset();
  a.platform.reset();

  const yg_host* host = yg_online_host();
  check("the library loads from the program's own folder", host);
  if (host) {
    const char line[] = "yg {\"id\":1,\"type\":\"hello\",\"game\":\"project-rollback\"}\n";
    const bool running = host->open(host->ctx, 1, [](void*, const char* l, size_t n) {
      if (std::string(l, n).find("\"ok\":true") != std::string::npos) said = true;
      std::lock_guard lock(heardLock);
      heard.emplace_back(l, n);
    }, nullptr);
    if (running) host->write(host->ctx, line, sizeof line - 1);
    check("it answers the game's hello", until(loop, 20, [] { return said.load(); }));
    if (running && guestGame && *guestGame) {
      // A guest search signed in this process, as Match::find sends it with {"guest":true}. Prints codes, never the
      // socket, ticket or a key.
      std::string seed;
      std::random_device rd;
      for (int i = 0; i < 32; ++i) { const unsigned c = rd() & 255; seed += "0123456789abcdef"[c >> 4]; seed += "0123456789abcdef"[c & 15]; }
      const char* profile = getenv("YGONLINE_SMOKE_PROFILE");
      const char* fingerprint = getenv("YGONLINE_SMOKE_FINGERPRINT");
      std::string ask = "yg " + Object().num("id", 2).str("type", "omcQueue").str("profile", profile && *profile ? profile : std::string(guestGame) + "@0")
          .str("omc_fingerprint", fingerprint && *fingerprint ? fingerprint : std::string(64, '0')).str("mode", "unranked").str("omc_seed", seed).text() + "\n";
      host->write(host->ctx, ask.c_str(), ask.size());
      for (auto& c : ask) c = 0;
      const auto a = heardOne(loop, 30, [](const Value& v) { return v.integer("re", 2, 2).has_value(); });
      const std::string code = a ? text(*a, "code") : "no answer";
      std::cout << "     guest queue: " << (a && a->flag("ok") == true ? "queued" : code) << '\n';
      // A refusal after the signature and delegation checks (no_game, no_pool, multiplayer_off, busy...) still proves both.
      const bool signedOk = a && (a->flag("ok") == true || (code != "unsigned" && code != "bad_signature" && code != "bad_delegation" &&
          code != "delegation_expired" && code != "clock" && code != "replay" && code != "bad_request" && !code.empty()));
      check("guest queue request is signed and delegated", signedOk);
      if (a && a->flag("ok") == true) {
        const auto* r = a->get("result");
        const std::string open = "yg " + Object().num("id", 3).str("type", "netOpen").str("ticket", r ? text(*r, "ticket") : "").num("accept", 1).text() + "\n";
        host->write(host->ctx, open.c_str(), open.size());
        const auto o = heardOne(loop, 10, [](const Value& v) { return v.integer("re", 3, 3).has_value(); });
        const auto conn = o && o->get("result") ? o->get("result")->integer("conn", 1, 9007199254740991LL).value_or(0) : 0;
        // Rooms' net events reach the game as {"push": {"type": "net", "conn", "event", ...}}.
        const auto pushed = heardOne(loop, 20, [conn](const Value& v) {
          const auto* p = v.get("push");
          return conn && p && text(*p, "type") == "net" && p->integer("conn", conn, conn) && (text(*p, "event") == "open" || text(*p, "event") == "close");
        });
        const std::optional<Value> e = pushed ? std::optional<Value>(*pushed->get("push")) : std::nullopt;
        if (!e || text(*e, "event") != "open") {
          std::cout << "     netOpen " << (o ? (o->flag("ok") == true ? "ok" : text(*o, "code")) : "no answer") << ", socket "
                    << (e ? text(*e, "event") + " " + std::to_string(e->integer("code", 0, 65535).value_or(0)) + " " + text(*e, "reason") : "no event") << '\n';
          std::lock_guard lock(heardLock);
          for (const auto& l : heard) if (l.find("\"event\":\"error\"") != std::string::npos) std::cout << "     socket error event\n";
        }
        check("guest queue socket opens with its signed upgrade", e && text(*e, "event") == "open");
        // YGONLINE_SMOKE_GUEST_MATCH=1: stay in the queue for another guest (run two at once with one pool tag), accept
        // its proposal and wait for the go. Prints the queue, proposal and room codes, never the ticket.
        const char* matchOn = getenv("YGONLINE_SMOKE_GUEST_MATCH");
        if (conn && e && text(*e, "event") == "open" && matchOn && std::string(matchOn) == "1") {
          const auto utc = [] {
            char b[32];
            const std::time_t t = std::time(nullptr);
            std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&t));
            return std::string(b);
          };
          std::cout << "     queue " << (r ? text(*r, "queue") : "") << ", socket open " << utc() << '\n';
          // A queue frame arrives as {"push": {"type": "net", "conn", "event": "message", "data": "<frame>"}}.
          const auto frame = [conn](const Value& v, const std::string& want) -> std::optional<Value> {
            const auto* p = v.get("push");
            if (!p || text(*p, "type") != "net" || !p->integer("conn", conn, conn) || text(*p, "event") != "message") return std::nullopt;
            auto f = yglink::json::parse(text(*p, "data"));
            if (!f) return std::nullopt;
            const std::string kind = text(*f, "t").empty() ? text(*f, "type") : text(*f, "t");
            if (kind != want) return std::nullopt;
            return std::optional<Value>(*f);
          };
          const auto closed = [conn](const Value& v) {
            const auto* p = v.get("push");
            return p && text(*p, "type") == "net" && p->integer("conn", conn, conn) && text(*p, "event") == "close";
          };
          const auto heardProposal = heardOne(loop, 150, [&](const Value& v) { return frame(v, "proposal") || closed(v); });
          const auto proposal = heardProposal ? frame(*heardProposal, "proposal") : std::nullopt;
          const std::string id = proposal ? text(*proposal, "id") : "";
          std::cout << "     proposal " << (id.empty() ? "none" : id) << ' ' << utc() << '\n';
          check("a proposal arrives", !id.empty());
          if (!id.empty()) {
            const std::string accept = "yg " + Object().num("id", 5).str("type", "netSend").num("conn", conn)
                .str("data", Object().str("type", "accept").str("proposal", id).text()).text() + "\n";
            host->write(host->ctx, accept.c_str(), accept.size());
            const auto sent = heardOne(loop, 10, [](const Value& v) { return v.integer("re", 5, 5).has_value(); });
            std::cout << "     accept sent " << (sent && sent->flag("ok") == true ? "ok" : "refused") << ' ' << utc() << '\n';
            check("accept is sent", sent && sent->flag("ok") == true);
            const auto heardGo = heardOne(loop, 30, [&](const Value& v) { return frame(v, "go") || closed(v); });
            const auto go = heardGo ? frame(*heardGo, "go") : std::nullopt;
            if (go)
              std::cout << "     go room " << text(*go, "room") << " slot " << go->integer("slot", 0, 64).value_or(-1) << " proposal "
                        << text(*go, "proposal") << " ticket " << (text(*go, "ticket").empty() ? "absent" : "present") << ' ' << utc() << '\n';
            else std::cout << "     go none " << utc() << '\n';
            check("the go arrives for that proposal", go && text(*go, "proposal") == id && !text(*go, "room").empty());
          }
        }
        if (conn) {
          const std::string close = "yg " + Object().num("id", 4).str("type", "netClose").num("conn", conn).num("code", 1000).str("reason", "smoke").text() + "\n";
          host->write(host->ctx, close.c_str(), close.size());
          heardOne(loop, 5, [](const Value& v) { return v.integer("re", 4, 4).has_value(); });
        }
      }
      for (auto& c : seed) c = 0;
    }
    if (running) host->close(host->ctx);
  }
  std::filesystem::remove_all(state);
  std::cout << (failures ? "FAILED\n" : "passed\n");
  return failures != 0;
}
