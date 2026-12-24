#include "together.hpp"

#include <algorithm>
#include <map>

namespace ygonline {
namespace {
using V = json::Value;
using T = V::Type;
constexpr int64_t RENEW_MS = 55 * 60 * 1000;
constexpr int64_t FIRST_MS = 1500, ANSWER_MS = 4000, BAR_MS = 60000;
constexpr size_t LINE_BYTES = 200 * 1024;
// Only what works here: open, watch, start and share need the app or its page, and answer `unsupported`.
const char* OPS = R"(["hello","ready","here","away","leave","search","host","say","sit","place","rotation"])";
const char* KINDS = R"(["party","lobby","match","stopped","chat"])";
const Answer UNSUPPORTED = Answer::bad("unsupported", "together: unsupported op");
const Answer SIGNED_OUT = Answer::bad("signedOut", "Sign in to YouGame to play online.");
const Answer NETWORK = Answer::bad("network", "Couldn't reach YouGame. Check your connection.");

V parse(const std::string& text) { return json::parseLoose(text).value_or(V{}); }
std::string str(const V& v, const char* key) { return v.str(key).value_or(""); }
bool listed(const std::string& list, const std::string& value) {
  return !value.empty() && value.find('|') == std::string::npos && list.find("|" + value + "|") != std::string::npos;
}
bool kind(const std::string& k) { return listed("|party|lobby|match|share|stopped|chat|", k); }
bool mode(const std::string& s) {
  return !s.empty() && s.size() <= 32 && s.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") == std::string::npos;
}
// Lengths in this protocol are JavaScript's UTF-16 units, not UTF-8 bytes.
size_t units(const std::string& s) {
  size_t n = 0;
  for (unsigned char c : s) if ((c & 0xc0) != 0x80) n += c >= 0xf0 ? 2 : 1;
  return n;
}
std::string name(const std::string& s) {
  size_t at = 0, n = 0;
  while (at < s.size() && n < 32) {
    const auto c = static_cast<unsigned char>(s[at]);
    const size_t bytes = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    if (bytes == 4 && n == 31) return s.substr(0, at) + "\xef\xbf\xbd";
    at += bytes;
    n += bytes == 4 ? 2 : 1;
  }
  return s.substr(0, at);
}
bool member(const V& m) { const auto s = m.str("member"); return s && !s->empty() && units(*s) <= 64; }
bool spoken(const std::string& s) {
  // String.trim's whitespace, including the non-ASCII spaces.
  for (size_t i = 0; i < s.size();) {
    uint32_t c = static_cast<unsigned char>(s[i++]);
    int left = c < 0x80 ? 0 : c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
    c &= left ? (1u << (6 - left)) - 1 : 127;
    while (left-- && i < s.size()) c = c << 6 | (static_cast<unsigned char>(s[i++]) & 63);
    if (!(c == 32 || (c >= 9 && c <= 13) || c == 0xa0 || c == 0x1680 ||
          (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000 || c == 0xfeff)) return true;
  }
  return false;
}
std::string encode(const std::string& text) {
  static const char hex[] = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : text) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || listed("|-|_|.|~|", std::string(1, char(c)))) out += char(c);
    else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
  }
  return out;
}
Answer invalid(const std::string& field) {
  static const std::map<std::string, std::string> errors = {
    {"v", "bad version"}, {"fields", "unknown field"}, {"level", "bad level"}, {"kinds", "bad kinds"},
    {"on", "bad ready"}, {"mode", "bad mode"}, {"queue", "bad queue"}, {"matched", "bad search id"},
    {"member", "bad member"}, {"to", "bad to"}, {"seat", "bad seat"}, {"value", "bad value"}, {"body", "body too large or not text"}
  };
  auto a = Answer::bad("bad_request", "together: " + errors.at(field));
  a.field = field;
  return a;
}
// Mirror together-protocol.ts / local-channel.ts, before any socket or site request.
std::string check(const V& m) {
  static const std::map<std::string, std::string> fields = {
    {"hello", "|level|kinds|"}, {"ready", "|on|"}, {"here", ""}, {"away", ""}, {"start", ""}, {"leave", ""},
    {"open", "|mode|queue|"}, {"share", "|body|"}, {"search", "|queue|mode|matched|"}, {"host", "|member|"},
    {"watch", ""}, {"say", "|to|body|"}, {"sit", "|on|"}, {"place", "|member|to|seat|"}, {"rotation", "|value|"}
  };
  const auto op = str(m, "op");
  const auto it = fields.find(op);
  if (it == fields.end()) return "unsupported";
  if (!m.integer("v", 1, 1000)) return "v";
  for (const auto& f : m.object)
    if (!listed("|id|type|op|v|", f.first) && !listed(it->second, f.first)) return "fields";
  if (op == "hello") {
    if (!m.integer("level", 1, 2)) return "level";
    const auto* k = m.get("kinds");
    if (!k || k->type != T::Array || k->array.size() > 16) return "kinds";
    for (const auto& v : k->array)
      if (v.type != T::String || (!kind(v.string) && !(*m.num("v") > 1 && mode(v.string)))) return "kinds";
  } else if (op == "ready" || op == "sit") {
    if (m.get("on") && !m.flag("on")) return "on";
  } else if (op == "open") {
    if (!mode(str(m, "mode"))) return "mode";
    if (m.get("queue") && !listed("|friends|casual|ranked|", str(m, "queue"))) return "queue";
  } else if (op == "share") {
    if (!m.str("body") || json::quote(str(m, "body")).size() > 4096) return "body";
  } else if (op == "search") {
    if (m.get("matched")) {
      if (m.get("queue") || m.get("mode")) return "fields";
      const auto s = str(m, "matched");
      if (s.size() < 12 || s.size() > 32 || s.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") != std::string::npos) return "matched";
    } else {
      const auto* q = m.get("queue");
      if (!q || (q->type != T::Null && !listed("|casual|ranked|", str(m, "queue")))) return "queue";
      if (m.get("mode") && !mode(str(m, "mode"))) return "mode";
    }
  } else if (op == "host" || op == "place") {
    if (!member(m)) return "member";
    if (op == "place") {
      if (!listed("|seat|line|watching|", str(m, "to"))) return "to";
      if (m.get("seat") && (str(m, "to") != "seat" || !m.integer("seat", 0, 199))) return "seat";
    }
  } else if (op == "rotation") {
    if (!listed("|winner-stays|everyone|host-picks|game|", str(m, "value"))) return "value";
  } else if (op == "say") {
    if (!listed("|party|game|", str(m, "to"))) return "to";
    if (!m.str("body") || units(str(m, "body")) > 2000 || !spoken(str(m, "body"))) return "body";
  }
  return "";
}
Answer refusal(const HttpReply& r) {
  if (!r.status) return NETWORK;
  const auto v = parse(r.body);
  auto code = str(v, "code");
  if (code == "off") return UNSUPPORTED;
  if (code.empty()) code = r.status == 401 ? "sign_in" : r.status == 403 || r.status == 400 ? "not_allowed" : r.status == 429 ? "slow_down" : "network";
  const auto error = str(v, "error");
  return Answer::bad(code, error.empty() ? "Something went wrong. Try again." : error);
}
}  // namespace

struct Together::State : std::enable_shared_from_this<State> {
  struct Pending { Answered done; uint64_t timer; };
  struct Conn {
    int slot;
    std::string id;
    std::unique_ptr<Ws> ws;
    bool open = false, first = false, retired = false;
    uint64_t firstTimer = 0, renewal = 0;
    std::map<int64_t, Pending> pending;
  };
  struct Slot {
    std::string id, barred, last;
    V data;
    std::shared_ptr<Conn> current, next;
    bool renew = false;
    int refused = 0;  // connections in a row that never brought a snapshot
    int64_t barredUntil = 0;
  } slots[2];
  Loop& loop;
  Platform& platform;
  std::string site, slug, presence = "here", match, chatAfter;
  std::function<void(bool, Answered)> token;
  std::function<void(const std::string&)> push;
  std::vector<std::string> kinds, held, seen;
  std::vector<std::pair<int, Answered>> hellos;
  std::vector<Answered> passes, nextPasses;
  std::map<int64_t, Answered> asked;  // everything the game still waits for: a sign-out answers it
  std::vector<std::pair<V, Answered>> sitting;  // for the lobby's first snapshot
  int64_t revs[2] = {0, 0};  // one rising count over every party or lobby: a game only ever hears a higher rev
  bool active = false, listening = false, denied = false, partyless = false, fetching = false, again = false, enterNext = false;
  bool chatReading = false, chatAgain = false;
  int delay = 1000;
  int64_t epoch = 0, nextId = 0, activity = 0, chatEpoch = 0;
  uint64_t poll = 0, retry = 0, first = 0, chatTimer = 0;
  Answer denial = UNSUPPORTED;

  State(Loop& l, Platform& p, std::string s, std::function<void(bool, Answered)> t, std::function<void(const std::string&)> out)
      : loop(l), platform(p), site(std::move(s)), token(std::move(t)), push(std::move(out)) {}
  bool wants(const std::string& k) const {
    return listening && (k == "stopped" || std::find(kinds.begin(), kinds.end(), k) != kinds.end());
  }
  uint64_t later(int64_t ms, std::function<void(State&)> task) {
    return loop.after(ms, [weak = weak_from_this(), run = epoch, task] {
      if (auto s = weak.lock(); s && s->active && s->epoch == run) task(*s);
    });
  }
  void emit(const std::string& object) {
    const auto k = str(parse(object), "kind");
    if (!wants(k)) return;
    if (!hellos.empty()) { if (held.size() < 64) held.push_back(object); }
    else push(object);
  }
  bool barred(const Slot& s, const std::string& id) const { return s.barred == id && loop.now() < s.barredUntil; }
  // A sit waits until the lobby it just entered has answered, or couldn't be reached.
  void seated() {
    if (sitting.empty() || (slots[1].next && !slots[1].current)) return;
    auto waits = std::move(sitting);
    sitting.clear();
    for (auto& [m, done] : waits) {
      if (!slots[1].current && !slots[1].id.empty()) done(NETWORK);
      else socket(1, m, done);
    }
  }
  void stopped(const std::string& object) {
    if (!listening) return;
    listening = false;
    finishHello(true);  // a stop that races hello still follows its answer
    push(object);
    loop.cancel(poll); loop.cancel(chatTimer);
    poll = chatTimer = 0;
    ++chatEpoch;
    chatReading = chatAgain = false;
    chatAfter.clear(); seen.clear();
  }
  void drop(const std::shared_ptr<Conn>& c, bool answer = true) {
    if (!c || c->retired) return;
    c->retired = true;
    loop.cancel(c->firstTimer);
    loop.cancel(c->renewal);
    auto waiting = std::move(c->pending);
    c->pending.clear();
    if (c->ws) c->ws->close(1000, "");
    for (auto& [id, p] : waiting) { (void)id; loop.cancel(p.timer); if (answer) p.done(NETWORK); }
  }
  void end(const char* reason) {
    const bool tell = listening && reason;
    active = listening = false;
    ++epoch;
    ++chatEpoch;
    loop.cancel(poll); loop.cancel(retry); loop.cancel(first); loop.cancel(chatTimer);
    poll = retry = first = chatTimer = 0;
    hellos.clear(); passes.clear(); nextPasses.clear(); sitting.clear(); held.clear(); kinds.clear(); seen.clear();
    fetching = again = enterNext = chatReading = chatAgain = denied = partyless = false;
    delay = 1000;
    presence = "here";
    match.clear(); chatAfter.clear();
    for (auto& s : slots) { auto a = s.current, b = s.next; s = {}; drop(a, false); drop(b, false); }
    auto waits = std::move(asked);
    asked.clear();
    if (reason) for (auto& [id, done] : waits) { (void)id; done(SIGNED_OUT); }
    if (tell) push(Object().str("type", "together").num("v", 1).str("kind", "stopped")
                        .raw("data", Object().str("reason", reason).text()).text());
  }
  // This wraps only the allowed site requests. The bearer and pass URLs are never logged or kept.
  void web(const std::string& method, const std::string& path, const std::string& body, std::function<void(HttpReply)> done, bool fresh = false) {
    const auto weak = weak_from_this();
    const auto run = epoch;
    token(fresh, [weak, run, method, path, body, done, fresh](Answer a) {
      const auto s = weak.lock();
      if (!s || !s->active || s->epoch != run) return;
      if (!a.ok) return done({a.code == "signedOut" || a.code == "notAvailable" ? 401 : 0, "", 0});
      HttpRequest r;
      r.method = method; r.url = s->site + path; r.body = body; r.bearer = std::move(a.result);
      if (!body.empty()) r.type = "application/json";
      s->platform.http(std::move(r), [weak, run, method, path, body, done, fresh](HttpReply reply) {
        const auto s = weak.lock();
        if (!s || !s->active || s->epoch != run) return;
        if (reply.status == 401 && !fresh) return s->web(method, path, body, done, true);  // an expired bearer, once
        done(std::move(reply));
      });
    });
  }
  void backoff() {
    if (retry || !active || denied || partyless) return;
    const auto bytes = platform.random(1);
    const unsigned jitter = bytes.empty() ? 128 : static_cast<unsigned char>(bytes[0]);
    const auto wait = std::min(30000, delay * (750 + int(jitter) * 500 / 255) / 1000);
    delay = std::min(30000, delay * 2);
    retry = later(wait, [](State& s) { s.retry = 0; s.ask(); });
  }
  void discover() {
    loop.cancel(poll);
    poll = 0;
    if (!listening) return;
    // No account-level socket tells a game's sign-in about a party created later in the browser.
    // Re-read the pass while it listens: 30 s, slowing to 5 min after 10 min without activity.
    poll = later(loop.now() - activity >= 600000 ? 300000 : 30000, [](State& s) {
      s.poll = 0;
      if (!s.retry) s.ask();
      s.discover();
    });
  }
  void touch() {
    const bool idle = loop.now() - activity >= 600000;
    activity = loop.now();
    if (idle && listening) discover();
  }
  void ask(bool enter = false, Answered done = {}) {
    if (!active || denied || partyless) {
      if (done) passes.push_back(std::move(done));
      auto waits = std::move(passes);
      passes.clear();
      for (auto& one : waits) one(denial);
      return;
    }
    if (fetching) {
      again = true; enterNext = enterNext || enter;
      if (done) nextPasses.push_back(std::move(done));
      return;
    }
    if (done) passes.push_back(std::move(done));
    fetching = true;
    Object body;
    body.str("slug", slug);
    if (enter) body.flag("enter", true);
    web("POST", "/api/parties/game-pass", body.text(), [weak = weak_from_this(), enter](HttpReply r) {
      auto s = weak.lock();
      if (!s) return;
      s->fetching = false;
      const V v = parse(r.body);
      const bool ok = r.status == 200 && v.flag("ok").value_or(false);
      Answer a = ok ? Answer::good("{}") : refusal(r);
      if (ok && enter) {
        const auto missed = str(v, "missed");
        if (missed == "full") a = Answer::bad("lobby_full", "That lobby is full.");
        else if (missed == "gone") a = Answer::bad("gone", "That lobby has closed.");
        else if (!missed.empty()) a = Answer::bad("unavailable", "Couldn't reach YouGame. Try again.");
        else s->slots[1].barred.clear();  // the player explicitly joined again
      }
      // A sign-in approved before the consent named parties: no party here, and the rest (game chat) goes on.
      const bool live = !s->slots[0].id.empty() || !s->slots[1].id.empty();
      if (r.status == 403 && !live) { s->partyless = true; s->denial = a; }
      else if (r.status == 401 || r.status == 403) {
        s->finishHello(true, a);
        auto waits = std::move(s->passes);
        auto next = std::move(s->nextPasses);
        for (auto& done : waits) done(a);
        for (auto& done : next) done(a);
        s->end("account");
        s->denied = true;
        s->denial = a;
        return;
      }
      if (ok) {
        s->apply(0, v.get("party"));
        s->apply(1, v.get("lobby"));
        s->seated();
        s->finishHello(false);
      } else if (s->partyless) {
        s->finishHello(true);
      } else {
        s->finishHello(true, a);
        s->backoff();
      }
      auto waits = std::move(s->passes);
      s->passes.clear();
      for (auto& done : waits) done(a);
      if (s->again) {
        const bool entering = s->enterNext;
        s->again = s->enterNext = false;
        s->passes.swap(s->nextPasses);
        s->ask(entering);
      }
    });
  }
  void apply(int n, const V* pass) {
    auto& s = slots[n];
    const std::string id = pass ? str(*pass, "id") : "";
    if (s.id != id) {
      const bool ended = n == 0 && !s.id.empty() && id.empty();
      auto a = s.current, b = s.next;
      s = {};
      s.id = id;
      drop(a); drop(b);
      if (ended) stopped(R"({"type":"together","v":1,"kind":"stopped","data":{"reason":"ended"}})");
      if (n == 1) match.clear();
    }
    if (id.empty()) return;
    if (barred(s, id) || s.next || (s.current && !s.renew)) return;
    const auto url = str(*pass, "url");
    const std::string origin = site == "https://staging.yougame.co" ? "wss://rooms-staging.yougame.co/" : "wss://rooms.yougame.co/";
    if (url.rfind(origin, 0) != 0 || url.find_first_of("\r\n\t\\#") != std::string::npos || url.find('\0') != std::string::npos) {
      backoff(); return;
    }
    connect(n, id, url);
  }
  void connect(int n, const std::string& id, const std::string& url) {
    auto c = std::make_shared<Conn>();
    c->slot = n; c->id = id;
    slots[n].next = c;
    const auto weak = weak_from_this();
    const std::weak_ptr<Conn> conn = c;
    // Even a platform that answers inline cannot run a handler before connect returned its Ws.
    auto dispatch = [weak, conn, run = epoch, l = &loop](std::function<void(State&, std::shared_ptr<Conn>)> fn) {
      l->post([weak, conn, run, fn] {
        auto s = weak.lock(); auto c = conn.lock();
        if (s && c && s->active && s->epoch == run && !c->retired) fn(*s, c);
      });
    };
    WsHandlers on;
    on.open = [dispatch] { dispatch([](State&, auto c) { c->open = true; }); };
    on.message = [dispatch](std::string text) { dispatch([text](State& s, auto c) { s.inbound(c, text); }); };
    on.close = [dispatch](int code, std::string, bool) { dispatch([code](State& s, auto c) { s.closed(c, code); }); };
    c->firstTimer = later(10000, [conn](State& s) { if (auto c = conn.lock(); c && !c->retired && !c->first) s.closed(c, 1006); });
    try { c->ws = platform.connect(url, LINE_BYTES, std::move(on)); } catch (...) {}
    if (!c->ws) closed(c, 1006);
  }
  bool send(std::shared_ptr<Conn> c, const V& m, Answered done = {}) {
    if (!c || !c->open || c->retired || !c->ws) { if (done) done(NETWORK); return false; }
    const auto id = ++nextId;
    Object o;
    o.num("id", id).str("type", "together").num("v", 1);
    for (const auto& f : m.object) if (!listed("|id|type|v|", f.first)) o.raw(f.first, dump(f.second));
    if (done) {
      const std::weak_ptr<Conn> conn = c;
      auto timer = later(ANSWER_MS, [conn, id](State&) {
        if (auto c = conn.lock()) {
          const auto it = c->pending.find(id);
          if (it == c->pending.end()) return;
          auto done = std::move(it->second.done); c->pending.erase(it); done(NETWORK);
        }
      });
      c->pending.emplace(id, Pending{done, timer});
    }
    bool sent = false;
    try { sent = c->ws->send(o.text()); } catch (...) {}
    if (!sent) {
      const auto it = c->pending.find(id);
      if (it != c->pending.end()) { loop.cancel(it->second.timer); c->pending.erase(it); }
      if (done) done(NETWORK);
      // The server may be closing it: its own code says whether the membership ended.
      later(2000, [conn = std::weak_ptr<Conn>(c)](State& s) { if (auto c = conn.lock()) s.closed(c, 1006); });
    }
    return sent;
  }
  void inbound(const std::shared_ptr<Conn>& c, const std::string& text) {
    const auto v = parse(text);
    if (const auto id = v.integer("id", 1, 9007199254740991LL)) {
      const auto it = c->pending.find(*id);
      if (it == c->pending.end()) return;
      auto a = v.flag("ok").value_or(false) ? Answer::good(v.get("result") ? dump(*v.get("result")) : "{}")
                                            : Answer::bad(str(v, "code"), str(v, "error"));
      a.field = str(v, "field");
      loop.cancel(it->second.timer);
      auto done = std::move(it->second.done); c->pending.erase(it); done(a);
      return;
    }
    const auto* p = v.get("push");
    if (!p || str(*p, "type") != "together" || !p->integer("v", 1, 1000)) return;
    const auto k = str(*p, "kind");
    const auto* data = p->get("data");
    if (!kind(k) || !data || (data->type != T::Object && data->type != T::Null)) return;
    if ((k == "party" || k == "lobby") && (k == "party" ? 0 : 1) == c->slot) {
      if (!p->integer("rev", 0, 9007199254740991LL)) return;
      if (!c->first) {
        c->first = true;
        loop.cancel(c->firstTimer);
        // Transfer presence BEFORE retiring the old game socket. Rooms then keeps Ready in this game.
        if (!send(c, parse(Object().str("op", presence).text()))) return;
        auto& slot = slots[c->slot];
        auto old = slot.current;
        slot.current = c; slot.next.reset(); slot.renew = false; slot.refused = 0;
        drop(old);
        delay = 1000;
        c->renewal = later(RENEW_MS, [conn = std::weak_ptr<Conn>(c)](State& s) {
          if (auto c = conn.lock(); c && !c->retired) { s.slots[c->slot].renew = true; s.ask(); }
        });
        // Party history is not on GAME_ROUTES and game-pass carries no chat history. Game history is.
        if (wants("chat")) readChat();
      }
      auto& slot = slots[c->slot];
      if (slot.current != c) return;
      const auto body = dump(*data);
      const bool changed = body != slot.last;
      slot.data = *data;
      slot.last = body;
      finishHello(false);
      if (changed) {
        touch();
        emit(Object().str("type", "together").raw("v", dump(*p->get("v"))).str("kind", k).num("rev", ++revs[c->slot])
                 .raw("data", body).text());
      }
      if (c->slot == 1) seated();
      if (c->slot == 0) {
        const auto* dest = data->get("destination");
        const auto lobby = dest && str(*dest, "kind") == "lobby" ? str(*dest, "id") : "";
        if (lobby != slots[1].id && (lobby.empty() || !barred(slots[1], lobby))) ask();
      }
    } else if (k == "stopped") {
      // Rooms sends stopped before closing an ended membership; the close performs the one fresh read.
      // A lobby's end shows in the party's destination, as on a page.
      if (c->slot == 0) stopped(dump(*p));
    } else if (c->first && k == "match") {
      const auto key = Object().str("match", str(*data, "match")).str("state", str(*data, "state")).str("reason", str(*data, "reason")).text();
      if (key != match) { match = key; touch(); emit(dump(*p)); }
    } else if (c->first && k == "chat") chatLine(*data, false);
    else if (c->first) emit(dump(*p));
  }
  void closed(std::shared_ptr<Conn> c, int code) {
    auto& slot = slots[c->slot];
    if (c->retired || (slot.current != c && slot.next != c)) return;
    if (code >= 4000 && code <= 4002) {
      auto a = slot.current, b = slot.next;
      slot.current.reset(); slot.next.reset(); slot.data = {}; slot.last.clear(); slot.renew = false;
      slot.barred = c->id; slot.barredUntil = loop.now() + BAR_MS;  // joining again later works
      drop(a); drop(b);
      if (c->slot == 0) stopped(R"({"type":"together","v":1,"kind":"stopped","data":{"reason":"ended"}})");
      ask();  // learn where the player is now, without reconnecting the ended membership
    } else {
      if (slot.current == c) slot.current.reset();
      if (slot.next == c) slot.next.reset();
      drop(c);
      if (code == 4003) ask();
      // Rooms refuses a lobby the party is headed to but the player isn't in: after a few tries only discover() asks.
      else if (c->slot == 0 || c->first || ++slot.refused < 3) backoff();
    }
    finishHello(false);
    if (c->slot == 1) seated();
  }
  void finishHello(bool force, const Answer& failure = Answer::good("{}")) {
    if (hellos.empty()) return;
    if (!force && (fetching || slots[0].next || slots[1].next)) return;
    loop.cancel(first); first = 0;
    auto waits = std::move(hellos);
    hellos.clear();
    for (auto& [level, done] : waits) {
      Object out;
      out.num("v", 1).num("level", level).raw("ops", OPS).raw("kinds", KINDS)
          .raw("party", dump(slots[0].data)).raw("lobby", dump(slots[1].data));
      done(failure.ok ? Answer::good(out.text()) : failure);
    }
    auto events = std::move(held); held.clear();
    for (const auto& e : events) emit(e);
    if (failure.ok && wants("chat")) readChat();
  }
  V chatData(const V& line) {
    Object out;
    for (const char* f : {"id", "to", "from", "name", "body", "at"}) {
      const auto* v = line.get(f);
      if (!v) return {};
      if (std::string(f) == "name") out.str(f, name(str(line, f)));
      else out.raw(f, dump(*v));
    }
    const auto from = str(line, "from"), to = str(line, "to");
    if (to != "party" && to != "game") return {};
    if (to == "game" && (from.size() != 45 || from.rfind("u-", 0) != 0 || from.substr(2).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos)) return {};
    if (from.empty() || !spoken(str(line, "body")) || units(str(line, "body")) > 2000) return {};
    return parse(out.text());
  }
  void chatLine(const V& line, bool quiet) {
    const auto data = chatData(line);
    const auto key = str(data, "to") + ":" + str(data, "id");
    if (data.type != T::Object || std::find(seen.begin(), seen.end(), key) != seen.end()) return;
    seen.push_back(key);
    if (seen.size() > 500) seen.erase(seen.begin());
    if (!quiet) {
      touch();
      emit(Object().str("type", "together").num("v", 1).str("kind", "chat").raw("data", dump(data)).text());
    }
  }
  void readChat() {
    if (!wants("chat")) return;
    if (chatReading) { chatAgain = true; return; }
    loop.cancel(chatTimer); chatTimer = 0;
    chatReading = true;
    const bool quiet = chatAfter.empty();
    web("GET", "/api/games/" + encode(slug) + "/chat" + (quiet ? "" : "?after=" + encode(chatAfter)), "",
        [weak = weak_from_this(), run = chatEpoch, quiet](HttpReply r) {
      auto s = weak.lock();
      if (!s || s->chatEpoch != run || !s->wants("chat")) return;
      s->chatReading = false;
      int64_t wait = std::max(30000, r.retryAfter * 1000);
      if (r.status == 200) {
        const auto v = parse(r.body);
        if (const auto* lines = v.get("messages"); lines && lines->type == T::Array)
          for (const auto& line : lines->array) s->chatLine(line, quiet);
        if (!str(v, "newer").empty()) s->chatAfter = str(v, "newer");
        wait = v.integer("wait", 1, 300).value_or(10) * 1000;
      }
      if (s->chatAgain) { s->chatAgain = false; wait = 0; }
      s->chatTimer = s->later(wait, [](State& s) { s.chatTimer = 0; s.readChat(); });
    });
  }
  void socket(int n, const V& m, Answered done) {
    if (!slots[n].current) return done(partyless ? denial : n == 1 ? Answer::bad("no_lobby", "You’re not in a lobby in this game.") : UNSUPPORTED);
    V canonical = m;
    const auto op = str(m, "op");
    if ((op == "ready" || op == "sit") && !m.get("on")) canonical.object.emplace_back("on", parse("true"));
    if (op == "search" && m.str("queue") && !m.get("mode")) canonical.object.emplace_back("mode", parse("\"default\""));
    send(slots[n].current, canonical, std::move(done));
  }
  void request(const std::string& game, const V& m, Answered done) {
    const auto why = check(m);
    if (!why.empty()) return done(why == "unsupported" ? UNSUPPORTED : invalid(why));
    if (denied) return done(denial);
    const auto op = str(m, "op");
    if (listed("|open|watch|start|share|", op)) return done(UNSUPPORTED);
    slug = game;
    active = true;
    touch();
    const auto mine = ++nextId;
    asked.emplace(mine, std::move(done));
    done = [weak = weak_from_this(), mine](Answer a) {
      const auto s = weak.lock();
      if (!s) return;
      const auto it = s->asked.find(mine);
      if (it == s->asked.end()) return;
      auto answer = std::move(it->second);
      s->asked.erase(it);
      answer(std::move(a));
    };
    if (op == "hello") {
      const bool chatted = wants("chat");
      listening = *m.num("level") == 2;
      kinds.clear();
      for (const auto& k : m.get("kinds")->array) if (kind(k.string)) kinds.push_back(k.string);
      if (chatted && !wants("chat")) {
        ++chatEpoch; loop.cancel(chatTimer); chatTimer = 0;
        chatReading = chatAgain = false; chatAfter.clear(); seen.clear();
      }
      hellos.emplace_back(int(*m.num("level")), std::move(done));
      if (!first) first = later(FIRST_MS, [](State& s) { s.finishHello(true); });
      discover();
      ask();
      return;
    }
    if (op == "say") {
      const bool party = str(m, "to") == "party";
      return web("POST", party ? "/api/parties/chat" : "/api/games/" + encode(slug) + "/chat",
                 Object().str("body", str(m, "body")).text(), [weak = weak_from_this(), done, party](HttpReply r) {
        const auto s = weak.lock();
        if (!s) return;
        if (r.status != 200) return done(refusal(r));
        const auto v = parse(r.body);
        const auto* line = v.get("message");
        const auto data = !party && line ? s->chatData(*line) : V{};
        done(Answer::good(data.type == T::Object ? dump(data) : "{}"));
        if (s->wants("chat")) s->readChat();
      });
    }
    if (op == "here" || op == "away") {
      presence = op;
      int count = int(bool(slots[0].current)) + int(bool(slots[1].current));
      if (!count) return done(UNSUPPORTED);
      auto left = std::make_shared<int>(count);
      auto result = std::make_shared<Answer>(Answer::good("{}"));
      auto one = [left, result, done](Answer a) { if (!a.ok) *result = a; if (--*left == 0) done(*result); };
      for (int n = 0; n < 2; ++n) if (slots[n].current) socket(n, m, one);
      return;
    }
    const int n = listed("|host|sit|place|rotation|", op) ? 1 : op == "leave" && !slots[0].current ? 1 : 0;
    // sit(true) is the player's explicit request to join the party's existing lobby. Discovery and renewal never enter.
    if (op == "sit" && m.flag("on").value_or(true) && !slots[1].current) {
      return ask(true, [weak = weak_from_this(), m, done](Answer a) {
        const auto s = weak.lock();
        if (!s) return;
        if (!a.ok) return done(a);
        s->sitting.emplace_back(m, done);
        s->seated();
      });
    }
    socket(n, m, std::move(done));
  }
};

Together::Together(Loop& loop, Platform& platform, std::string site, std::function<void(bool, Answered)> token,
                   std::function<void(const std::string&)> push)
    : state_(std::make_shared<State>(loop, platform, std::move(site), std::move(token), std::move(push))) {}
Together::~Together() { state_->end(nullptr); }
std::string Together::hello() {
  return Object().num("v", 1).num("level", 2).raw("ops", OPS).raw("kinds", KINDS).text();
}
void Together::request(const std::string& slug, const V& message, Answered done) { state_->request(slug, message, std::move(done)); }
void Together::end(const char* reason) { state_->end(reason); }
}  // namespace ygonline
