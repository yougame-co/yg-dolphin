#include "policy.hpp"

#include <algorithm>
#include <vector>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

namespace yglink {
namespace {
std::vector<std::string_view> split(std::string_view s) {
  std::vector<std::string_view> out;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && s[i] == ' ') ++i;
    const size_t start = i;
    while (i < s.size() && s[i] != ' ') ++i;
    if (i > start) out.push_back(s.substr(start, i - start));
  }
  return out;
}
bool digits(std::string_view s, size_t max) {
  if (s.empty() || s.size() > max) return false;
  for (char c : s)
    if (c < '0' || c > '9') return false;
  return true;
}
uint64_t number(std::string_view s) {
  uint64_t v = 0;
  for (char c : s) v = v * 10 + uint64_t(c - '0');
  return v;
}
bool ice_chars(std::string_view s, size_t min, size_t max) {
  if (s.size() < min || s.size() > max) return false;
  for (char c : s)
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '/'))
      return false;
  return true;
}
bool lower_equal(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    char c = a[i];
    if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    if (c != b[i]) return false;
  }
  return true;
}
}  // namespace

const char* type_name(CandidateType type) {
  switch (type) {
    case CandidateType::Host: return "host";
    case CandidateType::Srflx: return "srflx";
    case CandidateType::Relay: return "relay";
  }
  return "?";
}

bool parse_ipv4(std::string_view text, Ipv4* out) {
  int part = 0;
  size_t i = 0;
  while (part < 4) {
    const size_t start = i;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') ++i;
    const std::string_view n = text.substr(start, i - start);
    if (n.empty() || n.size() > 3 || (n.size() > 1 && n[0] == '0') || number(n) > 255) return false;
    (*out)[part++] = uint8_t(number(n));
    if (part < 4) {
      if (i >= text.size() || text[i] != '.') return false;
      ++i;
    }
  }
  return i == text.size();
}

std::string ipv4_text(const Ipv4& ip) {
  return std::to_string(ip[0]) + "." + std::to_string(ip[1]) + "." + std::to_string(ip[2]) + "." + std::to_string(ip[3]);
}

AddressClass classify(const Ipv4& ip) {
  const uint8_t a = ip[0], b = ip[1], c = ip[2];
  if (a == 127) return AddressClass::Loopback;
  if (a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168) || (a == 100 && b >= 64 && b <= 127))
    return AddressClass::Private;
  if (a == 0 || a >= 224 || (a == 169 && b == 254) || (a == 192 && b == 0 && (c == 0 || c == 2)) ||
      (a == 192 && b == 88 && c == 99) || (a == 198 && (b == 18 || b == 19)) || (a == 198 && b == 51 && c == 100) ||
      (a == 203 && b == 0 && c == 113) || ip[3] == 255)
    return AddressClass::Reserved;  // also x.x.x.255 (P1's broadcast filter, kept in step)
  return AddressClass::Public;
}

bool private_address(const Candidate& c) {
  return c.v6 ? (c.ip6[0] & 0xfe) == 0xfc || (c.ip6[0] == 0xfe && (c.ip6[1] & 0xc0) == 0x80)
              : classify(c.ip) == AddressClass::Private;
}
bool same_endpoint(const Candidate& a, const Candidate& b) {
  return a.v6 == b.v6 && a.port == b.port && (a.v6 ? a.ip6 == b.ip6 : a.ip == b.ip);
}
bool send_target_allowed(const Candidate& target, bool lanAllowed, bool relayOnly, bool loopback,
                         const std::vector<Candidate>& peer) {
  if (remote_verdict(target, false, loopback, lanAllowed && !relayOnly) != Verdict::Ok) return false;
  if (!private_address(target)) return true;
  return lanAllowed && !relayOnly && std::any_of(peer.begin(), peer.end(), [&](const Candidate& c) { return same_endpoint(c, target); });
}

bool parse_candidate(std::string_view line, Candidate* out) {
  if (line.size() > 256) return false;
  for (char c : line)
    if (c == '\r' || c == '\n' || c == '\0' || c == '\t') return false;
  if (line.substr(0, 2) == "a=") line.remove_prefix(2);
  if (line.substr(0, 10) != "candidate:") return false;
  line.remove_prefix(10);
  const auto f = split(line);
  if (f.size() < 8 || !ice_chars(f[0], 1, 32) || f[1] != "1" || !lower_equal(f[2], "udp") || !digits(f[3], 10) ||
      number(f[3]) > 0xFFFFFFFFu || !digits(f[5], 5) || number(f[5]) > 65535 ||
      f[6] != "typ")
    return false;
  out->v6 = false;
  if (!parse_ipv4(f[4], &out->ip)) {
    // IPv6 stays disabled for public candidates, as before; only the approved LAN ranges.
    const std::string address(f[4]);
    if (address.find('%') != std::string::npos || inet_pton(AF_INET6, address.c_str(), out->ip6.data()) != 1) return false;
    out->v6 = true;
    if (!private_address(*out)) return false;
  }
  if (f[7] == "host") out->type = CandidateType::Host;
  else if (f[7] == "srflx") out->type = CandidateType::Srflx;
  else if (f[7] == "relay") out->type = CandidateType::Relay;
  else return false;
  out->foundation = std::string(f[0]);
  out->priority = uint32_t(number(f[3]));
  out->port = uint16_t(number(f[5]));
  return true;
}

std::string format_candidate(const Candidate& c) {
  char v6[INET6_ADDRSTRLEN]{};
  if (c.v6) inet_ntop(AF_INET6, c.ip6.data(), v6, sizeof v6);
  return "candidate:" + c.foundation + " 1 UDP " + std::to_string(c.priority) + " " + (c.v6 ? std::string(v6) : ipv4_text(c.ip)) + " " +
         std::to_string(c.port) + " typ " + type_name(c.type);
}

std::vector<std::string> local_candidates(const std::vector<std::string>& gathered, bool relayOnly,
                                          const std::optional<Ipv4>& host, bool testAlias, bool lanAllowed) {
  std::vector<std::string> out;
  for (const std::string& sdp : gathered) {
    Candidate c;
    if (!parse_candidate(sdp, &c)) continue;  // nonnumeric or unapproved IPv6
    if (relayOnly && c.type != CandidateType::Relay) continue;
    if (testAlias) {
      if (c.v6 || c.ip != Ipv4{127, 0, 0, 1}) continue;
      c.ip = Ipv4{198, 18, 0, 1};
    } else {
      if (private_address(c)) {
        if (!lanAllowed || relayOnly || c.type != CandidateType::Host || c.port < 1024 || (!c.v6 && c.ip[3] == 255)) continue;
      } else {
        if (c.v6 || classify(c.ip) != AddressClass::Public) continue;
        if (c.type == CandidateType::Host && (!host || *host != c.ip)) continue;
      }
    }
    const std::string line = format_candidate(c);
    if (out.size() < 8 && std::find(out.begin(), out.end(), line) == out.end()) out.push_back(line);
  }
  return out;
}

const char* verdict_name(Verdict v) {
  switch (v) {
    case Verdict::Ok: return "ok";
    case Verdict::Syntax: return "syntax";
    case Verdict::Port: return "port";
    case Verdict::Address: return "address";
    case Verdict::Private: return "private";
    case Verdict::NotRelay: return "not_relay";
  }
  return "?";
}

Verdict remote_verdict(const Candidate& c, bool relayOnly, bool loopback, bool lanAllowed) {
  if (c.port < 1024) return Verdict::Port;
  const AddressClass k = c.v6 ? (private_address(c) ? AddressClass::Private : AddressClass::Reserved) : classify(c.ip);
  const bool testLoopback = loopback && c.ip == Ipv4{127, 0, 0, 1};
  if (k == AddressClass::Private && (!lanAllowed || relayOnly)) return Verdict::Private;
  if (!c.v6 && c.ip[3] == 255) return Verdict::Address;
  if ((k == AddressClass::Loopback && !testLoopback) || k == AddressClass::Reserved) return Verdict::Address;
  if (relayOnly && c.type != CandidateType::Relay) return Verdict::NotRelay;
  return Verdict::Ok;
}

bool parse_description(std::string_view text, std::string* ufrag, std::string* pwd) {
  if (text.size() > 2048) return false;
  int ufrags = 0, pwds = 0;
  size_t i = 0;
  while (i < text.size()) {
    size_t end = text.find('\n', i);
    if (end == std::string_view::npos) end = text.size();
    std::string_view line = text.substr(i, end - i);
    i = end + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty()) continue;
    if (line.substr(0, 12) == "a=ice-ufrag:") {
      if (!ice_chars(line.substr(12), 4, 256) || ufrags++) return false;
      *ufrag = std::string(line.substr(12));
    } else if (line.substr(0, 10) == "a=ice-pwd:") {
      if (!ice_chars(line.substr(10), 22, 256) || pwds++) return false;
      *pwd = std::string(line.substr(10));
    } else if (line.substr(0, 14) == "a=ice-options:") {
      for (char c : line.substr(14))
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == ' ' || c == '-')) return false;
    } else if (line != "a=end-of-candidates") {
      return false;
    }
  }
  return ufrags == 1 && pwds == 1;
}

std::string description_text(const std::string& ufrag, const std::string& pwd) {
  return "a=ice-ufrag:" + ufrag + "\r\na=ice-pwd:" + pwd + "\r\na=ice-options:trickle\r\n";
}

namespace {
bool server_host(std::string_view host, bool loopback) {
  if (host.empty() || host.size() > 253) return false;
  Ipv4 ip;
  if (loopback) return parse_ipv4(host, &ip) && ip == Ipv4{127, 0, 0, 1};
  if (parse_ipv4(host, &ip)) return classify(ip) == AddressClass::Public;
  bool letter = false;
  for (char c : host) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) letter = true;
    else if (!((c >= '0' && c <= '9') || c == '-' || c == '.')) return false;
  }
  return letter && host.front() != '.' && host.front() != '-' && host.back() != '.';
}
// "stun:host[:port]" / "turn:host[:port][?transport=udp]". false for anything else.
bool server_url(std::string_view url, const char* scheme, std::string* host, uint16_t* port) {
  const std::string_view s = scheme;
  if (url.substr(0, s.size()) != s) return false;
  url.remove_prefix(s.size());
  const size_t q = url.find('?');
  if (q != std::string_view::npos) {
    if (url.substr(q + 1) != "transport=udp") return false;
    url = url.substr(0, q);
  }
  const size_t colon = url.rfind(':');
  std::string_view h = url;
  *port = 3478;
  if (colon != std::string_view::npos) {
    h = url.substr(0, colon);
    const std::string_view p = url.substr(colon + 1);
    if (!digits(p, 5) || number(p) == 0 || number(p) > 65535) return false;
    *port = uint16_t(number(p));
  }
  *host = std::string(h);
  return true;
}
}  // namespace

IceServers parse_ice(const json::Value* ice, bool loopback) {
  IceServers out;
  // Test builds never leave the machine: no default STUN, and only 127.0.0.1 servers (below).
  if (loopback) out.stunHost.clear();
  if (!ice) return out;
  std::vector<const json::Value*> servers;
  if (ice->type == json::Value::Type::Array) {
    for (const auto& v : ice->array) servers.push_back(&v);
  } else if (ice->type == json::Value::Type::Object) {
    servers.push_back(ice);
  }
  bool stun = false;
  int bestTurn = -1;  // 0: port 3478, 1: port 53, 2: other
  if (servers.size() > 16) servers.resize(16);
  for (const json::Value* server : servers) {
    if (server->type != json::Value::Type::Object) continue;
    std::vector<std::string> urls;
    if (const auto u = server->str("urls")) urls.push_back(*u);
    else if (const json::Value* list = server->get("urls"); list && list->type == json::Value::Type::Array)
      for (const auto& item : list->array)
        if (item.type == json::Value::Type::String && urls.size() < 8) urls.push_back(item.string);
    const auto user = server->str("username"), pass = server->str("credential");
    for (const std::string& url : urls) {
      std::string host;
      uint16_t port;
      if (!stun && server_url(url, "stun:", &host, &port) && server_host(host, loopback)) {
        stun = true;
        out.stunHost = host;
        out.stunPort = port;
      } else if (server_url(url, "turn:", &host, &port) && server_host(host, loopback) && user && pass &&
                 !user->empty() && !pass->empty() && user->size() <= 256 && pass->size() <= 256) {
        const int rank = port == 3478 ? 0 : port == 53 ? 1 : 2;
        if (bestTurn < 0 || rank < bestTurn) {
          bestTurn = rank;
          out.turnHost = host;
          out.turnPort = port;
          out.turnUser = *user;
          out.turnPass = *pass;
        }
      }
    }
  }
  return out;
}
}  // namespace yglink
