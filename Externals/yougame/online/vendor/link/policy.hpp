// What the helper lets libjuice see and say (docs/NATIVE_NET_DIRECT.md, "Candidate policy"):
// candidates in both directions, ICE descriptions, and the ticket's ICE servers.
//
// LAN is per link, attested by rooms through the app. Private sends require an exact remote
// candidate endpoint; no peer-reflexive private destination can grant itself permission.
#pragma once
#include <array>
#include <optional>
#include <vector>
#include <cstdint>
#include <string>
#include <string_view>

#include "json.hpp"

namespace yglink {
using Ipv4 = std::array<uint8_t, 4>;
enum class CandidateType { Host, Srflx, Relay };
struct Candidate {
  std::string foundation;
  uint32_t priority = 0;
  Ipv4 ip{};
  std::array<uint8_t, 16> ip6{};
  bool v6 = false;
  uint16_t port = 0;
  CandidateType type = CandidateType::Host;
};
bool private_address(const Candidate& c);
bool same_endpoint(const Candidate& a, const Candidate& b);
bool send_target_allowed(const Candidate& target, bool lanAllowed, bool relayOnly, bool loopback, const std::vector<Candidate>& peer);
const char* type_name(CandidateType type);

bool parse_ipv4(std::string_view text, Ipv4* out);  // dotted quad, no leading zeros
std::string ipv4_text(const Ipv4& ip);
enum class AddressClass { Public, Private, Loopback, Reserved };
AddressClass classify(const Ipv4& ip);

// Syntax only: `[a=]candidate:<foundation> 1 udp <priority> <numeric-address> <port> typ host|srflx|relay`,
// with any extension tokens ignored (they are never passed on).
bool parse_candidate(std::string_view line, Candidate* out);
// The mandatory fields only (no raddr/rport: a related address can expose the player's IP even on
// a relay candidate).
std::string format_candidate(const Candidate& c);

// Default: public IPv4, routed non-virtual host only (nullopt: none), and at most 8.
// LAN flag: also private host candidates in RFC1918/100.64/10/fc00::/7/fe80::/10.
// Relay-only overrides LAN; emit mandatory fields only.
// `testAlias` (test builds): only 127.0.0.1, advertised as 198.18.0.1.
std::vector<std::string> local_candidates(const std::vector<std::string>& gathered, bool relayOnly,
                                          const std::optional<Ipv4>& host, bool testAlias, bool lanAllowed = false);

enum class Verdict { Ok, Syntax, Port, Address, Private, NotRelay };
const char* verdict_name(Verdict v);
// A remote candidate from signaling, checked before libjuice sees it. `loopback`: test builds
// only, allows exactly 127.0.0.1.
Verdict remote_verdict(const Candidate& c, bool relayOnly, bool loopback, bool lanAllowed = false);

// The ICE lines of a description: exactly one ufrag (4-256 ice-chars) and one pwd (22-256), plus
// only ice-options and end-of-candidates. Candidates are never accepted in a description.
bool parse_description(std::string_view text, std::string* ufrag, std::string* pwd);
std::string description_text(const std::string& ufrag, const std::string& pwd);

// The ticket's `ice` ([{urls, username?, credential?}], or one such object): the first stun: URL
// and the first UDP turn: URL with credentials (port 3478 preferred, then 53). Never turns: or TCP.
// Without a STUN entry: stun.cloudflare.com:3478. `loopback` (test builds): only 127.0.0.1
// servers and no default STUN, so a test helper never contacts anything off the machine.
struct IceServers {
  std::string stunHost = "stun.cloudflare.com";
  uint16_t stunPort = 3478;
  std::string turnHost;  // empty: no TURN
  uint16_t turnPort = 3478;
  std::string turnUser, turnPass;
};
IceServers parse_ice(const json::Value* ice, bool loopback);
}  // namespace yglink
