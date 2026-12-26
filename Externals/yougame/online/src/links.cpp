#include "links.hpp"

#include <atomic>
#include <cmath>
#include <deque>
#include <iterator>
#include <map>
#include <set>
#include <sstream>

#include "ring.hpp"

namespace ygonline {
namespace {
using V = json::Value;
using T = V::Type;
std::string str(const V &v, const char *key) { return v.str(key).value_or(""); }
bool obj(const V *v) { return v && v->type == T::Object; }
bool arr(const V *v) { return v && v->type == T::Array; }
bool yes(const V &v, const char *key) { return v.flag(key).value_or(false); }
int64_t idOf(const V &v, const char *key) { return v.integer(key, 1, 9007199254740991LL).value_or(0); }
std::u16string units(const std::string &text) {
  std::u16string out;
  for (size_t at = 0; at < text.size();) {
    const auto c = static_cast<unsigned char>(text[at++]);
    uint32_t cp = c;
    int more = 0;
    if (c >= 0xc2 && c <= 0xdf) {
      cp = c & 31;
      more = 1;
    } else if (c >= 0xe0 && c <= 0xef) {
      cp = c & 15;
      more = 2;
    } else if (c >= 0xf0 && c <= 0xf4) {
      cp = c & 7;
      more = 3;
    }
    for (int i = 0; i < more && at < text.size(); ++i)
      cp = cp << 6 | (static_cast<unsigned char>(text[at++]) & 63);
    if (cp < 0x10000)
      out += static_cast<char16_t>(cp);
    else {
      cp -= 0x10000;
      out += static_cast<char16_t>(0xd800 + (cp >> 10));
      out += static_cast<char16_t>(0xdc00 + (cp & 1023));
    }
  }
  return out;
}
bool bounded(const std::string &s, size_t max) {
  return !s.empty() && s.size() <= max * 4 && units(s).size() <= max;
}
void answer(const Answered &done, Answer a) {
  try {
    if (done) done(std::move(a));
  } catch (...) {
  }
}
Answer fail(const std::string &code) { return Answer::bad(code, "Direct links: " + code + "."); }
std::string trim(const std::string &s) {
  const auto first = s.find_first_not_of(" \t\r\n\f\v");
  return first == std::string::npos ? "" : s.substr(first, s.find_last_not_of(" \t\r\n\f\v") - first + 1);
}
bool alphabet(const std::string &s, size_t n) {
  return s.size() == n &&
         s.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") ==
             std::string::npos;
}
std::string base64(const std::string &bytes) {
  static const char chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  uint32_t bits = 0;
  int count = 0;
  for (unsigned char c : bytes) {
    bits = (bits << 8) | c;
    count += 8;
    while (count >= 6) {
      count -= 6;
      out += chars[(bits >> count) & 63];
    }
  }
  if (count) out += chars[(bits << (6 - count)) & 63];
  return out;
}
bool description(const std::string &s) {
  if (!bounded(s, 8192)) return false;
  std::istringstream input(trim(s));
  std::string line;
  int ufrag = 0, pwd = 0;
  while (std::getline(input, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("a=ice-ufrag:", 0) == 0) ++ufrag;
    if (line.rfind("a=ice-pwd:", 0) == 0) ++pwd;
    if (line == "a=ice-options:trickle" || line == "a=end-of-candidates") continue;
    const size_t prefix = line.rfind("a=ice-ufrag:", 0) == 0 ? 12 : line.rfind("a=ice-pwd:", 0) == 0 ? 10 : 0;
    if (!prefix) return false;
    const auto body = line.substr(prefix);
    if (body.size() < 4 || body.size() > 256 ||
        body.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/_-") !=
            std::string::npos)
      return false;
  }
  return ufrag == 1 && pwd == 1;
}
bool digits(const std::string &s, size_t max, uint64_t limit) {
  if (s.empty() || s.size() > max || s.find_first_not_of("0123456789") != std::string::npos) return false;
  uint64_t n = 0;
  for (char c : s)
    n = n * 10 + unsigned(c - '0');
  return n <= limit;
}
bool ipv4(const std::string &text, unsigned (&n)[4]) {
  size_t at = 0;
  for (int i = 0; i < 4; ++i) {
    const size_t dot = text.find('.', at);
    const auto part = text.substr(at, dot == std::string::npos ? dot : dot - at);
    if (!digits(part, 3, 255) || (part.size() > 1 && part[0] == '0')) return false;
    n[i] = 0;
    for (char c : part)
      n[i] = n[i] * 10 + unsigned(c - '0');
    if ((i == 3) != (dot == std::string::npos)) return false;
    at = dot + 1;
  }
  return true;
}
bool private6(std::string text) {
  if (text.find(":::") != std::string::npos || (text.front() == ':' && text.rfind("::", 0) != 0) ||
      (text.back() == ':' && (text.size() < 2 || text.substr(text.size() - 2) != "::")))
    return false;
  const auto compressed = text.find("::");
  if (compressed != std::string::npos && text.find("::", compressed + 2) != std::string::npos) return false;
  const auto tail = text.rfind(':');
  if (text.find('.') != std::string::npos) {
    unsigned n[4];
    if (tail == std::string::npos || !ipv4(text.substr(tail + 1), n)) return false;
    text = text.substr(0, tail + 1) + "0:0";
  }
  if (text.find(':') == std::string::npos) return false;
  int groups = 0;
  size_t at = 0;
  unsigned first = 0;
  while (at < text.size()) {
    const size_t end = text.find(':', at);
    const std::string part = text.substr(at, end == std::string::npos ? end : end - at);
    if (!part.empty()) {
      if (part.size() > 4 || part.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
        return false;
      unsigned n = 0;
      for (char c : part)
        n = n * 16 + unsigned(c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
      if (at == 0) first = n;
      ++groups;
    } else if (compressed == std::string::npos)
      return false;
    if (end == std::string::npos) break;
    at = end + 1;
  }
  if (compressed == std::string::npos ? groups != 8 || text.back() == ':' : groups >= 8) return false;
  return (first & 0xfe00) == 0xfc00 || (first & 0xffc0) == 0xfe80;
}
bool private4(const unsigned (&n)[4]) {
  return n[0] == 10 || (n[0] == 172 && n[1] >= 16 && n[1] <= 31) || (n[0] == 192 && n[1] == 168) ||
         (n[0] == 100 && n[1] >= 64 && n[1] <= 127);
}
std::vector<std::string> fields(std::string c) {
  if (c.rfind("a=", 0) == 0) c.erase(0, 2);
  std::istringstream input(c);
  std::vector<std::string> out;
  std::string word;
  while (input >> word)
    out.push_back(word);
  return out;
}
bool candidate(const V &value, bool relayOnly, bool lan = false) {
  if (value.type != T::String || !bounded(value.string, 1024) ||
      value.string.find_first_of(std::string("\r\n\0", 3)) != std::string::npos)
    return false;
  const auto f = fields(value.string);
  if (f.size() < 8) return false;
  auto transport = f[2];
  for (auto &c : transport)
    if (c >= 'A' && c <= 'Z') c = char(c + ('a' - 'A'));
  if (f.size() < 8 || f[0].rfind("candidate:", 0) != 0 || f[0].size() == 10 ||
      f[0].substr(10).find_first_not_of(
          "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/_-") != std::string::npos ||
      f[1] != "1" || transport != "udp" || !digits(f[3], 10, 0xffffffff) || !digits(f[5], 5, 65535) ||
      f[6] != "typ")
    return false;
  unsigned port = 0;
  for (char c : f[5])
    port = port * 10 + unsigned(c - '0');
  if (port < 1024) return false;
  unsigned n[4];
  bool priv = false;
  if (ipv4(f[4], n)) {
    if (!n[0] || n[0] == 127 || n[0] >= 224 || (n[0] == 169 && n[1] == 254) || n[3] == 255) return false;
    priv = private4(n);
  } else {
    if (!private6(f[4])) return false;
    priv = true;
  }
  return (!priv || (lan && !relayOnly)) && (f[7] == "host" || f[7] == "srflx" || f[7] == "relay") &&
         (!relayOnly || f[7] == "relay");
}
// An address inside a home network, for a candidate that candidate() already accepted.
bool privateCandidate(const std::string &text) {
  const auto f = fields(text);
  unsigned n[4];
  return f.size() > 4 && (ipv4(f[4], n) ? private4(n) : private6(f[4]));
}
bool candidates(const V *v) {
  if (!arr(v) || v->array.size() > 8) return false;
  for (const auto &c : v->array)
    if (!candidate(c, false, true)) return false;
  return true;
}
// "ip:port type" for each candidate, for logs: addresses and kinds (host, srflx, relay) only.
std::string endpoints(const std::vector<std::string> &candidates) {
  std::string out;
  for (const auto &c : candidates) {
    const auto f = fields(c);
    if (f.size() < 8) continue;
    out += (out.empty() ? "" : ", ") + (f[4].find(':') != std::string::npos ? "[" + f[4] + "]" : f[4]) + ":" +
           f[5] + " " + f[7];
  }
  return out.empty() ? "none" : out;
}
std::string list(const std::vector<std::string> &strings) {
  std::string out = "[";
  for (const auto &s : strings)
    out += (out.size() > 1 ? "," : "") + json::quote(s);
  return out + "]";
}
std::vector<std::string> usable(const V &v, bool relayOnly, bool strip, bool lan) {
  std::vector<std::string> out;
  for (const auto &c : v.array)
    if (candidate(c, relayOnly, lan)) {
      if (!strip) {
        out.push_back(c.string);
        continue;
      }
      const auto f = fields(c.string);
      std::string text;
      for (size_t i = 0; i < 8; ++i)
        text += (i ? " " : "") + f[i];
      out.push_back(std::move(text));
    }
  return out;
}
} // namespace

struct Links::Impl : std::enable_shared_from_this<Links::Impl> {
  struct Room : DirectRoom {
    std::string identity, match;
    bool active = false;
    std::map<std::string, std::string> seats, history;
    std::map<std::string, std::optional<std::string>> accounts;
    // Players the server says share this one's public address.
    std::set<std::string> present, dropped, lanMarks;
  };
  struct Seat {
    std::string seat;
    std::optional<std::string> account;
  };
  struct Link {
    int64_t id = 0;
    std::shared_ptr<Room> room;
    std::string peer, generation, match, pub, handshakeState, candidateState, path;
    std::map<std::string, Seat> roster;
    std::optional<V> remote, local;
    unsigned preparing = 0, handshakes = 0, received = 0;
    bool relayOnly = false, lanAllowed = false, up = false, allocated = false;
    std::optional<int64_t> turnAt, grace;
    int turnSaid = 0; // the last TURN allocation answer logged (0: none yet)
    std::string traffic; // the helper's latest counters, as words and numbers (never an address)
    int stats = 0;       // stats events seen while up (one every 2 s)
    int64_t openedAt = 0, deadline = 0;
    uint64_t timer = 0, graceTimer = 0;
    std::deque<int64_t> outgoing, incoming;
    std::set<std::string> sent;
    // The other side's candidates this link tried, for the up and close pushes' endpoints.
    std::vector<std::string> theirs;
  };
  static std::vector<std::string> own(const Link &l) {
    std::vector<std::string> out;
    if (const V *all = l.local ? l.local->get("candidates") : nullptr)
      for (const auto &c : all->array) out.push_back(c.string);
    return out;
  }
  // Only what a link reads, however much else the other player sent.
  static V offerOf(const V &d) {
    V out;
    out.type = V::Type::Object;
    for (const char *key : {"g", "pub", "desc", "relay", "t"})
      if (const V *v = d.get(key)) out.object.emplace_back(key, *v);
    return out;
  }
  struct Early {
    V offer;
    int64_t until;
    int64_t conn;
  };
  // Home-network addresses given to and taken from one player, however many links they open.
  struct Counts {
    std::set<std::string> sent;
    unsigned received = 0;
  };
  struct Pending {
    uint64_t timer;
    std::function<void(const V &)> done;
  };
  Loop &loop;
  Platform &platform;
  Send send;
  std::function<void(const std::string &)> push;
  std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
  std::map<int64_t, std::shared_ptr<Room>> rooms;
  std::map<int64_t, std::shared_ptr<Link>> links;
  std::map<std::string, Early> early;
  std::map<std::string, Counts> privateCounts;
  std::map<int64_t, Pending> pending;
  std::vector<Answered> attaching;
  Handles game;
  std::string attachment;
  bool helper = false, disabled = false, stopped = false, relayOnly = false;
  unsigned starts = 0, epoch = 0;
  int64_t next = 1, commandId = 1, opensAt;
  double opens = 4;

  Impl(Loop &l, Platform &p, Send s, std::function<void(const std::string &)> out)
      : loop(l), platform(p), send(std::move(s)), push(std::move(out)), opensAt(l.now()) {}
  void emit(const std::string &text) {
    try {
      push(text);
    } catch (...) {
    }
  }
  uint64_t later(int64_t ms, std::function<void()> fn) {
    auto life = alive;
    return loop.after(ms, [life, fn = std::move(fn)] {
      if (*life) {
        try {
          fn();
        } catch (...) {
        }
      }
    });
  }
  void write(const std::string &text) {
    if (helper) platform.links(text);
  }
  void call(Object command, std::function<void(const V &)> done) {
    const int64_t id = commandId++;
    auto weak = weak_from_this();
    const auto timer = later(8000, [weak, id] {
      if (auto self = weak.lock()) {
        const auto it = self->pending.find(id);
        if (it == self->pending.end()) return;
        auto done = std::move(it->second.done);
        self->pending.erase(it);
        done(V{});
      }
    });
    pending.emplace(id, Pending{timer, std::move(done)});
    write(command.num("id", id).text());
  }
  bool live(const std::shared_ptr<Link> &l) const { return !stopped && links.count(l->id) != 0; }
  std::vector<std::shared_ptr<Link>> snapshot() const {
    std::vector<std::shared_ptr<Link>> out;
    for (const auto &item : links)
      out.push_back(item.second);
    return out;
  }
  // One NOTICE line about a link for the game's log (Platform::log): path names and codes, never an address.
  void say(const std::shared_ptr<Link> &l, const std::string &what) {
    try {
      platform.log("direct link " + std::to_string(l->id) + ": " + what);
    } catch (...) {
    }
  }
  void finish(const std::shared_ptr<Link> &l, const std::string &code, bool notify = true) {
    if (!links.erase(l->id)) return;
    if (code != "closed") say(l, "ended (" + code + ")");
    if (!l->traffic.empty()) say(l, "traffic at the end: " + l->traffic);
    loop.cancel(l->timer);
    loop.cancel(l->graceTimer);
    try {
      write(Object().str("op", "close").num("link", l->id).text());
    } catch (...) {
    }
    if (notify && !l->grace) {
      size_t n = 0;
      for (auto t : l->outgoing)
        if (loop.now() - t < 1000) ++n;
      if (n < 10) {
        try {
          send(l->room->conn, l->peer,
               Object()
                   .str("kind", "yg.direct")
                   .num("v", 1)
                   .str("op", "bye")
                   .str("g", l->generation)
                   .str("why", code == "closed" ? "closed" : "timeout")
                   .text());
        } catch (...) {
        }
      }
    }
    emit(Object()
             .str("type", "direct")
             .num("link", l->id)
             .str("event", "close")
             .str("code", code)
             .str("endpoints", endpoints(l->theirs))
             .str("own", endpoints(own(*l)))
             .str("message", "Direct link closed: " + code + ".")
             .text());
  }
  Counts &privateBudget(const Link &l) {
    const auto &r = *l.room;
    return privateCounts["[" + json::quote(r.code) + "," + json::quote(r.game) + "," + json::quote(r.me) +
                         "," + (r.account ? json::quote(*r.account) : "null") + "," + json::quote(r.search) +
                         "," + json::quote(r.match) + "," + json::quote(l.peer) + "]"];
  }
  static bool lanFor(const Link &l) {
#ifdef __linux__
    (void)l;
    return false;
#else
    return l.room->lanMarks.count(l.peer) && !l.relayOnly;
#endif
  }
  void syncLan(const std::shared_ptr<Link> &l) {
    const bool allowed = lanFor(*l);
    if (allowed == l->lanAllowed) return;
    l->lanAllowed = allowed;
    // An open link can't change which addresses it may use: it ends, and the game opens a new one.
    if (l->up) {
      finish(l, "closed");
      return;
    }
    l->local.reset();
    l->candidateState.clear();
    prepare(l);
  }
  void helperFailed(const std::string &code = "helper_failed") {
    ++epoch;
    const bool hadHelper = helper;
    helper = false;
    attachment.clear();
    for (const auto &p : pending)
      loop.cancel(p.second.timer);
    pending.clear();
    for (const auto &l : snapshot())
      finish(l, code, false);
    if (hadHelper) {
      try {
        platform.links("{\"op\":\"stop\"}");
      } catch (...) {
      }
    }
    auto waiters = std::move(attaching);
    attaching.clear();
    for (auto &done : waiters)
      answer(done, fail(stopped ? "ended" : "no_direct"));
  }
  void attach(Answered done) {
    if (disabled || (!helper && starts >= 3)) {
      answer(done, fail("no_direct"));
      return;
    }
    if (!attachment.empty()) {
      answer(done, Answer::good(attachment));
      return;
    }
    attaching.push_back(std::move(done));
    if (helper) return;
    ++starts;
    const unsigned generation = ++epoch;
    const auto life = alive;
    auto weak = weak_from_this();
    Handles engine;
    bool started = false;
    try {
      started = platform.startLinks(&game, &engine, [weak, life, generation](std::string text) {
        if (!*life) return;
        if (auto self = weak.lock()) {
          try {
            self->loop.post([weak, life, generation, text = std::move(text)] {
              if (!*life) return;
              if (auto s = weak.lock())
                if (s->epoch == generation) {
                  try {
                    s->line(text);
                  } catch (...) {
                    s->helperFailed();
                  }
                }
            });
          } catch (...) {
          }
        }
      });
    } catch (...) {
    }
    helper = started;
    const auto valid = [](const Handles &h) {
      return h.section && h.toApp && h.toGame && h.section <= 9007199254740991ULL &&
             h.toApp <= 9007199254740991ULL && h.toGame <= 9007199254740991ULL;
    };
    if (!started || !valid(game) || !valid(engine)) {
      helperFailed();
      return;
    }
    try {
      call(Object()
               .str("op", "attach")
               .num("section", static_cast<int64_t>(engine.section))
               .num("toApp", static_cast<int64_t>(engine.toApp))
               .num("toGame", static_cast<int64_t>(engine.toGame)),
           [weak](const V &v) {
             auto self = weak.lock();
             if (!self) return;
             if (!yes(v, "ok")) {
               self->helperFailed();
               return;
             }
             const auto &g = self->game;
             Object attached;
             attached.num("version", 1)
                 .num("section", static_cast<int64_t>(g.section))
                 .num("toApp", static_cast<int64_t>(g.toApp))
                 .num("toGame", static_cast<int64_t>(g.toGame));
#ifndef _WIN32
             // What the YouGame app says on macOS and Linux: files already open in the game.
             attached.raw("posix", Object()
                                       .num("version", 1)
                                       .num("section", static_cast<int64_t>(g.section))
                                       .num("wake", static_cast<int64_t>(g.toApp))
                                       .num("wait", static_cast<int64_t>(g.toGame))
                                       .num("size", yglink::section::SIZE)
                                       .text());
#endif
             self->attachment = attached.text();
             auto waiters = std::move(self->attaching);
             self->attaching.clear();
             const auto value = self->attachment;
             for (auto &done : waiters)
               answer(done, Answer::good(value));
           });
    } catch (...) {
      helperFailed();
    }
  }
  void setupTimer(const std::shared_ptr<Link> &l, int64_t deadline) {
    loop.cancel(l->timer);
    l->deadline = std::min(deadline, l->openedAt + 20000);
    auto weak = weak_from_this();
    l->timer = later(l->deadline - loop.now(), [weak, l] {
      if (auto s = weak.lock()) s->finish(l, "unreachable");
    });
  }
  void startTurn(const std::shared_ptr<Link> &l) {
    if (!l->remote || l->turnAt) return;
    l->turnAt = loop.now();
    setupTimer(l, *l->turnAt + 5000);
    // Words only, never an address or a login: whether the ticket handed this link a TURN server to fall back on.
    say(l, l->room->ice.find("\"turn:") != std::string::npos ? "TURN fallback ready" : "no TURN server in the ticket");
  }
  bool signal(const std::shared_ptr<Link> &l, Object data) {
    if (!live(l)) return false;
    while (!l->outgoing.empty() && loop.now() - l->outgoing.front() >= 1000)
      l->outgoing.pop_front();
    if (l->outgoing.size() >= 10) {
      finish(l, "unreachable", false);
      return false;
    }
    l->outgoing.push_back(loop.now());
    if (!send(l->room->conn, l->peer, data.text())) {
      if (!l->grace) finish(l, "room_closed", false);
      return false;
    }
    return live(l);
  }
  static Object signalObject(const char *op, const std::string &generation) {
    return Object().str("kind", "yg.direct").num("v", 1).str("op", op).str("g", generation);
  }
  void handshake(const std::shared_ptr<Link> &l) {
    if (!l->local || !l->remote || !live(l)) return;
    startTurn(l);
    const auto &local = *l->local;
    const auto &remote = *l->remote;
    const auto state = "[" + json::quote(str(local, "desc")) + "," + json::quote(str(remote, "desc")) + "," +
                       (l->relayOnly ? "true" : "false") + ",true]";
    try {
      if (state != l->handshakeState) {
        if (l->handshakes >= 4) return;
        const auto binding = Object()
                                 .str("room", l->room->code)
                                 .str("game", l->room->game)
                                 .str("match", l->match)
                                 .str("localId", l->room->me)
                                 .str("peerId", l->peer)
                                 .str("localGeneration", l->generation)
                                 .str("peerGeneration", str(remote, "g"))
                                 .text();
        // Store before writing: platform callbacks can run inside a command.
        ++l->handshakes;
        l->handshakeState = state;
        write(Object()
                  .str("op", "handshake")
                  .num("link", l->id)
                  .str("desc", str(remote, "desc"))
                  .str("pub", str(remote, "pub"))
                  .flag("relayOnly", l->relayOnly)
                  .raw("binding", binding)
                  .text());
      }
      const auto *all = local.get("candidates");
      const auto candidateState = "[" + dump(*all) + "," + (yes(local, "done") ? "true" : "false") + "]";
      if (!live(l) || candidateState == l->candidateState) return;
      l->candidateState = candidateState;
      std::vector<std::string> fresh;
      for (const auto &c : all->array)
        if (!l->sent.count(c.string)) fresh.push_back(c.string);
      if (l->sent.size() + fresh.size() > 8) {
        finish(l, "unreachable");
        return;
      }
      auto &counts = privateBudget(*l);
      std::vector<std::string> offered;
      for (const auto &c : fresh) {
        if (privateCandidate(c) && !counts.sent.count(c)) {
          if (counts.sent.size() >= 8) continue;
          counts.sent.insert(c);
        }
        offered.push_back(c);
      }
      l->sent.insert(offered.begin(), offered.end());
      signal(l, signalObject("cand", l->generation).raw("c", list(offered)).flag("done", yes(local, "done")));
    } catch (...) {
      finish(l, "unreachable");
    }
  }
  int64_t seat(const Room &r, const std::string &id) const {
    const auto &value = r.seats.at(id);
    if (value.rfind("slot:", 0) == 0) return std::stoll(value.substr(5));
    // JavaScript orders participant IDs by UTF-16 units for roles and legacy seats.
    const auto key = units(id);
    int64_t index = 0;
    for (const auto &item : r.seats)
      if (units(item.first) < key) ++index;
    return index;
  }
  void prepare(const std::shared_ptr<Link> &l) {
    if (!helper || !live(l)) return;
    startTurn(l);
    const unsigned attempt = ++l->preparing;
    auto weak = weak_from_this();
    try {
      call(Object()
               .str("op", "offer")
               .num("link", l->id)
               .str("host", "10.255." + std::to_string(l->id >> 8) + "." + std::to_string(l->id & 255))
               .num("port", 7777)
               .num("localSeat", seat(*l->room, l->room->me))
               .num("peerSeat", seat(*l->room, l->peer))
               .flag("controlling", units(l->room->me) < units(l->peer))
               .flag("relayOnly", l->relayOnly)
               .flag("lanAllowed", l->lanAllowed)
               .flag("turn", true)
               .raw("ice", l->room->ice),
           [weak, l, attempt](const V &v) {
             auto s = weak.lock();
             if (!s || !s->live(l) || l->preparing != attempt) return;
             if (!yes(v, "ok") || !description(str(v, "desc")) || !alphabet(str(v, "pub"), 43) ||
                 !candidates(v.get("candidates")) || !v.flag("done") ||
                 (!l->pub.empty() && l->pub != str(v, "pub"))) {
               s->finish(l, "helper_failed");
               return;
             }
             l->pub = str(v, "pub");
             l->local =
                 json::parse(Object()
                                 .str("desc", str(v, "desc"))
                                 .str("pub", l->pub)
                                 .raw("candidates", list(usable(*v.get("candidates"), l->relayOnly, true, l->lanAllowed)))
                                 .flag("done", yes(v, "done"))
                                 .text());
             if (!s->signal(l, signalObject("offer", l->generation)
                                   .str("pub", l->pub)
                                   .str("desc", str(v, "desc"))
                                   .flag("relay", l->relayOnly)
                                   .flag("t", true)))
               return;
             s->handshake(l);
           });
    } catch (...) {
      finish(l, "helper_failed");
    }
  }
  std::string pendingKey(const Room &r, const std::string &peer) const {
    std::string roster = "[";
    for (const auto &item : r.seats) {
      const auto account = r.accounts.find(item.first);
      const auto text =
          account == r.accounts.end() || !account->second ? "null" : json::quote(*account->second);
      roster += (roster.size() > 1 ? "," : "") + std::string("[") + json::quote(item.first) + "," +
                json::quote(item.second) + "," + text + "]";
    }
    return "[" + json::quote(r.identity) + "," + json::quote(roster + "]") + "," + json::quote(peer) + "]";
  }
  void request(const std::string &type, const V &v, Answered done) {
    if (stopped) {
      answer(done, fail("ended"));
      return;
    }
    if (type == "directAttach") {
      attach(std::move(done));
      return;
    }
    if (type == "directClose") {
      const auto it = links.find(idOf(v, "link"));
      if (it != links.end()) {
        auto l = it->second;
        finish(l, "closed");
      }
      answer(done, Answer::good("null"));
      return;
    }
    if (type != "directOpen") {
      answer(done, fail("no_direct"));
      return;
    }
    const auto room = rooms.find(idOf(v, "conn"));
    if (room == rooms.end()) {
      answer(done, fail("not_room"));
      return;
    }
    const auto r = room->second;
    const auto peer = str(v, "peer");
    if (peer == r->me || !r->present.count(peer) || !r->seats.count(peer)) {
      answer(done, fail("not_peer"));
      return;
    }
    for (const auto &item : links)
      if (item.second->room->identity == r->identity && item.second->peer == peer) {
        answer(done, fail("exists"));
        return;
      }
    if (!helper || attachment.empty()) {
      answer(done, fail("no_direct"));
      return;
    }
    const auto now = loop.now();
    opens = std::min(4.0, opens + std::max<int64_t>(0, now - opensAt) / 1000.0);
    opensAt = now;
    if (links.size() >= 3 || opens < 1 || next > 65534) {
      answer(done, fail("rate_links"));
      return;
    }
    --opens;
    auto l = std::make_shared<Link>();
    l->relayOnly = relayOnly;
    l->id = next++;
    l->room = r;
    l->match = r->match;
    l->peer = peer;
    const auto random = platform.random(16);
    if (random.size() != 16) {
      answer(done, fail("no_direct"));
      return;
    }
    l->generation = base64(random);
    for (const auto &id : {r->me, peer})
      l->roster[id] = {r->seats.at(id), r->accounts[id]};
    l->openedAt = now;
    l->deadline = now + 10000;
    links[l->id] = l;
    auto weak = weak_from_this();
    l->timer = later(10000, [weak, l] {
      if (auto s = weak.lock()) s->finish(l, l->remote ? "unreachable" : "peer_silent");
    });
    const auto key = pendingKey(*r, peer);
    const auto old = early.find(key);
    if (old != early.end()) {
      if (old->second.until > now) {
        l->remote = old->second.offer;
        l->relayOnly = l->relayOnly || yes(*l->remote, "relay");
      }
      early.erase(old);
    }
    l->lanAllowed = lanFor(*l);
    prepare(l);
    answer(done, Answer::good(Object().num("link", l->id).text()));
  }
  void update(Room &r, const V &v) {
    const auto *detail = v.get("room");
    const auto &room = obj(detail) ? *detail : v;
    const auto prior = r.match;
    if (v.get("matchId"))
      r.match = v.str("matchId") ? "match:" + str(v, "matchId") : "lobby";
    else if (room.num("round"))
      r.match = "round:" + dump(*room.get("round"));
    if (r.match != prior) {
      r.history.clear();
      r.accounts.clear();
      r.dropped.clear();
    }
    r.active = v.str("matchId").has_value() || str(v, "t") == "start" || yes(v, "playing") ||
               (r.active && !v.get("matchId") && v.flag("playing") != std::optional<bool>(false));
    const auto *players = v.get("players");
    if (arr(players)) {
      r.present.clear();
      std::set<std::string> listed;
      std::map<std::string, std::string> seats;
      const V *participants = v.str("matchId")                ? v.get("matchParticipants")
                              : str(v, "lifecycle") == "game" ? v.get("participants")
                                                              : nullptr;
      for (const auto &p : players->array) {
        const auto id = str(p, "id");
        if (!obj(&p) || !bounded(id, 128)) continue;
        listed.insert(id);
        if (!yes(p, "away")) r.present.insert(id);
        if (p.str("user") || (p.get("user") && p.get("user")->type == T::Null))
          r.accounts[id] = p.str("user");
        const V *participant = nullptr;
        if (arr(participants))
          for (const auto &item : participants->array)
            if (str(item, "connectionId") == id && str(item, "id") == id) {
              participant = &item;
              break;
            }
        if (v.str("matchId") && arr(v.get("matchParticipants")) && !participant) continue;
        const auto slot = participant ? participant->integer("slot", 0, 65535) : p.integer("seat", 0, 65535);
        seats[id] = slot                  ? "slot:" + std::to_string(*slot)
                    : r.history.count(id) ? r.history.at(id)
                                          : "id:" + id;
        r.history[id] = seats[id];
      }
      for (auto it = r.dropped.begin(); it != r.dropped.end();) {
        if (r.present.count(*it))
          it = r.dropped.erase(it);
        else {
          if (!seats.count(*it) && r.history.count(*it)) seats[*it] = r.history.at(*it);
          ++it;
        }
      }
      r.seats = std::move(seats);
      // An away player keeps the mark; one who is gone from the list loses it.
      for (auto it = r.lanMarks.begin(); it != r.lanMarks.end();)
        it = listed.count(*it) ? std::next(it) : r.lanMarks.erase(it);
    }
    const auto self = r.seats.find(r.me);
    r.identity = "[" + json::quote(r.code) + "," + json::quote(r.game) + "," + json::quote(r.me) + "," +
                 (r.account ? json::quote(*r.account) : "null") + "," + json::quote(r.search) + "," +
                 json::quote(r.match) + "," + (self == r.seats.end() ? "null" : json::quote(self->second)) +
                 "]";
  }
  bool canRebind(Link &l, Room &r, bool allowDropped = false) {
    const auto &old = *l.room;
    if (old.code != r.code || old.game != r.game || old.me != r.me || old.account != r.account ||
        old.search != r.search || !r.present.count(r.me) ||
        (!r.present.count(l.peer) && !(allowDropped && r.dropped.count(l.peer))))
      return false;
    for (const auto &item : l.roster) {
      const auto seat = r.seats.find(item.first);
      const auto account = r.accounts.find(item.first);
      const auto a = account == r.accounts.end() ? std::optional<std::string>{} : account->second;
      if (seat == r.seats.end() || a != item.second.account ||
          (seat->second.rfind("slot:", 0) == 0 && item.second.seat.rfind("slot:", 0) == 0 &&
           seat->second != item.second.seat))
        return false;
    }
    for (auto &item : l.roster)
      if (r.seats.at(item.first).rfind("slot:", 0) == 0) item.second.seat = r.seats.at(item.first);
    return true;
  }
  void grace(const std::shared_ptr<Link> &l, const std::string &code) {
    if (l->grace) return;
    l->grace = loop.now() + 20000;
    auto weak = weak_from_this();
    l->graceTimer = later(20000, [weak, l, code] {
      if (auto s = weak.lock()) {
        if (!l->room->active) {
          bool other = false;
          for (const auto &item : s->links)
            if (item.second != l && item.second->room->conn == l->room->conn && item.second->peer == l->peer)
              other = true;
          if (!other) l->room->dropped.erase(l->peer);
        }
        s->finish(l, code);
      }
    });
  }
  void recover(const std::shared_ptr<Room> &r) {
    for (const auto &l : snapshot())
      if (l->grace && *l->grace > loop.now() && canRebind(*l, *r)) {
        l->room = r;
        syncLan(l);
        l->grace.reset();
        loop.cancel(l->graceTimer);
        l->graceTimer = 0;
      }
  }
  void closeRoom(int64_t conn, bool unexpected) {
    const auto room = rooms.find(conn);
    if (room != rooms.end()) {
      const auto r = room->second;
      rooms.erase(room);
      r->lanMarks.clear();
      for (const auto &l : snapshot())
        if (l->room->conn == conn) syncLan(l);
    }
    for (auto it = early.begin(); it != early.end();)
      if (it->second.conn == conn)
        it = early.erase(it);
      else
        ++it;
    for (const auto &l : snapshot())
      if (l->room->conn == conn) {
        if (unexpected)
          grace(l, "room_closed");
        else
          finish(l, "room_closed");
      }
  }
  void incoming(const std::shared_ptr<Room> &r, const std::string &peer, const V &d) {
    if (peer == r->me || !r->present.count(peer) || !r->seats.count(peer) || d.num("v") != 1 ||
        !bounded(str(d, "g"), 64))
      return;
    std::shared_ptr<Link> l;
    for (const auto &item : links)
      if (item.second->room->conn == r->conn && item.second->room->identity == r->identity &&
          item.second->peer == peer) {
        l = item.second;
        break;
      }
    if (l) {
      while (!l->incoming.empty() && loop.now() - l->incoming.front() >= 1000)
        l->incoming.pop_front();
      if (l->incoming.size() >= 10) return;
      l->incoming.push_back(loop.now());
    }
    const auto op = str(d, "op");
    if (op == "offer") {
      if (!alphabet(str(d, "pub"), 43) || !description(str(d, "desc")) || !d.flag("relay") || !d.flag("t"))
        return;
      if (!l) {
        for (auto it = early.begin(); it != early.end();)
          if (it->second.until <= loop.now())
            it = early.erase(it);
          else
            ++it;
        const auto key = pendingKey(*r, peer);
        if (!early.count(key) && early.size() < 16) early.emplace(key, Early{offerOf(d), loop.now() + 15000, r->conn});
        return;
      }
      if (l->up) return;
      if (l->remote && str(*l->remote, "g") != str(d, "g")) {
        if (l->handshakes >= 4) return;
        if (!l->handshakeState.empty()) {
          finish(l, "peer_left");
          return;
        }
        ++l->handshakes;
        l->remote.reset();
      }
      if (l->remote) {
        const auto &prior = *l->remote;
        if (str(prior, "pub") != str(d, "pub") || (yes(prior, "relay") && !yes(d, "relay"))) return;
        if (str(prior, "desc") == str(d, "desc") && yes(prior, "relay") == yes(d, "relay") &&
            yes(prior, "t") == yes(d, "t"))
          return;
        if (l->handshakes >= 4) return;
      }
      l->remote = offerOf(d);
      const bool changed = !l->relayOnly && yes(d, "relay");
      l->relayOnly = l->relayOnly || yes(d, "relay");
      if (l->relayOnly) l->lanAllowed = false;
      if (changed) {
        l->local.reset();
        prepare(l);
      } else
        handshake(l);
    } else if (l && l->remote && str(*l->remote, "g") == str(d, "g") && op == "cand") {
      const auto *c = d.get("c");
      if (!candidates(c) || !d.flag("done") || l->received + c->array.size() > 8) return;
      const auto accepted = usable(*c, l->relayOnly, false, l->lanAllowed);
      unsigned inside = 0;
      for (const auto &item : accepted)
        if (privateCandidate(item)) ++inside;
      auto &counts = privateBudget(*l);
      if (counts.received + inside > 8) return;
      counts.received += inside;
      l->received += static_cast<unsigned>(c->array.size());
      l->theirs.insert(l->theirs.end(), accepted.begin(), accepted.end());
      if (accepted.empty() && !yes(d, "done")) return;
      try {
        write(Object()
                  .str("op", "candidates")
                  .num("link", l->id)
                  .raw("candidates", list(accepted))
                  .flag("done", yes(d, "done"))
                  .text());
      } catch (...) {
        finish(l, "helper_failed");
      }
    } else if (!l && op == "bye") {
      const auto key = pendingKey(*r, peer);
      const auto it = early.find(key);
      if (it != early.end() && str(it->second.offer, "g") == str(d, "g")) early.erase(it);
    } else if (l && op == "bye" &&
               (l->remote ? str(*l->remote, "g") == str(d, "g")
                          : str(d, "why") == "declined" || str(d, "why") == "unsupported")) {
      const auto why = str(d, "why");
      finish(l,
             why == "declined"      ? "peer_declined"
             : why == "unsupported" ? "peer_unsupported"
                                    : "peer_left",
             false);
    }
  }
  void network(const DirectRoom &meta, const V &v) {
    const auto it = rooms.find(meta.conn);
    if (it == rooms.end() || (v.get("same") && !v.flag("same"))) return;
    const auto r = it->second;
    auto peer = str(v, "peer");
    if (const auto slot = v.integer("peer", 0, 65535))
      for (const auto &item : r->seats)
        if (item.second == "slot:" + std::to_string(*slot)) peer = item.first;
    if (peer == r->me || !r->seats.count(peer) || !r->present.count(peer)) return;
    if (yes(v, "same"))
      r->lanMarks.insert(peer);
    else
      r->lanMarks.erase(peer);
    for (const auto &l : snapshot())
      if (l->room == r && l->peer == peer) syncLan(l);
  }
  void frame(const DirectRoom &meta, const V &v) {
    if (stopped) return;
    // Only the server sends these as a frame of their own: a player's message arrives inside "msg", so
    // no player can allow home-network addresses. The library sends no "proof" of its network.
    if (str(v, "kind") == "yg.direct") {
      if (v.num("v") == 1 && str(v, "op") == "net") network(meta, v);
      return;
    }
    const auto type = str(v, "t");
    if (type == "welcome") {
      const auto *detail = v.get("room");
      if (str(v, "me") != meta.me || !obj(detail) || str(*detail, "code") != meta.code ||
          yes(*detail, "server"))
        return;
      auto r = std::make_shared<Room>();
      static_cast<DirectRoom &>(*r) = meta;
      update(*r, v);
      if (!r->present.count(r->me) || !r->seats.count(r->me) || r->accounts[r->me] != r->account) return;
      for (const auto &l : snapshot()) {
        const bool same = l->room->code == r->code && l->room->game == r->game && l->room->me == r->me;
        if (l->room->conn == meta.conn || (same && l->room->match != r->match)) {
          if (!canRebind(*l, *r))
            finish(l, "room_closed");
          else if (l->room->conn == meta.conn) {
            l->room = r;
            syncLan(l);
          }
        }
      }
      rooms[meta.conn] = r;
      recover(r);
      return;
    }
    const auto it = rooms.find(meta.conn);
    if (it == rooms.end()) return;
    const auto r = it->second;
    if (type == "msg") {
      const auto *d = v.get("d");
      if (obj(d) && str(*d, "kind") == "yg.direct" && v.str("from")) incoming(r, str(v, "from"), *d);
      return;
    }
    if (type == "ended" || type == "end" || type == "kick" || type == "kicked" || yes(v, "setOver")) {
      closeRoom(meta.conn, false);
      return;
    }
    const bool changed = arr(v.get("players")) || v.get("matchId") || type == "start";
    const auto reason = str(v, "reason");
    const bool transport = type == "leave" && (!v.get("reason") || reason == "dropped" ||
                                               reason == "transport" || reason == "disconnected");
    const auto *player = v.get("player");
    const auto peer = obj(player) ? str(*player, "id") : "";
    bool keep = r->active;
    for (const auto &l : snapshot())
      if (l->room->conn == r->conn && l->peer == peer) keep = true;
    if (type == "leave" && !peer.empty()) {
      if (transport && keep)
        r->dropped.insert(peer);
      else
        r->dropped.erase(peer);
    }
    if (type == "away" && !peer.empty() && peer != r->me && keep) r->dropped.insert(peer);
    if (changed) update(*r, v);
    if (type == "leave") r->lanMarks.erase(peer);
    if ((type == "leave" || type == "away") && !peer.empty())
      for (const auto &l : snapshot())
        if (l->room->conn == r->conn && l->peer == peer) {
          if (type == "leave") syncLan(l);
          if (!live(l)) continue;
          if (type == "away" || transport)
            grace(l, "peer_left");
          else
            finish(l, "peer_left");
        }
    if (changed)
      for (const auto &l : snapshot())
        if (l->room->conn == r->conn) {
          if (!canRebind(*l, *r, true))
            finish(l, "room_closed");
          else
            syncLan(l);
        }
    recover(r);
  }
  void valid(const std::shared_ptr<Link> &l) {
    loop.cancel(l->timer);
    auto weak = weak_from_this();
    l->timer = later(10000, [weak, l] {
      if (auto s = weak.lock()) s->finish(l, "lost");
    });
  }
  void line(const std::string &text) {
    const auto value = json::parse(text);
    if (!value || stopped) return;
    const auto &v = *value;
    if (const auto id = v.integer("re", 1, 9007199254740991LL)) {
      const auto it = pending.find(*id);
      if (it == pending.end()) return;
      loop.cancel(it->second.timer);
      auto done = std::move(it->second.done);
      pending.erase(it);
      done(v);
      return;
    }
    const auto event = str(v, "event");
    if (event == "crash") {
      helperFailed();
      return;
    }
    if (event == "close" && str(v, "code") == "corrupt") {
      disabled = true;
      helperFailed("corrupt");
      return;
    }
    const auto it = links.find(idOf(v, "link"));
    if (it == links.end()) return;
    const auto l = it->second;
    if (event == "state") {
      // 0: not asked, 1: waiting, -1: no answer, else the TURN server's answer code (200: allocated).
      const int turn = static_cast<int>(v.num("turnAllocation").value_or(0));
      if (turn != 0 && turn != 1 && turn != l->turnSaid) {
        l->turnSaid = turn;
        say(l, turn == 200 ? "TURN allocated" : turn == -1 ? "TURN failed: no answer" : "TURN failed: " + std::to_string(turn));
      }
      if (!l->up && l->turnAt && !l->allocated && v.num("turnAllocation") == 200 &&
          loop.now() < *l->turnAt + 5000) {
        l->allocated = true;
        setupTimer(l, loop.now() + 5000);
      }
    } else if (event == "stats") {
      // Counts only: datagrams each way and why any were dropped. Logged every 10 s for the link's first minute up,
      // then once when it ends, so a link that is up but carries nothing says where its packets went.
      const auto *c = v.get("counters");
      if (!obj(c)) return;
      const auto n = [&](const char *key) { return static_cast<long long>(std::max(0.0, c->num(key).value_or(0))); };
      std::string t = "in " + std::to_string(n("inDatagrams")) + " / out " + std::to_string(n("outDatagrams")) + " datagrams";
      std::string drops;
      for (const char *key : {"rate", "too_large", "no_link", "not_up", "ring_full", "auth", "replay", "corrupt"})
        if (n(key)) drops += std::string(drops.empty() ? "" : ", ") + key + " " + std::to_string(n(key));
      l->traffic = t + (drops.empty() ? ", no drops" : ", drops: " + drops);
      if (l->up && ++l->stats % 5 == 0 && l->stats <= 30) say(l, "traffic: " + l->traffic);
    } else if (event == "candidates") {
      if (!l->local) return;
      if (!candidates(v.get("candidates")) || !v.flag("done")) {
        finish(l, "helper_failed");
        return;
      }
      l->local = json::parse(Object()
                                 .str("desc", str(*l->local, "desc"))
                                 .str("pub", l->pub)
                                 .raw("candidates", list(usable(*v.get("candidates"), l->relayOnly, true, l->lanAllowed)))
                                 .flag("done", yes(v, "done"))
                                 .text());
      handshake(l);
    } else if (event == "up" || event == "path") {
      const auto path = str(v, "path");
      if ((path != "direct" && path != "relay" && path != "lan") || (l->relayOnly && path != "relay") ||
          (path == "lan" && !l->lanAllowed))
        return;
      if (event == "path") {
        if (!l->up || l->path == path) return;
        l->path = path;
        say(l, "now on " + path);
        emit(Object().str("type", "direct").num("link", l->id).str("event", "path").str("path", path).text());
        return;
      }
      if (!l->remote || !l->handshakes || l->up) return;
      if (loop.now() >= l->deadline) {
        finish(l, "unreachable");
        return;
      }
      l->up = true;
      l->path = path;
      double rtt = v.num("rttMs").value_or(0);
      if (!std::isfinite(rtt)) rtt = 0;
      rtt = std::max(0.0, std::min(60000.0, rtt));
      say(l, "up on " + path + ", rtt " + std::to_string(static_cast<int>(rtt)) + " ms");
      V number;
      number.type = T::Number;
      number.number = rtt;
      valid(l);
      emit(Object()
               .str("type", "direct")
               .num("link", l->id)
               .str("event", "up")
               .str("path", path)
               .str("endpoints", endpoints(l->theirs))
               .str("own", endpoints(own(*l)))
               .raw("rttMs", dump(number))
               .text());
    } else if (event == "alive" && l->up)
      valid(l);
    else if (event == "close") {
      const auto code = str(v, "code");
      if (code == "game_not_reading") {
        helperFailed(code);
        return;
      }
      static const std::set<std::string> codes = {"unreachable",   "peer_silent", "peer_unsupported",
                                                  "peer_declined", "peer_left",   "room_closed",
                                                  "closed",        "ended",       "lost",
                                                  "helper_failed", "corrupt"};
      finish(l, codes.count(code) ? code : "helper_failed");
    }
    // TURN starts with the first offer, so no_path cannot start another attempt or renew its cap.
  }
  void end() {
    if (stopped) return;
    stopped = true;
    *alive = false;
    ++epoch;
    for (const auto &l : snapshot())
      finish(l, "ended");
    rooms.clear();
    early.clear();
    privateCounts.clear();
    helperFailed();
  }
};

Links::Links(Loop &l, Platform &p, Send s, std::function<void(const std::string &)> push)
    : impl_(std::make_shared<Impl>(l, p, std::move(s), std::move(push))) {}
Links::~Links() { end(); }
std::string Links::hello() {
  return "{\"version\":1,\"maxLinks\":3,\"maxDatagram\":1200,\"datagramsPerSecond\":600,"
         "\"datagramBurst\":1200,\"bytesPerSecond\":262144,\"byteBurst\":524288,\"relayOnly\":false}";
}
void Links::request(const std::string &type, const V &v, Answered done) {
  auto self = impl_;
  self->request(type, v, std::move(done));
}
void Links::frame(const DirectRoom &meta, const V &v) {
  auto self = impl_;
  self->frame(meta, v);
}
void Links::closeRoom(int64_t conn, bool unexpected) {
  auto self = impl_;
  self->closeRoom(conn, unexpected);
}
void Links::relayOnly(bool on) { impl_->relayOnly = on; }
void Links::end() {
  auto self = impl_;
  self->end();
}
} // namespace ygonline
