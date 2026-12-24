#include "rooms.hpp"
#include "links.hpp"

#include <atomic>
#include <cmath>
#include <deque>
#include <map>
#include <optional>
#include <vector>

namespace ygonline {
namespace {
using V = json::Value;
using T = V::Type;
std::string str(const V &v, const char *key) { return v.str(key).value_or(""); }
bool obj(const V *v) { return v && v->type == T::Object; }
void answer(const Answered &done, Answer a) {
  try {
    if (done) done(std::move(a));
  } catch (...) {
  }
}
Answer bad(const std::string &error) { return Answer::bad("", error); }
int64_t idOf(const V &v, const char *key) { return v.integer(key, 1, 9007199254740991LL).value_or(0); }
// JSON.parse and the rooms server keep the last duplicate member; the helper reader keeps the first.
void lastMembers(V &v) {
  for (auto &item : v.array)
    lastMembers(item);
  for (auto &item : v.object)
    lastMembers(item.second);
  std::vector<std::pair<std::string, V>> members;
  std::map<std::string, size_t> positions;
  for (auto &item : v.object) {
    const auto it = positions.find(item.first);
    if (it == positions.end()) {
      positions.emplace(item.first, members.size());
      members.push_back(std::move(item));
    } else
      members[it->second].second = std::move(item.second);
  }
  v.object = std::move(members);
}
std::optional<V> parse(const std::string &text) {
  auto v = json::parseLoose(text);
  if (v) lastMembers(*v);
  return v;
}
bool roomCode(const std::string &s) {
  return s.size() >= 6 && s.size() <= 12 &&
         s.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") == std::string::npos;
}
std::string encoded(const std::string &text) {
  static const char hex[] = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : text) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
        std::string("-_.!~*'()").find(char(c)) != std::string::npos)
      out += char(c);
    else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}
std::string origin(std::string url) {
  if (url.rfind("https://", 0) == 0) url = "wss" + url.substr(5); // the site names its rooms server by its web address
  if (url.find_first_of("\r\n\t\\") != std::string::npos) return "";
  std::string scheme = url.substr(0, 6);
  for (auto &c : scheme)
    if (c >= 'A' && c <= 'Z') c = char(c + ('a' - 'A'));
  if (scheme != "wss://") return "";
  auto host = url.substr(6, url.find_first_of("/?#", 6) - 6);
  for (auto &c : host)
    if (c >= 'A' && c <= 'Z') c = char(c + ('a' - 'A'));
  unsigned port = 443;
  const auto colon = host.find(':');
  if (colon != std::string::npos) {
    const auto digits = host.substr(colon + 1);
    if (digits.empty() || digits.size() > 5 || digits.find_first_not_of("0123456789") != std::string::npos)
      return "";
    port = 0;
    for (char c : digits)
      port = port * 10 + unsigned(c - '0');
    if (!port || port > 65535) return "";
    host.resize(colon);
  }
  if (host != "rooms.yougame.co" && host != "rooms-staging.yougame.co") return "";
  return "wss://" + host + (port == 443 ? "" : ":" + std::to_string(port));
}
std::optional<V> ticketInfo(const std::string &ticket) {
  if (ticket.empty() || ticket.size() > 4096) return std::nullopt;
  const auto dot = ticket.find('.');
  if (!dot || dot == std::string::npos || dot == ticket.size() - 1 ||
      ticket.find('.', dot + 1) != std::string::npos)
    return std::nullopt;
  static const std::string chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  for (char c : ticket)
    if (c != '.' && chars.find(c) == std::string::npos) return std::nullopt;
  std::string bytes;
  uint32_t bits = 0;
  int count = 0;
  for (size_t i = 0; i < dot; ++i) {
    bits = bits << 6 | static_cast<uint32_t>(chars.find(ticket[i]));
    count += 6;
    if (count >= 8) {
      count -= 8;
      bytes += char((bits >> count) & 255);
    }
  }
  auto info = parse(bytes);
  if (!info || info->type != T::Object || !info->str("p") || !info->str("g") || !info->num("exp") ||
      (info->get("sv") && !obj(info->get("sv"))))
    return std::nullopt;
  return info;
}
bool worldId(const std::string &id) {
  if (id.empty() || id.size() > 32 || id[0] == '-') return false;
  return id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") == std::string::npos;
}
// Where a ticket goes first: its watch stream, its world, its room, else the queue.
std::string firstPath(const V &info) {
  if (info.str("rw")) return "/watch/" + str(info, "rw");
  if (info.str("w")) return "/world/" + str(info, "w");
  if (info.str("c")) return "/room/" + str(info, "c");
  return "/match";
}
bool refused(const V &info, const V *server = nullptr) {
  const auto *sv = info.get("sv");
  const auto *code = info.get("c");
  const auto *watch = info.get("rw");
  const auto *world = info.get("w");
  const bool coded = code && code->type != T::Null;
  return info.get("pd") ||
         // A watch ticket opens its room's watch stream and nothing else.
         (watch && (watch->type != T::String || !roomCode(watch->string) || world || coded || sv)) ||
         (sv && sv->get("e")) || (server && server->type == T::String && server->string == "engine") ||
         (world && (world->type != T::String || !worldId(world->string))) ||
         (coded && (code->type != T::String || !roomCode(code->string)));
}
std::string searchKey(const V &info) {
  const auto *sv = info.get("sv");
  std::string out = "[";
  for (const char *key : {"g", "p", "m", "q", "k", "s", "h"}) {
    const auto *item = (key[0] == 's' || key[0] == 'h') ? (sv ? sv->get(key) : nullptr) : info.get(key);
    out += (out.size() > 1 ? "," : "") + (item ? dump(*item) : "null");
  }
  return out + "]";
}
// Count UTF-16 units, as JavaScript does, while rejecting invalid UTF-8 and lone surrogates.
std::optional<size_t> length(const std::string &text) {
  size_t units = 0;
  for (size_t at = 0; at < text.size();) {
    const auto c = static_cast<unsigned char>(text[at++]);
    uint32_t cp = c;
    int left = 0;
    if (c >= 0xc2 && c <= 0xdf) {
      cp = c & 31;
      left = 1;
    } else if (c >= 0xe0 && c <= 0xef) {
      cp = c & 15;
      left = 2;
    } else if (c >= 0xf0 && c <= 0xf4) {
      cp = c & 7;
      left = 3;
    } else if (c >= 0x80)
      return std::nullopt;
    const int more = left;
    while (left--) {
      if (at == text.size()) return std::nullopt;
      const auto b = static_cast<unsigned char>(text[at++]);
      if ((b & 0xc0) != 0x80) return std::nullopt;
      cp = cp << 6 | (b & 63);
    }
    if ((more == 1 && cp < 0x80) || (more == 2 && cp < 0x800) || (more == 3 && cp < 0x10000) ||
        cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
      return std::nullopt;
    units += cp >= 0x10000 ? 2 : 1;
  }
  return units;
}
// A short text a player typed: a room's password, or a name in a world.
bool typed(const V &v, size_t most) {
  if (v.type != T::String) return false;
  const auto n = length(v.string);
  if (!n || *n > most) return false;
  for (unsigned char c : v.string)
    if (c < 32 || c == 127) return false;
  return true;
}
bool jsonNumber(const std::string &text) {
  size_t at = 0;
  const auto digit = [&] { return at < text.size() && text[at] >= '0' && text[at] <= '9'; };
  if (at < text.size() && text[at] == '-') ++at;
  if (!digit()) return false;
  if (text[at] == '0')
    ++at;
  else
    while (digit())
      ++at;
  if (at < text.size() && text[at] == '.') {
    ++at;
    if (!digit()) return false;
    while (digit())
      ++at;
  }
  if (at < text.size() && (text[at] == 'e' || text[at] == 'E')) {
    ++at;
    if (at < text.size() && (text[at] == '+' || text[at] == '-')) ++at;
    if (!digit()) return false;
    while (digit())
      ++at;
  }
  return at == text.size();
}
// A bounded, iterative JSON scan for netSend. Unlike json::parse it accepts nesting beyond 16.
// Only surviving object members count, matching JSON.stringify(JSON.parse(text)).
bool containsDirect(const std::string &text) {
  struct Frame {
    bool object;
    int state = 0;
    bool contains = false;
    std::u16string key;
    std::map<std::u16string, bool> members;
  };
  std::vector<Frame> stack;
  size_t at = 0;
  bool complete = false, result = false;
  const auto accept = [&](bool found) {
    if (stack.empty()) {
      complete = true;
      result = found;
      return;
    }
    auto &f = stack.back();
    if (f.object) {
      f.members[f.key] = found;
      f.state = 3;
    } else {
      f.contains = f.contains || found;
      f.state = 1;
    }
  };
  const auto string = [&]() -> std::optional<std::u16string> {
    ++at;
    std::u16string out;
    while (at < text.size()) {
      const auto c = static_cast<unsigned char>(text[at++]);
      if (c == '"') return out;
      if (c < 32) return std::nullopt;
      if (c == '\\') {
        if (at == text.size()) return std::nullopt;
        const char e = text[at++];
        const std::string escapes = "\"\\/bfnrt";
        const std::u16string decoded = u"\"\\/\b\f\n\r\t";
        const auto index = escapes.find(e);
        if (index != std::string::npos) {
          out += decoded[index];
          continue;
        }
        if (e != 'u' || at + 4 > text.size()) return std::nullopt;
        unsigned unit = 0;
        for (int i = 0; i < 4; ++i) {
          const char h = text[at++];
          const int n = h >= '0' && h <= '9'   ? h - '0'
                        : h >= 'a' && h <= 'f' ? h - 'a' + 10
                        : h >= 'A' && h <= 'F' ? h - 'A' + 10
                                               : -1;
          if (n < 0) return std::nullopt;
          unit = unit * 16 + unsigned(n);
        }
        // JavaScript strings can hold lone UTF-16 surrogates, including in object keys.
        out += static_cast<char16_t>(unit);
        continue;
      }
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
      } else if (c >= 0x80)
        return std::nullopt;
      for (int i = 0; i < more; ++i) {
        if (at == text.size()) return std::nullopt;
        const auto next = static_cast<unsigned char>(text[at++]);
        if ((next & 0xc0) != 0x80) return std::nullopt;
        cp = cp << 6 | (next & 63);
      }
      if ((more == 1 && cp < 0x80) || (more == 2 && cp < 0x800) || (more == 3 && cp < 0x10000) ||
          cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
        return std::nullopt;
      if (cp < 0x10000)
        out += static_cast<char16_t>(cp);
      else {
        cp -= 0x10000;
        out += static_cast<char16_t>(0xd800 + (cp >> 10));
        out += static_cast<char16_t>(0xdc00 + (cp & 1023));
      }
    }
    return std::nullopt;
  };
  for (;;) {
    while (at < text.size() && std::string(" \t\r\n").find(text[at]) != std::string::npos)
      ++at;
    if (complete) return at == text.size() && result;
    if (at == text.size()) return false;
    if (!stack.empty()) {
      auto &f = stack.back();
      const char c = text[at];
      if ((f.object && (f.state == 0 || f.state == 3)) || (!f.object && (f.state == 0 || f.state == 1))) {
        if (c == (f.object ? '}' : ']')) {
          bool found = f.contains;
          if (f.object)
            for (const auto &item : f.members)
              found = found || item.second || item.first.find(u"yg.direct") != std::string::npos;
          stack.pop_back();
          ++at;
          accept(found);
          continue;
        }
      }
      if ((f.object && f.state == 3) || (!f.object && f.state == 1)) {
        if (c != ',') return false;
        f.state = f.object ? 4 : 2;
        ++at;
        continue;
      }
      if (f.object && (f.state == 0 || f.state == 4)) {
        if (c != '"') return false;
        const auto key = string();
        if (!key) return false;
        f.key = *key;
        f.state = 1;
        continue;
      }
      if (f.object && f.state == 1) {
        if (c != ':') return false;
        ++at;
        f.state = 2;
        continue;
      }
    }
    const char c = text[at];
    if (c == '{' || c == '[') {
      stack.push_back(Frame{c == '{', 0, false, {}, {}});
      ++at;
      continue;
    }
    if (c == '"') {
      const auto value = string();
      if (!value) return false;
      accept(value->find(u"yg.direct") != std::string::npos);
      continue;
    }
    const size_t begin = at;
    while (at < text.size() && std::string(" \t\r\n,]}").find(text[at]) == std::string::npos)
      ++at;
    if (at == begin) return false;
    const auto scalar = text.substr(begin, at - begin);
    if (scalar != "true" && scalar != "false" && scalar != "null" && !jsonNumber(scalar)) return false;
    accept(false);
  }
}
} // namespace

struct Rooms::Impl {
  struct State : std::enable_shared_from_this<State> {
    struct Entry {
      std::string ticket, origin, first, ice;
      std::string socket; // a guest queue socket, exactly as the site answered it (with sign)
      Rooms::Signer sign;
      std::optional<std::string> account;
      V info;
      double forgetAt;
    };
    struct Matched {
      std::string key, ticket;
      int64_t until;
      double exp = 0;
      std::shared_ptr<Entry> entry;
    };
    struct Conn {
      enum Status { Connecting, Open, Closing, Closed } state = Connecting;
      int64_t id = 0, at = 0;
      std::shared_ptr<Entry> entry;
      std::string path;
      std::unique_ptr<Ws> ws;
      double messages = 600, bytes = 524288, perSecond = 120;
      // Room relay frames ({"t":"omc"}) ride the rooms Worker's own budget for them, not the 120 above: the welcome's
      // room.omc fps and bps (rooms/src/omc-relay.ts: 150 a second, 320 KB a second when a field is missing), with
      // 2 s of burst; one over it is dropped quietly, like a lost packet.
      double omcN = 0, omcB = 0, omcFps = 150, omcBps = 327680;
      int64_t omcAt = -1;
      bool left = false;
      // A guest queue socket's refused upgrade (status and body), and whether it was signed again for the server's clock.
      int refusedStatus = 0;
      std::string refusedBody;
      bool resigned = false;
      // A world counts messages in fixed one-second windows and closes a socket that goes over, so any
      // second here holds at most 90% of that: the send times of the last second.
      std::deque<int64_t> window;
      size_t windowMax = 0; // 0: not a world
      size_t maxOut = 16384;
    };
    Loop &loop;
    Platform &platform;
    std::function<void(const std::string &)> push;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<Links> direct;
    bool relayOnly = false;
    std::vector<std::shared_ptr<Entry>> tickets;
    std::map<int64_t, std::shared_ptr<Conn>> conns;
    std::vector<std::pair<std::string, Matched>> matched;
    int64_t next = 1, opensAt;
    double opens = 8;
    bool ending = false;
    std::string recordCode;
    int64_t recordConn = 0, recordClosed = -1;
    bool recordOver = false;

    void recordOpened(const Conn& c) {
      if (c.path.rfind("/room/", 0) != 0 || c.entry->info.get("sv")) return;
      recordCode = c.path.substr(6); recordConn = c.id; recordClosed = -1; recordOver = false;
    }
    void recordEnded(const Conn& c, bool over = true) {
      if (recordConn == c.id && recordClosed < 0) { recordClosed = loop.now(); recordOver = over; }
    }
    RecordRoom recordRoom() const {
      for (auto it = conns.rbegin(); it != conns.rend(); ++it) {
        const auto& c = *it->second;
        if (c.state == Conn::Open && !c.left && c.path.rfind("/room/", 0) == 0 && !c.entry->info.get("sv"))
          return {c.path.substr(6), false};
      }
      if (recordCode.empty()) return {};
      if (recordClosed < 0) return {recordCode, false};
      return loop.now() - recordClosed <= 900000 ? RecordRoom{recordCode, recordOver} : RecordRoom{};
    }

    State(Loop &l, Platform &p, std::function<void(const std::string &)> out)
        : loop(l), platform(p), push(std::move(out)), opensAt(l.now()) {}
    void emit(const std::string &text) {
      try {
        push(text);
      } catch (...) {
      }
    }
    void ensureDirect() {
      if (direct) return;
      const auto weak = weak_from_this();
      direct = std::make_shared<Links>(
          loop, platform,
          [weak](int64_t conn, const std::string &peer, const std::string &data) {
            if (auto s = weak.lock()) {
              const auto it = s->conns.find(conn);
              if (it == s->conns.end() || !s->room(*it->second)) return false;
              const auto message =
                  parse(Object()
                            .num("conn", conn)
                            .str("data", Object().str("t", "msg").str("to", peer).raw("d", data).text())
                            .text());
              return message && s->send(*message, true).ok;
            }
            return false;
          },
          [weak](const std::string &text) {
            if (auto s = weak.lock()) s->emit(text);
          });
      direct->relayOnly(relayOnly);
    }
    std::optional<DirectRoom> room(const Conn &c) const {
      if (c.state != Conn::Open || c.path.rfind("/room/", 0) != 0 || c.entry->info.get("sv"))
        return std::nullopt;
      return DirectRoom{c.id,
                        c.path.substr(6),
                        str(c.entry->info, "g"),
                        str(c.entry->info, "p"),
                        c.entry->account,
                        searchKey(c.entry->info),
                        c.entry->ice};
    }
    void remember(V v) {
      lastMembers(v);
      const auto token = str(v, "ticket");
      const auto info = ticketInfo(token);
      const auto host = origin(str(v, "url"));
      if (!info || host.empty() || refused(*info, v.get("server"))) return;
      add(token, *info, host, v);
    }
    std::string guest(const std::string &socket, Rooms::Signer sign) {
      const auto host = origin(socket);
      const auto query = socket.find('?');
      if (host.empty() || !sign || socket.compare(0, host.size(), host) != 0 || query == std::string::npos ||
          socket.compare(host.size(), query - host.size(), "/match") != 0 ||
          socket.find_first_of(" #\r\n\t\\") != std::string::npos || socket.size() > 8192)
        return "";
      // The ticket, read only to find this entry and its rules; the socket itself is opened as written.
      std::string token;
      bool accept = false;
      for (size_t at = query + 1; at <= socket.size();) {
        const auto end = std::min(socket.find('&', at), socket.size());
        const auto part = socket.substr(at, end - at);
        if (part == "accept=1") accept = true;
        if (part.rfind("ticket=", 0) == 0) {
          if (!token.empty()) return "";
          for (size_t i = 7; i < part.size(); ++i) {
            if (part[i] != '%') { token += part[i]; continue; }
            if (i + 2 >= part.size()) return "";
            const auto hex = part.substr(i + 1, 2);
            if (hex.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) return "";
            token += char(std::stoi(hex, nullptr, 16));
            i += 2;
          }
        }
        at = end + 1;
      }
      const auto info = ticketInfo(token);
      if (!accept || !info || refused(*info) || firstPath(*info) != "/match") return "";
      auto e = add(token, *info, host, V{});
      e->socket = socket;
      e->sign = std::move(sign);
      return token;
    }
    std::shared_ptr<Entry> add(const std::string &token, const V &info, const std::string &host, const V &v) {
      tickets.erase(
          std::remove_if(tickets.begin(), tickets.end(),
                         [&](const auto &e) { return e->ticket == token || e->forgetAt < loop.now(); }),
          tickets.end());
      auto e = std::make_shared<Entry>();
      e->ticket = token;
      e->info = info;
      e->origin = host;
      e->first = firstPath(info);
      e->forgetAt = *info.num("exp") * 1000 + 900000;
      e->ice = v.get("ice") ? dump(*v.get("ice")) : "null";
      const auto *player = v.get("player");
      e->account = obj(player) ? player->str("user") : std::nullopt;
      if (!e->account || e->account->empty()) e->account = info.str("gu");
      if (!e->account || e->account->empty()) e->account = info.str("u");
      tickets.push_back(e);
      if (tickets.size() > 64) tickets.erase(tickets.begin());
      return e;
    }
    Matched *match(const Entry &e, const std::string &code) {
      const auto key = e.origin + "/" + code;
      for (auto &item : matched)
        if (item.first == key) return &item.second;
      return nullptr;
    }
    void onMatched(const Conn &c, const V &v) {
      const auto code = str(v, "room");
      const auto kind = str(v, "t").empty() ? str(v, "type") : str(v, "t");
      if ((kind != "matched" && kind != "go") || !roomCode(code)) return;
      Matched m{searchKey(c.entry->info), "", loop.now() + 10800000, 0, c.entry};
      const auto token = str(v, "ticket");
      const auto info = ticketInfo(token);
      if (info && !refused(*info) && searchKey(*info) == m.key &&
          info->num("rn") == c.entry->info.num("exp") &&
          firstPath(*info) == "/match" && *info->num("exp") * 1000 > loop.now()) {
        m.ticket = token;
        m.exp = *info->num("exp");
      }
      const auto key = c.entry->origin + "/" + code;
      matched.erase(
          std::remove_if(matched.begin(), matched.end(), [&](const auto &item) { return item.first == key; }),
          matched.end());
      matched.emplace_back(key, std::move(m));
      if (matched.size() > 16) matched.erase(matched.begin());
    }
    // A server world sends a player to another of the game's worlds: the ticket for exactly that one counts.
    void onTransfer(const Conn &c, const V &v) {
      const auto to = str(v, "to");
      const auto info = ticketInfo(str(v, "ticket"));
      if (str(v, "t") != "transfer" || !worldId(to) || !info || refused(*info) || str(*info, "w") != to ||
          str(*info, "g") != str(c.entry->info, "g") || !info->get("sv"))
        return;
      add(str(v, "ticket"), *info, c.entry->origin, V{});
    }
    void inbound(const std::shared_ptr<Conn> &c, const std::string &text) {
      if (c->state != Conn::Open) return;
      const auto life = alive;
      const auto frame = parse(text);
      if (frame && frame->type == T::Object) {
        if (c->path.rfind("/room/", 0) == 0 && str(*frame, "t") == "welcome")
          if (const auto *rm = frame->get("room"); rm && rm->type == T::Object)
            if (const auto *o = rm->get("omc"); o && o->type == T::Object) {
              c->omcFps = static_cast<double>(o->integer("fps", 1, 1000).value_or(150));
              c->omcBps = static_cast<double>(o->integer("bps", 1024, 16 << 20).value_or(327680));
            }
        const auto meta = room(*c);
        if (meta) {
          ensureDirect();
          auto links = direct;
          links->frame(*meta, *frame);
        }
        if (!*life || c->state != Conn::Open) return;
        if (str(*frame, "kind") == "yg.direct" || (str(*frame, "t") == "msg" && obj(frame->get("d")) &&
                                                   str(*frame->get("d"), "kind") == "yg.direct"))
          return;
        if (c->path == "/match" && text.size() < 8192)
          onMatched(*c, *frame);
        if (c->windowMax && c->entry->info.get("sv") && text.size() < 8192 &&
            text.find("\"transfer\"") != std::string::npos)
          onTransfer(*c, *frame);
      }
      emit(Object().str("type", "net").num("conn", c->id).str("event", "message").str("data", text).text());
    }
    void closed(const std::shared_ptr<Conn> &c, int code, const std::string &reason, bool failed) {
      if (c->state == Conn::Closed) return;
      // A guest queue socket the rooms server refused for its clock: signed once more with the server's time.
      if (c->state == Conn::Connecting && c->entry->sign && c->path == "/match" && !c->resigned && c->refusedStatus == 401) {
        const auto body = parse(c->refusedBody);
        const auto time = body ? body->integer("time", 1, 999999999999LL) : std::nullopt;
        if (body && str(*body, "code") == "clock" && time) {
          c->resigned = true;
          c->refusedStatus = 0;
          c->refusedBody.clear();
          if (dial(c, c->entry->socket, *time)) return;
        }
      }
      const auto life = alive;
      const bool wasOpen = c->state == Conn::Open;
      recordEnded(*c, !failed);
      c->state = Conn::Closed;
      conns.erase(c->id);
      if (direct) {
        auto links = direct;
        links->closeRoom(c->id, code == 1006 && wasOpen);
      }
      if (!*life) return;
      if (failed) {
        const std::string message = wasOpen ? "The connection to YouGame's rooms server dropped."
                                            : "Couldn't reach YouGame's rooms server.";
        emit(Object()
                 .str("type", "net")
                 .num("conn", c->id)
                 .str("event", "error")
                 .str("code", "unreachable")
                 .str("message", message)
                 .text());
      }
      if (*life)
        emit(Object()
                 .str("type", "net")
                 .num("conn", c->id)
                 .str("event", "close")
                 .num("code", code)
                 .str("reason", reason)
                 .text());
    }
    template <class F> void queue(const std::shared_ptr<std::atomic<bool>> &life, F fn) {
      if (!*life) return;
      const auto weak = weak_from_this();
      try {
        loop.post([life, weak, fn = std::move(fn)] {
          if (!*life) return;
          if (auto s = weak.lock()) {
            try {
              fn(*s);
            } catch (...) {
            }
          }
        });
      } catch (...) {
      }
    }
    Answer open(const V &v) {
      std::shared_ptr<Entry> entry;
      for (const auto &e : tickets)
        if (e->ticket == str(v, "ticket")) {
          entry = e;
          break;
        }
      // The renewed ticket its queue's "matched" frame carried, for that room.
      if (!entry && !str(v, "ticket").empty())
        for (const auto &item : matched)
          if (item.second.ticket == str(v, "ticket") && item.first == item.second.entry->origin + "/" + str(v, "room"))
            entry = item.second.entry;
      if (!entry)
        return bad("netOpen takes a ticket from this game's own mpTicket answer "
                   "(or a world transfer) in this run.");
      auto path = entry->first;
      if (path.rfind("/watch/", 0) == 0 &&
          (v.get("room") || v.get("session") || v.get("pass") || v.get("name")))
        return bad("A watch ticket opens only its own match's watch stream: pass the ticket alone.");
      if (v.get("room")) {
        const auto code = str(v, "room");
        const auto *m = match(*entry, code);
        const bool permitted = m && m->until > loop.now() && m->key == searchKey(entry->info);
        if (!roomCode(code) || (entry->first != "/room/" + code && !(entry->first == "/match" && permitted)))
          return bad("That room isn't one this ticket opens.");
        path = "/room/" + code;
      }
      if (v.get("session")) {
        const auto session = str(v, "session");
        if (session.empty() || session.size() > 64 || path.rfind("/room/", 0) != 0 ||
            session.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") !=
                std::string::npos)
          return bad("session is a room session id: 1 to 64 ASCII letters, numbers, underscores or hyphens.");
      }
      if (v.get("pass") && (!typed(*v.get("pass"), 24) || path.rfind("/room/", 0) != 0))
        return bad("pass is a private room's code: at most 24 characters, for a room.");
      const bool world = path.rfind("/world/", 0) == 0;
      if (v.get("name") && (!typed(*v.get("name"), 40) || !world))
        return bad("name is a world display name: at most 40 characters, for a world.");
      if (conns.size() >= 4) return bad("A game may have at most 4 connections open at once.");
      const auto now = loop.now();
      opens = std::min(8.0, opens + std::max<int64_t>(0, now - opensAt) / 1000.0);
      opensAt = now;
      if (opens < 1)
        return Answer::bad("rate_opens", "A game may open at most 8 connections at once, "
                                         "then one a second.");
      --opens;
      std::string token = entry->ticket;
      const auto *m = entry->first == "/match" && v.get("room") ? match(*entry, str(v, "room")) : nullptr;
      if (m && !m->ticket.empty() && m->exp > *entry->info.num("exp") && m->exp * 1000 > now)
        token = m->ticket;
      // A guest's queue socket opens exactly as the site wrote it, accept=1 included, its upgrade signed.
      const bool signedSocket = entry->sign && path == "/match";
      const bool accept = v.flag("accept") == true || v.integer("accept", 1, 1) == 1; // older callers sent 1
      if (signedSocket && !accept) return bad("A guest queue search opens with accept=1.");
      auto url = signedSocket ? entry->socket : entry->origin + path + "?ticket=" + encoded(token);
      if (v.get("accept") && !signedSocket) {
        if (path != "/match" || !accept) return bad("accept=1 is for a queue search.");
        url += "&accept=1";
      }
      for (const char *key : {"session", "pass", "name"})
        if (!str(v, key).empty()) url += "&" + std::string(key) + "=" + encoded(str(v, key));
      auto c = std::make_shared<Conn>();
      c->id = next++;
      c->entry = entry;
      c->path = path;
      c->at = now;
      if (world) {
        c->windowMax = entry->info.get("sv") ? 108 : 54;
        if (!entry->info.get("sv")) c->maxOut = 32768;
      }
      const auto seats = entry->info.get("sv") && !world ? entry->info.num("k").value_or(0) : 0;
      if (seats > 50) c->perSecond = std::min(120.0, std::max(10.0, std::floor(2000 / seats)));
      c->messages = c->perSecond * 5;
      conns[c->id] = c;
      if (!dial(c, url, std::nullopt)) {
        c->state = Conn::Closed;
        conns.erase(c->id);
        return bad("Couldn't open the connection.");
      }
      return Answer::good(Object().num("conn", c->id).text());
    }
    // Connects `c` to `url`: signed when it is a guest's queue socket (serverTime after the server's clock refusal).
    bool dial(const std::shared_ptr<Conn> &c, const std::string &url, std::optional<int64_t> serverTime) {
      const auto weak = weak_from_this();
      const std::weak_ptr<Conn> weakConn = c;
      const auto life = alive;
      WsHandlers handlers;
      handlers.open = [weak, weakConn, life] {
        if (!*life) return;
        if (auto self = weak.lock())
          if (auto conn = weakConn.lock())
            self->queue(life, [conn](State &s) {
              if (conn->state != Conn::Connecting) return;
              conn->state = Conn::Open;
              s.recordOpened(*conn);
              s.emit(Object().str("type", "net").num("conn", conn->id).str("event", "open").text());
            });
      };
      handlers.message = [weak, weakConn, life](std::string text) {
        if (!*life) return;
        if (auto self = weak.lock())
          if (auto conn = weakConn.lock())
            self->queue(life, [conn, text = std::move(text)](State &s) { s.inbound(conn, text); });
      };
      handlers.close = [weak, weakConn, life](int code, std::string reason, bool failed) {
        if (!*life) return;
        if (auto self = weak.lock())
          if (auto conn = weakConn.lock())
            self->queue(life, [conn, code, reason = std::move(reason), failed](State &s) {
              s.closed(conn, code, reason, failed);
            });
      };
      const bool signedSocket = c->entry->sign && c->path == "/match";
      if (signedSocket)
        handlers.refused = [weak, weakConn, life](int status, std::string body) {
          if (!*life) return;
          if (auto self = weak.lock())
            if (auto conn = weakConn.lock())
              self->queue(life, [conn, status, body = std::move(body)](State &) {
                conn->refusedStatus = status;
                conn->refusedBody = body.substr(0, 4096);
              });
        };
      try {
        const size_t max = c->entry->info.get("sv") ? 65536 : 1048576;
        c->ws = signedSocket ? platform.connectWith(url, max, std::move(handlers), c->entry->sign(url, serverTime))
                             : platform.connect(url, max, std::move(handlers));
        return c->ws != nullptr;
      } catch (...) {
        return false;
      }
    }
    Answer refuse(const Conn &c, const std::string &code, const std::string &message, bool internal) {
      if (!internal)
        emit(Object()
                 .str("type", "net")
                 .num("conn", c.id)
                 .str("event", "error")
                 .str("code", code)
                 .str("message", message)
                 .text());
      return Answer::bad(code, message);
    }
    Answer missing(const V &v) const {
      const auto *id = v.get("conn");
      const auto name = !id ? "undefined" : id->type == T::String ? id->string : dump(*id);
      return bad("No connection " + name + " is open.");
    }
    Answer send(const V &v, bool internal = false) {
      const auto it = conns.find(idOf(v, "conn"));
      if (it == conns.end()) return missing(v);
      const auto c = it->second;
      if (!v.str("data"))
        return refuse(*c, "protocol", "data must be a string: connections carry text frames only.", internal);
      const auto data = str(v, "data");
      const bool maybeLeave = c->path.rfind("/room/", 0) == 0 && data.size() <= 16384 &&
                              data.find("\"leave\"") != std::string::npos;
      const auto isLeave = [&] {
        const auto value = parse(data);
        return value && str(*value, "t") == "leave";
      };
      if (maybeLeave && c->left && isLeave()) return Answer::good("null");
      if (c->state != Conn::Open)
        return refuse(*c, "not_open",
                      "Connection " + std::to_string(c->id) + " is not open" +
                          (c->state == Conn::Connecting ? " yet." : "."),
                      internal);
      if (data.size() > c->maxOut)
        return refuse(*c, "too_large",
                      "A message is at most " + std::to_string(c->maxOut) + " bytes here; this one is " + std::to_string(data.size()) +
                          ".",
                      internal);
      const auto now = loop.now();
      if (c->path.rfind("/room/", 0) == 0 && data.rfind("{\"t\":\"omc\"", 0) == 0) {
        if (c->omcAt < 0) c->omcAt = now, c->omcN = c->omcFps * 2, c->omcB = c->omcBps * 2;
        const double odt = std::max<int64_t>(0, now - c->omcAt) / 1000.0;
        c->omcAt = now;
        c->omcN = std::min(c->omcFps * 2, c->omcN + odt * c->omcFps);
        c->omcB = std::min(c->omcBps * 2, c->omcB + odt * c->omcBps);
        if (c->omcN < 1 || c->omcB < data.size()) return Answer::good("null");
        c->omcN -= 1;
        c->omcB -= data.size();
        bool sent = false;
        try {
          sent = c->ws && c->ws->send(data);
        } catch (...) {
        }
        if (!sent)
          return refuse(*c, "not_open", "Connection " + std::to_string(c->id) + " is not open.", internal);
        return Answer::good("null");
      }
      const double dt = std::max<int64_t>(0, now - c->at) / 1000.0;
      c->at = now;
      c->messages = std::min(c->perSecond * 5, c->messages + dt * c->perSecond);
      c->bytes = std::min(524288.0, c->bytes + dt * 262144);
      while (!c->window.empty() && now - c->window.front() >= 1000)
        c->window.pop_front();
      if (c->messages < 1 || (c->windowMax && c->window.size() >= c->windowMax))
        return refuse(*c, "rate_messages",
                      "At most " +
                          std::to_string(c->windowMax ? c->windowMax : static_cast<size_t>(c->perSecond)) +
                          " messages a second on this connection.",
                      internal);
      if (c->bytes < data.size())
        return refuse(*c, "rate_bytes", "At most 256 KB a second on a connection.", internal);
      --c->messages;
      c->bytes -= data.size();
      if (c->windowMax) c->window.push_back(now);
      const bool leaving = maybeLeave && isLeave();
      if (!internal && containsDirect(data))
        return refuse(*c, "protocol", "Direct signaling belongs to the YouGame app.", internal);
      bool sent = false;
      try {
        sent = c->ws && c->ws->send(data);
      } catch (...) {
      }
      if (!sent)
        return refuse(*c, "not_open", "Connection " + std::to_string(c->id) + " is not open.", internal);
      if (leaving) { c->left = true; recordEnded(*c); }
      return Answer::good("null");
    }
    void leave(const std::shared_ptr<Conn> &c) {
      recordEnded(*c);
      if (!c->left && c->state == Conn::Open && c->path.rfind("/room/", 0) == 0 && c->ws) {
        // Mark first so a synchronous callback cannot send a second leave.
        c->left = true;
        try {
          if (!c->ws->send("{\"t\":\"leave\"}")) c->left = false;
        } catch (...) {
          c->left = false;
        }
      }
    }
    Answer close(const V &v) {
      const auto it = conns.find(idOf(v, "conn"));
      if (it == conns.end()) return missing(v);
      const auto c = it->second;
      const auto code = v.get("code") ? v.integer("code", 1000, 4999) : std::optional<int64_t>(1000);
      if (!code || (*code != 1000 && *code < 3000)) return bad("code is 1000 or 3000 to 4999.");
      if (v.get("reason") && (!v.str("reason") || str(v, "reason").size() > 123))
        return bad("reason is at most 123 bytes.");
      if (c->state == Conn::Closing || c->state == Conn::Closed) return Answer::good("null");
      const auto life = alive;
      if (direct) {
        auto links = direct;
        links->closeRoom(c->id);
      }
      if (!*life) return Answer::good("null");
      leave(c);
      c->state = Conn::Closing;
      try {
        if (c->ws) c->ws->close(static_cast<int>(*code), str(v, "reason"));
      } catch (...) {
      }
      return Answer::good("null");
    }
    void request(const std::string &type, V v, Answered done) {
      lastMembers(v);
      if (ending) {
        answer(done, Answer::bad("ended", "The game ended."));
        return;
      }
      if (type == "directAttach" || type == "directOpen" || type == "directClose") {
        ensureDirect();
        auto links = direct;
        links->request(type, v, std::move(done));
        return;
      }
      Answer result;
      if (type == "netOpen")
        result = open(v);
      else if (type == "netSend")
        result = send(v);
      else if (type == "netClose")
        result = close(v);
      else
        result = bad("not a network request");
      answer(done, std::move(result));
    }
    void end() {
      if (ending) return;
      ending = true;
      *alive = false;
      if (direct) {
        auto links = std::move(direct);
        links->end();
      }
      auto old = std::move(conns);
      conns.clear();
      for (const auto &item : old) {
        const auto c = item.second;
        if (c->state != Conn::Closed && c->state != Conn::Closing) {
          emit(Object()
                   .str("type", "net")
                   .num("conn", c->id)
                   .str("event", "error")
                   .str("code", "ended")
                   .str("message", "The game ended.")
                   .text());
          leave(c);
          c->state = Conn::Closing;
          try {
            if (c->ws) c->ws->close(1001, "ended");
          } catch (...) {
          }
        }
        c->state = Conn::Closed;
        emit(Object()
                 .str("type", "net")
                 .num("conn", c->id)
                 .str("event", "close")
                 .num("code", 1001)
                 .str("reason", "ended")
                 .text());
      }
      tickets.clear();
      matched.clear();
      opens = 8;
      opensAt = loop.now();
      alive = std::make_shared<std::atomic<bool>>(true);
      ending = false;
    }
  };
  std::shared_ptr<State> state;
  Impl(Loop &l, Platform &p, std::function<void(const std::string &)> push)
      : state(std::make_shared<State>(l, p, std::move(push))) {}
};

Rooms::Rooms(Loop &l, Platform &p, std::function<void(const std::string &)> push)
    : impl_(std::make_unique<Impl>(l, p, std::move(push))) {}
Rooms::~Rooms() {
  try {
    auto s = impl_->state;
    s->end();
    *s->alive = false;
  } catch (...) {
  }
}
std::string Rooms::hello() const {
  return Object()
      .num("version", 1)
      .str("mode", "internet")
      .raw("direct", Links::hello())
      .raw("limits",
           "{\"maxConnections\":4,\"opensPerSecond\":1,\"openBurst\":8,\"maxMessageBytes\":16384,"
           "\"maxWorldMessageBytes\":32768,\"maxServerInboundBytes\":65536,\"maxRelayInboundBytes\":1048576,"
           "\"messagesPerSecond\":120,\"bytesPerSecond\":262144}")
      .text();
}
void Rooms::remember(const V &v) {
  auto s = impl_->state;
  s->remember(v);
}
std::string Rooms::guest(const std::string &socket, Signer sign) {
  auto s = impl_->state;
  try {
    return s->guest(socket, std::move(sign));
  } catch (...) {
    return "";
  }
}
void Rooms::relayOnly(bool on) {
  auto s = impl_->state;
  s->relayOnly = on;
  if (s->direct) s->direct->relayOnly(on);
}
void Rooms::request(const std::string &type, const V &v, Answered done) {
  auto s = impl_->state;
  try {
    s->request(type, v, done);
  } catch (...) {
    answer(done, Answer::bad("failed", "Couldn't complete the network request."));
  }
}
void Rooms::end() {
  auto s = impl_->state;
  s->end();
}

RecordRoom Rooms::recordRoom() const { return impl_->state->recordRoom(); }
} // namespace ygonline
