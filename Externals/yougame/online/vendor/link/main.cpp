// yougame-links: the data plane of a native game's direct links (docs/NATIVE_NET_DIRECT.md).
//
//   POSIX: yougame-links --section-fd N --wait-fd N --wake-fd N [--relay-only 0|1]
//   --dir is accepted only by yougame-links-test (legacy test fixtures).
//
// The app (desktop/src/direct-helper.ts) sends one JSON command per line on stdin and reads one
// answer or event per line on stdout. Nothing else is ever written to stdout, and stderr carries
// only fixed text: no address, port, candidate, credential, key or packet is ever printed.
//
// Threads:
//   reader    stdin lines -> command queue
//   resolver  Windows only: ICE server names -> IPv4 (cached). POSIX accepts literals only.
//   pump      commands, the game's out ring -> sealed UDP, timers, events; the only thread that
//             creates, configures or destroys libjuice agents
//   libjuice  one poll thread for every agent: sealed UDP -> the game's in ring (callbacks)
// Lock rule: `Helper::m` guards the link table and every link's state; it is never held across a
// libjuice call (libjuice calls back with its own lock held, and callbacks take `m`).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <fcntl.h>
#include <io.h>
#include <sddl.h>
#else
#include <arpa/inet.h>
#include <climits>
#include <cerrno>
#include <netdb.h>
#include <pthread.h>
#include <sys/socket.h>
#endif

#include <juice/juice.h>
#include <monocypher.h>

#ifdef YG_LINK_EMBED
#include "embed.hpp"
#endif

#include "caps.hpp"
#include "channel.hpp"
#include "json.hpp"
#include "netinfo.hpp"
#include "policy.hpp"
#include "ring.hpp"
#include "wire.hpp"
#include "timing.hpp"

#ifndef YG_LINK_TEST
#define YG_LINK_TEST 0
#endif

namespace yglink {
bool random_bytes(void* out, size_t size);
}

using namespace yglink;
namespace sec = yglink::section;

namespace {
constexpr int64_t MS = 1'000'000;
constexpr int64_t OFFER_LIMIT = 4000 * MS;     // resolve + gather, then answer with what there is
constexpr int64_t RESOLVE_LIMIT = 1500 * MS;
constexpr int64_t CONFIRM_EVERY = 100 * MS;
constexpr int64_t PATH_EVERY = 500 * MS;
constexpr int64_t PING_EVERY = 1000 * MS;
constexpr int64_t ALIVE_EVERY = 1000 * MS;
constexpr int64_t STATS_EVERY = 2000 * MS;
constexpr int64_t UP_EVENT_WAIT = 250 * MS;    // for a first RTT sample
constexpr int64_t LOST_AFTER = 10000 * MS;     // no valid packet
constexpr int64_t NO_PATH_AFTER = 5000 * MS;   // let the app retry with TURN
constexpr int64_t PROBE_LIMIT = 10000 * MS;    // ICE checks before proof
constexpr int64_t TURN_ALLOCATE_LIMIT = 5000 * MS; // includes retry DNS, agent creation + allocation
constexpr int64_t TURN_CHECK_LIMIT = 5000 * MS;    // from first successful allocation to sealed proof
constexpr int64_t SETUP_LIMIT = 20000 * MS;        // absolute cap; retries never restart it
constexpr int64_t RING_STALL = 5000 * MS;      // in ring full this long: game_not_reading
constexpr int64_t PERF_EVERY = 10000 * MS;     // the timing line (`perf`), only while datagrams moved
constexpr int MAX_LINKS = 3, MAX_REMOTE = 8, MAX_REMOTE_SEEN = 16;
constexpr int SPURIOUS_PER_SECOND = 2000;
constexpr bool TEST = YG_LINK_TEST != 0;
// Test builds: loopback, advertised as a benchmarking address the app's filter accepts.
const Ipv4 LOOPBACK{127, 0, 0, 1}, TEST_ALIAS{198, 18, 0, 1};

// Both data-path threads run at normal priority. A hostile game or sender must not gain
// scheduler priority by keeping the ring or socket continuously readable.
int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string ice_string(size_t size) {
  static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out(size, 'A');
  uint8_t bytes[64];
  if (size > sizeof bytes || !random_bytes(bytes, size)) return {};
  for (size_t i = 0; i < size; ++i) out[i] = alphabet[bytes[i] & 63];
  return out;
}

// ---- Output: answers and events, one JSON object per line ----
#ifndef YG_LINK_EMBED
std::mutex out_mutex;
void emit(const std::string& line) {
  std::lock_guard lock(out_mutex);
  std::fwrite(line.data(), 1, line.size(), stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
}
#endif
std::string answer_error(int64_t id, const char* code) {
  return "{\"re\":" + std::to_string(id) + ",\"ok\":false,\"code\":\"" + code + "\"}";
}

// ---- Resolver ----
#if defined(_WIN32) || defined(YG_LINK_EMBED)
class Resolver {
public:
  // Non-blocking: the address once known, nullopt while pending. `failed` when it cannot resolve.
  std::optional<Ipv4> lookup(const std::string& host, bool* failed) {
    *failed = false;
    Ipv4 ip;
    if (parse_ipv4(host, &ip)) return ip;
    std::lock_guard lock(m_);
    const int64_t now = now_ns();
    if (auto it = cache_.find(host); it != cache_.end() && now - it->second.at < resolver_ttl(it->second.ok)) {
      if (!it->second.ok) *failed = true;
      return it->second.ok ? std::optional<Ipv4>(it->second.ip) : std::nullopt;
    }
    if (std::find(queue_.begin(), queue_.end(), host) == queue_.end() && queue_.size() < 8) {
      queue_.push_back(host);
      cv_.notify_one();
    }
    if (!started_) {
      started_ = true;
      std::thread([this] {
#ifdef YG_LINK_EMBED
        try { run(); } catch (...) {}
#else
        run();
#endif
      }).detach();  // getaddrinfo can block past shutdown
    }
    return std::nullopt;
  }

private:
  struct Entry { bool ok = false; Ipv4 ip{}; int64_t at = 0; };
  void run() {
    for (;;) {
      std::string host;
      {
        std::unique_lock lock(m_);
        cv_.wait(lock, [this] { return !queue_.empty(); });
        host = queue_.front();
      }
      Entry e;
      addrinfo hints{};
      hints.ai_family = AF_INET;
      hints.ai_socktype = SOCK_DGRAM;
      addrinfo* result = nullptr;
      if (getaddrinfo(host.c_str(), nullptr, &hints, &result) == 0) {
        for (addrinfo* ai = result; ai; ai = ai->ai_next)
          if (ai->ai_family == AF_INET) {
            std::memcpy(e.ip.data(), &reinterpret_cast<const sockaddr_in*>(ai->ai_addr)->sin_addr, 4);
            e.ok = classify(e.ip) == AddressClass::Public || (TEST && e.ip == LOOPBACK);
            break;
          }
        freeaddrinfo(result);
      }
      e.at = now_ns();
      std::lock_guard lock(m_);
      cache_[host] = e;
      queue_.pop_front();
    }
  }
  std::mutex m_;
  std::condition_variable cv_;
  std::deque<std::string> queue_;
  std::map<std::string, Entry> cache_;
  bool started_ = false;
};

#else
class Resolver {
public:
  std::optional<Ipv4> lookup(const std::string& host, bool* failed) {
    Ipv4 ip{};
    *failed = !parse_ipv4(host, &ip);
    return *failed ? std::nullopt : std::optional<Ipv4>(ip);
  }
};
#endif

struct Helper;
// libjuice's user pointer: which link and which of its agents (a replaced agent's late callbacks
// see a different generation and do nothing). Freed only after juice_destroy returns.
struct AgentContext {
  Helper* helper;
  uint16_t link;
  uint64_t generation;
};

struct Link {
  uint16_t id = 0;
  int slot = 0;  // header slot 0..2
  uint16_t localSeat = 0, peerSeat = 0;
  bool controlling = false;
  bool lanAllowed = false;
  bool relayOnly = false, turn = false;  // sticky: once true, true for the link's life
  IceServers ice;
  KeyPair pair;
  bool secretLive = false;
  std::string ufrag, pwd;  // this side's ICE credentials, the same for every agent of the link

  // The current agent.
  juice_agent_t* agent = nullptr;
  AgentContext* context = nullptr;
  uint64_t generation = 0;
  bool agentRelayOnly = false, agentTurn = false;
  int agentState = JUICE_STATE_DISCONNECTED;
  bool stateChanged = false, gathered = false, gatherReported = false;
  std::vector<std::string> localCandidates;
  unsigned localHost = 0, localSrflx = 0, localRelay = 0;
  // 0: not attempted, 1: pending, 200: allocated, -1: gathering failed/timed out,
  // otherwise a terminal TURN error code (401/438 challenges are not failures).
  int turnAllocation = 0;
  bool relayV6 = false;
  bool wantAgent = false;
  int64_t wantSince = 0;
  bool remoteOnAgent = false, remoteDoneOnAgent = false;
  size_t remoteAdded = 0;
  int64_t agentHandshake = 0;
  int64_t openedAt = 0, turnStarted = 0, turnAllocatedAt = 0;
  bool noPathSent = false;
  uint64_t pairEpoch = 0, provenPair = 0;
  int64_t lastPathCheck = 0;

  int64_t offerId = -1, offerDeadline = 0;

  // The peer.
  bool haveRemote = false, remoteDone = false;
  std::string remoteUfrag, remotePwd;
  std::vector<Candidate> remote;
  int remoteSeen = 0, remotePrivate = 0;
  std::vector<std::string> advertisedPrivate;

  // Keys (only ever here).
  bool keyed = false;
  Key tx{}, rx{};
  uint8_t binding[32] = {};
  uint64_t txCounter = 0;
  ReplayWindow window;
  PongReplies pongReplies;

  bool proven = false, up = false, upEmitted = false, byeReceived = false;
  uint8_t byeWhy = BYE_LEFT;  // the sealed reason byte of the peer's bye (older helpers send none)
  int64_t provenAt = 0, lastValid = 0, firstHandshake = 0, lastConfirm = 0, lastPing = 0;
  int64_t lastAlive = 0, lastStats = 0;
  bool validSinceAlive = false;
  bool relayPath = false;
  std::string path, reportedPath;
  std::vector<int64_t> rtt;  // ns, the last 32
  size_t rttNext = 0;
  uint64_t inDatagrams = 0, outDatagrams = 0, inBytes = 0, outBytes = 0;
  uint64_t offPair = 0;  // sealed packets taken from a pair this side had not selected
  int64_t pairSince = 0;  // when the current selection began (onPair)
  uint64_t drops[sec::DROP_REASONS] = {};
};

struct Command {
  json::Value v;
};

bool setup_expired(const Link& l, int64_t now) {
  if (l.openedAt && now - l.openedAt >= SETUP_LIMIT) return true;
  if (l.turnStarted)
    return l.turnAllocatedAt ? now - l.turnAllocatedAt >= TURN_CHECK_LIMIT :
                               now - l.turnStarted >= TURN_ALLOCATE_LIMIT;
  return l.firstHandshake && now - l.firstHandshake >= PROBE_LIMIT;
}

struct Helper {
#ifdef YG_LINK_EMBED
  std::recursive_mutex outputMutex;
  std::function<void(std::string)> output;
  void emit(const std::string& line) noexcept {
    try {
      std::lock_guard lock(outputMutex);
      auto callback = output;
      if (callback) callback(line);
    } catch (...) {}
  }
#endif
  long pid = 0;
#ifndef _WIN32
  uint16_t udpPortBase = 0; // app-selected peer port per header slot (base + slot)
#endif
  bool localRelayOnly = false;
  std::string dir;
#ifdef YG_LINK_EMBED
  std::unique_ptr<Channel> channelOwner = std::make_unique<Channel>();
  Channel& channel = *channelOwner;
#ifdef _WIN32
  uint64_t ownedHandles[3] = {};
#endif
#else
  Channel channel;
#endif
  Resolver resolver;

  std::mutex m;
  std::map<uint16_t, std::shared_ptr<Link>> links;
  bool attached = false, channelClosed = false;
  sec::Reader out;
  sec::Writer in;
  Budget outBudget, inBudget, wireIn, wireOut;
  uint32_t published[sec::DROP_REASONS] = {};
  int64_t stallSince = 0;
  // Where game datagrams wait, per PERF_EVERY window (a 10-29 ranked match: helper RTT 95 ms, game
  // ping 592 ms). In ring: when each slot was pushed, and its age when the game's read count passed it
  // (sampled on each push and pump pass, so an age is late by at most one pass). Under `m`, except the
  // pump-only fields (outBatchMax, pumpGapMax, sendWaitMax, lastPass).
  struct Perf {
    int64_t since = 0, lastPass = 0, pumpGapMax = 0, sendWaitMax = 0, ageMaxUs = 0;
    uint32_t in = 0, out = 0, depthMax = 0, outBatchMax = 0, seen = 0;
    int64_t pushedAt[sec::SLOTS] = {};
    std::vector<int32_t> agesUs;
  } perf;
  int64_t spuriousWindow = 0;
  int spurious = 0;
  int64_t pollUntil = 0;
  uint32_t drained = 0;  // pump only: datagrams the last drain() took from the out ring

  std::mutex commandsMutex;
  std::deque<json::Value> commands;
  bool stopping = false;
#ifdef YG_LINK_EMBED
  bool stopRequested = false;
#endif

  // ---- under m ----
  void drop(Link* l, int reason) {
    if (l) ++l->drops[reason];
    if (attached) channel.store32(sec::OFF_DROPPED + 4 * reason, ++published[reason]);
  }
  void headerState(const Link& l, uint8_t state) {
    if (attached) channel.store8(sec::OFF_LINK_STATE + l.slot, state);
  }
  Link* find(uint16_t id) {
    auto it = links.find(id);
    return it == links.end() ? nullptr : it->second.get();
  }
  Link* current(const AgentContext* c) {
    Link* l = find(c->link);
    return l && l->generation == c->generation ? l : nullptr;
  }
  // A sealed control or data packet into `out` (MAX_SEALED bytes), charged to the outbound budget.
  size_t sealFor(Link& l, Kind kind, const uint8_t* payload, size_t size, uint8_t* outBuf, int64_t now) {
    if (!l.keyed || l.txCounter == UINT64_MAX) return 0;
    if (!outBudget.take(now, charged_game(size, l.relayPath))) {
      drop(&l, sec::RATE);
      return 0;
    }
    return seal(l.tx, Header{kind, l.localSeat, ++l.txCounter}, payload, size, outBuf);
  }
  // The game's read count moved: the age of every slot it passed. Holds `m`.
  void perfConsumed(int64_t now) {
    uint32_t tail = 0;
    if (channel.consumed(in, &tail)) perfPassed(tail, now);
  }
  void perfPassed(uint32_t tail, int64_t now) {
    // Never trusted, timing only: a read count past what was pushed (or that ran backwards) is not timed.
    const uint32_t passed = tail - perf.seen;
    if (passed > sec::SLOTS || passed > in.head - perf.seen) { perf.seen = tail; return; }
    if (perf.agesUs.capacity() < 4096) perf.agesUs.reserve(4096);
    for (; perf.seen != tail; ++perf.seen) {
      const int64_t us = std::min<int64_t>((now - perf.pushedAt[perf.seen % sec::SLOTS]) / 1000, INT32_MAX);
      perf.ageMaxUs = std::max(perf.ageMaxUs, us);  // beyond the percentile sample cap too
      if (perf.agesUs.size() < 4096) perf.agesUs.push_back(int32_t(us));
    }
    const uint32_t depth = in.head - tail;
    if (depth <= sec::SLOTS) perf.depthMax = std::max(perf.depthMax, depth);
  }
  // One line per window with traffic; numbers only. Holds `m`.
  void perfLine(int64_t now, std::vector<std::string>& events) {
    if (!perf.since) perf.since = now;
    if (now - perf.since < PERF_EVERY) return;
    if (perf.in || perf.out) {
      std::sort(perf.agesUs.begin(), perf.agesUs.end());
      auto pct = [&](double q) { return perf.agesUs.empty() ? 0.0 : perf.agesUs[size_t(double(perf.agesUs.size() - 1) * q)] / 1000.0; };
      char line[384];
      std::snprintf(line, sizeof line,
          "{\"event\":\"perf\",\"link\":0,\"windowMs\":%lld,\"in\":%u,\"out\":%u,\"inDepthMax\":%u,"
          "\"inAgeP50Ms\":%.1f,\"inAgeP99Ms\":%.1f,\"inAgeMaxMs\":%.1f,\"outBatchMax\":%u,\"pumpGapMaxMs\":%.1f,\"sendWaitMaxMs\":%.1f}",
          (long long)((now - perf.since) / MS), perf.in, perf.out, perf.depthMax, pct(0.5), pct(0.99),
          double(perf.ageMaxUs) / 1000.0, perf.outBatchMax, double(perf.pumpGapMax) / 1e6,
          double(perf.sendWaitMax) / 1e6);
      events.push_back(line);
    }
    perf.since = now;
    perf.in = perf.out = perf.depthMax = perf.outBatchMax = 0;
    perf.pumpGapMax = perf.sendWaitMax = perf.ageMaxUs = 0;
    perf.agesUs.clear();
  }

  std::string stats(const Link& l) const {
    std::vector<int64_t> r(l.rtt);
    std::sort(r.begin(), r.end());
    auto pct = [&](double p) { return r.empty() ? 0.0 : double(r[size_t(double(r.size() - 1) * p)]) / 1e6; };
    char rtt[64];
    std::snprintf(rtt, sizeof rtt, "\"rttP50Ms\":%.3f,\"rttP95Ms\":%.3f", pct(0.5), pct(0.95));
    std::string s = "{\"event\":\"stats\",\"link\":" + std::to_string(l.id) + ",\"counters\":{" + rtt +
                    ",\"inDatagrams\":" + std::to_string(l.inDatagrams) + ",\"outDatagrams\":" + std::to_string(l.outDatagrams) +
                    ",\"inBytes\":" + std::to_string(l.inBytes) + ",\"outBytes\":" + std::to_string(l.outBytes) +
                    ",\"offPair\":" + std::to_string(l.offPair);
    static const char* const names[] = {"rate", "too_large", "no_link", "not_up", "ring_full", "auth", "replay", "corrupt"};
    for (int i = 0; i < sec::DROP_REASONS; ++i) s += std::string(",\"") + names[i] + "\":" + std::to_string(l.drops[i]);
    return s + "}}";
  }

  std::string diagnostics(const Link& l, int64_t now) const {
    return ",\"localCandidates\":{\"host\":" + std::to_string(l.localHost) +
        ",\"srflx\":" + std::to_string(l.localSrflx) + ",\"relay\":" + std::to_string(l.localRelay) +
        "},\"turnAllocation\":" + std::to_string(l.turnAllocation) + (l.turnAllocation == 200 ? std::string(",\"turnTransport\":\"udp\",\"relayFamily\":\"") + (l.relayV6 ? "v6" : "v4") + "\"" : "") + ",\"elapsedMs\":" +
        std::to_string(l.agentHandshake ? (now - l.agentHandshake) / MS : 0);
  }

  // ---- libjuice callbacks (its poll thread, its lock held) ----
  static void onState(juice_agent_t*, juice_state_t state, void* user)
#ifdef YG_LINK_EMBED
  try
#endif
  {
    auto* c = static_cast<AgentContext*>(user);
    {
      std::lock_guard lock(c->helper->m);
      if (Link* l = c->helper->current(c)) {
        l->agentState = int(state);
        l->stateChanged = true;
      }
    }
    c->helper->channel.wake();
  }
#ifdef YG_LINK_EMBED
  catch (...) {}
#endif
  static void onCandidate(juice_agent_t*, const char* sdp, void* user)
#ifdef YG_LINK_EMBED
  try
#endif
  {
    auto* c = static_cast<AgentContext*>(user);
    std::lock_guard lock(c->helper->m);
    if (Link* l = c->helper->current(c); l && sdp) {
      const std::string candidate(sdp);
      if (candidate.find(" typ host") != std::string::npos) ++l->localHost;
      else if (candidate.find(" typ srflx") != std::string::npos) ++l->localSrflx;
      else if (candidate.find(" typ relay") != std::string::npos) ++l->localRelay;
      if (l->localCandidates.size() < 16) l->localCandidates.emplace_back(sdp);
      l->gatherReported = false; // a late relay candidate must survive the partial offer at 4 s
      l->stateChanged = true;
    }
  }
#ifdef YG_LINK_EMBED
  catch (...) {}
#endif
  static void onGathered(juice_agent_t*, void* user)
#ifdef YG_LINK_EMBED
  try
#endif
  {
    auto* c = static_cast<AgentContext*>(user);
    {
      std::lock_guard lock(c->helper->m);
      if (Link* l = c->helper->current(c)) {
        l->gathered = true;
        l->gatherReported = false;
        if (l->turnAllocation == 1) l->turnAllocation = -1;
        l->stateChanged = true;
      }
    }
    c->helper->channel.wake();
  }
#ifdef YG_LINK_EMBED
  catch (...) {}
#endif
  static void onTurnAllocation(int code, bool v6, void* user)
#ifdef YG_LINK_EMBED
  try
#endif
  {
    auto* c = static_cast<AgentContext*>(user);
    std::lock_guard lock(c->helper->m);
    if (Link* l = c->helper->current(c)) {
      l->turnAllocation = code;
      if (code == 200) l->relayV6 = v6;
      const int64_t now = now_ns();
      if (code == 200 && l->turnStarted && !l->turnAllocatedAt &&
          now - l->turnStarted < TURN_ALLOCATE_LIMIT) l->turnAllocatedAt = now;
      l->stateChanged = true;
    }
  }
#ifdef YG_LINK_EMBED
  catch (...) {}
#endif
  static void onRecv(juice_agent_t* agent, const char* data, size_t size, uint64_t pair, void* user)
#ifdef YG_LINK_EMBED
  try
#endif
  {
    auto* c = static_cast<AgentContext*>(user);
    c->helper->receive(c, agent, reinterpret_cast<const uint8_t*>(data), size, pair);
  }
#ifdef YG_LINK_EMBED
  catch (...) {}
#endif

  static bool addressAllowed(Candidate target, void* user) {
    auto* context = static_cast<AgentContext*>(user);
    if (!context) return send_target_allowed(target, false, false, TEST, {});
    std::lock_guard lock(context->helper->m);
    Link* l = context->helper->current(context);
    return l && send_target_allowed(target, l->lanAllowed, l->relayOnly, TEST, l->remote);
  }
  static bool onRemoteAddress(const uint8_t* bytes, uint16_t port, void* user)
#ifdef YG_LINK_EMBED
  try
#endif
  {
    Candidate c;
    std::copy_n(bytes, 4, c.ip.begin()); c.port = port;
    return addressAllowed(c, user);
  }
#ifdef YG_LINK_EMBED
  catch (...) { return false; }
#endif
  static bool onRemoteAddress6(const uint8_t* bytes, uint16_t port, void* user)
#ifdef YG_LINK_EMBED
  try
#endif
  {
    Candidate c; c.v6 = true;
    std::copy_n(bytes, 16, c.ip6.begin()); c.port = port;
    return addressAllowed(c, user);
  }
#ifdef YG_LINK_EMBED
  catch (...) { return false; }
#endif
  static bool onSendAddress(const uint8_t* bytes, size_t length, uint16_t port, void* user)
#ifdef YG_LINK_EMBED
  try
#endif
  {
    Candidate c; c.port = port;
    if (length == 4) std::copy_n(bytes, 4, c.ip.begin());
    else if (length == 16) { c.v6 = true; std::copy_n(bytes, 16, c.ip6.begin()); }
    else return false;
    // Preserve public server traffic, including TURN/UDP on port 53. Peer candidates still
    // pass the stricter remote_verdict before ICE sees them.
    if (!c.v6 && classify(c.ip) == AddressClass::Public) return true;
    return addressAllowed(c, user);
  }
#ifdef YG_LINK_EMBED
  catch (...) { return false; }
#endif
  static bool onWire(juice_agent_t*, size_t size, bool incoming, void* user)
#ifdef YG_LINK_EMBED
  try
#endif
  {
    auto* c = static_cast<AgentContext*>(user);
    Helper& h = *c->helper;
    std::lock_guard lock(h.m);
    Link* l = h.current(c);
    if (incoming && (!l || h.channelClosed)) return false;
    if (!(incoming ? h.wireIn : h.wireOut).take(now_ns(), charged_sealed(size, false))) {
      h.drop(l, sec::RATE);
      return false;
    }
    return true;
  }
#ifdef YG_LINK_EMBED
  catch (...) { return false; }
#endif
  static void onPair(juice_agent_t*, uint64_t epoch, bool localRelay, bool relay, void* user)
#ifdef YG_LINK_EMBED
  try
#endif
  {
    auto* c = static_cast<AgentContext*>(user);
    std::lock_guard lock(c->helper->m);
    if (Link* l = c->helper->current(c)) {
      l->pairEpoch = epoch;
      l->pairSince = now_ns();
      l->proven = false;
      l->provenPair = 0;
      l->lastConfirm = 0;
      l->relayPath = relay;
      l->path = relay ? "relay" : "direct";
      l->stateChanged = true; // recheck relay-only and publish the path from the pump
      if (l->agentRelayOnly && !localRelay) l->pairEpoch = 0;
    }
  }
#ifdef YG_LINK_EMBED
  catch (...) {}
#endif

  void receive(const AgentContext* c, juice_agent_t* agent, const uint8_t* data, size_t size, uint64_t pair,
               int64_t now = 0) {
    uint8_t reply[64];
    size_t replyLength = 0;
    uint64_t replyPair = pair;
    bool bell = false, wakePump = false;
    {
      std::lock_guard lock(m);
      Link* l = current(c);
      if (!l || channelClosed) return;
      // The selected pair proves the destination. Another pair of this agent (epoch 0, or a stale one) still
      // carries sealed packets for this link: the peer may have selected it. Taken only once the link is up,
      // and never as proof, so a mismatch in the two sides' selections cannot leave both deaf.
      const bool selected = pair && pair == l->pairEpoch;
      if (!selected && !l->up) return;
      if (!now) now = now_ns(); // sample after acquiring the lock; tests may supply a clock
      // A late proof cannot beat the pump's timeout by arriving between timer passes.
      if (!l->up && setup_expired(*l, now)) return drop(l, sec::NOT_UP);
      // Outer ingress was charged before libjuice parsed STUN or unwrapped TURN.
      Header h;
      if (!peek(data, size, &h)) return drop(l, size > MAX_SEALED ? sec::TOO_LARGE : sec::CORRUPT);
      if (h.seat != l->peerSeat) return drop(l, sec::AUTH);
      if (!l->keyed) return drop(l, sec::NOT_UP);
      if (!l->window.fresh(h.counter)) return drop(l, sec::REPLAY);
      uint8_t plain[MAX_GAME_DATAGRAM];
      const long n = open(l->rx, data, size, &h, plain);
      if (n < 0) return drop(l, sec::AUTH);
      l->window.take(h.counter);
      if (!inBudget.take(now, charged_sealed(size, l->relayPath))) return drop(l, sec::RATE);
      // Liveness from another pair only while this side's own pair is proven: a side that re-selected onto a
      // pair the peer never uses cannot send (drain drops as not_up), so it must still go "lost" and reconnect.
      if (selected || l->proven) {
        l->lastValid = now;
        l->validSinceAlive = true;
      }
      if (!selected) ++l->offPair;
      if (selected && !l->proven) {
        l->proven = true;
        l->provenPair = pair;
        l->provenAt = now;
        if (!l->up) {
          l->up = true;
          headerState(*l, sec::UP);
        }
        wakePump = true;
      }
      switch (h.kind) {
        case Kind::Data:
          if (!attached) break;
          switch (channel.push(in, l->id, plain, uint16_t(n))) {
            case sec::Push::Ok:
              ++l->inDatagrams;
              l->inBytes += uint64_t(n);
              perf.pushedAt[(in.head - 1) % sec::SLOTS] = now;
              ++perf.in;
              perfConsumed(now);
              bell = true;
              break;
            case sec::Push::Full:
              drop(l, sec::RING_FULL);
              if (!stallSince) stallSince = now;
              break;
            case sec::Push::Corrupt:
              drop(l, sec::CORRUPT);
              wakePump = true;  // the pump closes the channel
              break;
          }
          break;
        case Kind::Confirm:
        case Kind::Ping:
          if (n == 8 && l->pongReplies.take(now)) {
            replyLength = sealFor(*l, Kind::Pong, plain, 8, reply, now);
            if (!selected) replyPair = l->provenPair;  // answered on this side's proven pair, if any
          }
          break;
        case Kind::Pong:
          if (n == 8) {
            // The peer's sealed echo of a Confirm or Ping this side sent after its current selection began
            // proves that pair delivers, even when the peer answered on the pair it had selected.
            const int64_t echoed = int64_t(get64(plain));
            if (!selected && l->up && !l->proven && l->pairEpoch && echoed > l->pairSince && echoed <= now) {
              l->proven = true;
              l->provenPair = l->pairEpoch;
              l->provenAt = now;
              wakePump = true;
            }
            const uint64_t sample = pong_sample(uint64_t(now), get64(plain));
            if (sample) {
              if (l->rtt.size() < 32) l->rtt.push_back(sample);
              else l->rtt[l->rttNext++ % 32] = sample;
            }
          }
          break;
        case Kind::Bye:
          l->byeReceived = true;
          l->byeWhy = n >= 1 ? plain[0] : BYE_LEFT;
          wakePump = true;
          break;
      }
    }
    if (bell) channel.ringGame();
    if (wakePump) channel.wake();
    // This callback's own agent: alive until the callback returns.
    if (replyLength) juice_send_pair(agent, reinterpret_cast<const char*>(reply), replyLength, replyPair);
  }

  // ---- the pump ----
  void answer(const std::string& line) { emit(line); }

  // Tears a link down. `code`: a helper-initiated close the app hears about (stats, then close).
  // `why`: the reason byte the bye carries inside its sealed payload (BYE_ROOM_CLOSED when the app
  // closed the room, else BYE_LEFT).
  void closeLink(uint16_t id, const char* code, uint8_t why = BYE_LEFT) {
    std::shared_ptr<Link> l;
    juice_agent_t* agent = nullptr;
    AgentContext* context = nullptr;
    std::vector<std::vector<uint8_t>> byes;
    std::string statsLine;
    uint64_t provenPair = 0;
    {
      std::lock_guard lock(m);
      auto it = links.find(id);
      if (it == links.end()) return;
      l = it->second;
      links.erase(it);
      const int64_t now = now_ns();
      // A bye three times so the peer closes in milliseconds, not after 10 s of silence.
      if (l->agent && l->keyed && l->up && l->proven)
        for (int i = 0; i < 3; ++i) {
          std::vector<uint8_t> b(MAX_SEALED);
          const size_t n = sealFor(*l, Kind::Bye, &why, 1, b.data(), now);
          if (n) byes.emplace_back(b.begin(), b.begin() + long(n));
        }
      agent = l->agent;
      provenPair = l->provenPair;
      context = l->context;
      l->agent = nullptr;
      l->context = nullptr;
      l->remoteDone = l->remoteDoneOnAgent = false;
      ++l->generation;
      headerState(*l, sec::CLOSED);
      if (code) statsLine = stats(*l);
      wipe(l->tx.data(), l->tx.size());
      wipe(l->rx.data(), l->rx.size());
      wipe(l->pair.secret.data(), l->pair.secret.size());
      wipe(l->ice.turnPass.data(), l->ice.turnPass.size());
      wipe(l->ice.turnUser.data(), l->ice.turnUser.size());
    }
    for (const auto& b : byes) juice_send_pair(agent, reinterpret_cast<const char*>(b.data()), b.size(), provenPair);
    if (agent) juice_destroy(agent);
    delete context;
    if (attached) channel.ringGame();
    if (code) {
      emit(statsLine);
      emit("{\"event\":\"close\",\"link\":" + std::to_string(id) + ",\"code\":\"" + code + "\"}");
    }
  }
  void closeAll(const char* code) {
    std::vector<uint16_t> ids;
    {
      std::lock_guard lock(m);
      for (const auto& [id, l] : links) ids.push_back(id);
    }
    for (uint16_t id : ids) closeLink(id, code);
  }
  void closeChannel(const char* code) {
    {
      std::lock_guard lock(m);
      if (channelClosed) return;
      channelClosed = true;
      if (attached) channel.store32(sec::OFF_CLOSED, 1);
    }
    closeAll(code);
  }

#if defined(_WIN32) && YG_LINK_TEST
  juice_agent_t* probeAgent = nullptr;
  static void probeSocket(bool wildcard, bool connected, bool approved, void* user) {
    auto* good = static_cast<bool*>(user);
    *good = !wildcard && connected && approved;
  }
  bool probeSocketGood = false;
  std::string sandboxProbe(DWORD gamePid) {
    bool ok = true;
    HANDLE token = nullptr; DWORD bytes = 0, ac = 0;
    ok = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) != 0;
    ok = ok && GetTokenInformation(token, TokenIsAppContainer, &ac, sizeof ac, &bytes) && ac == 1;
    std::vector<uint8_t> info(4096);
    if (!GetTokenInformation(token, TokenIntegrityLevel, info.data(), DWORD(info.size()), &bytes)) ok = false;
    else {
      auto* label = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(info.data());
      DWORD rid = *GetSidSubAuthority(label->Label.Sid, *GetSidSubAuthorityCount(label->Label.Sid) - 1);
      ok = ok && rid == SECURITY_MANDATORY_LOW_RID;
    }
    if (!GetTokenInformation(token, TokenCapabilities, info.data(), DWORD(info.size()), &bytes)) ok = false;
    else {
      auto* caps = reinterpret_cast<TOKEN_GROUPS*>(info.data());
      using DeriveCaps = BOOL(WINAPI *)(LPCWSTR, PSID**, DWORD*, PSID**, DWORD*);
      auto derive = reinterpret_cast<DeriveCaps>(reinterpret_cast<void (*)(void)>(
          GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "DeriveCapabilitySidsFromName")));
      PSID *groups = nullptr, *capabilities = nullptr; DWORD ng = 0, nc = 0;
      const bool derived = derive && derive(L"yougameLinksExecutable", &groups, &ng, &capabilities, &nc) && nc == 1;
      ok = ok && derived && caps->GroupCount == (localRelayOnly ? 2u : 4u);
      unsigned helperCaps = 0;
      for (DWORD i = 0; i < caps->GroupCount; ++i) {
        LPWSTR sid = nullptr;
        if (!ConvertSidToStringSidW(caps->Groups[i].Sid, &sid)) { ok = false; continue; }
        const bool helperCap = derived && EqualSid(caps->Groups[i].Sid, capabilities[0]);
        helperCaps += helperCap ? 1u : 0u;
        ok = ok && (helperCap || std::wcscmp(sid, L"S-1-15-3-1") == 0 ||
            (!localRelayOnly && (std::wcscmp(sid, L"S-1-15-3-2") == 0 || std::wcscmp(sid, L"S-1-15-3-3") == 0)));
        LocalFree(sid);
      }
      ok = ok && helperCaps == 1;
      for (DWORD i = 0; i < ng; ++i) LocalFree(groups[i]);
      for (DWORD i = 0; i < nc; ++i) LocalFree(capabilities[i]);
      LocalFree(groups); LocalFree(capabilities);
    }
    if (token) CloseHandle(token);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job{};
    const DWORD required = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    ok = ok && QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &job, sizeof job, nullptr) &&
      (job.BasicLimitInformation.LimitFlags & required) == required && job.BasicLimitInformation.ActiveProcessLimit == 1 &&
      job.ProcessMemoryLimit == 128ull * 1024 * 1024 &&
      !(job.BasicLimitInformation.LimitFlags & (JOB_OBJECT_LIMIT_BREAKAWAY_OK | JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK));
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui{};
    ok = ok && QueryInformationJobObject(nullptr, JobObjectBasicUIRestrictions, &ui, sizeof ui, nullptr) &&
      (ui.UIRestrictionsClass & JOB_OBJECT_UILIMIT_HANDLES);
    PROCESS_MITIGATION_DYNAMIC_CODE_POLICY dynamic{};
    PROCESS_MITIGATION_SYSTEM_CALL_DISABLE_POLICY win32k{};
    PROCESS_MITIGATION_ASLR_POLICY aslr{};
    ok = ok && GetProcessMitigationPolicy(GetCurrentProcess(), ProcessDynamicCodePolicy, &dynamic, sizeof dynamic) &&
      dynamic.ProhibitDynamicCode && !dynamic.AllowThreadOptOut && !dynamic.AllowRemoteDowngrade;
    ok = ok && GetProcessMitigationPolicy(GetCurrentProcess(), ProcessSystemCallDisablePolicy, &win32k, sizeof win32k) &&
      win32k.DisallowWin32kSystemCalls;
    ok = ok && GetProcessMitigationPolicy(GetCurrentProcess(), ProcessASLRPolicy, &aslr, sizeof aslr) &&
      aslr.EnableHighEntropy && aslr.EnableBottomUpRandomization;
    void* executable = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    ok = ok && !executable;
    if (executable) VirtualFree(executable, 0, MEM_RELEASE);
    void* writable = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    DWORD priorProtection = 0;
    ok = ok && writable && !VirtualProtect(writable, 4096, PAGE_EXECUTE_READ, &priorProtection);
    if (writable) VirtualFree(writable, 0, MEM_RELEASE);
    // Exercise BCrypt and Monocypher under the mitigations as well as CRT/threads/libjuice startup.
    uint8_t secret[32], publicKey[32];
    const bool entropy = random_bytes(secret, sizeof secret);
    if (entropy) crypto_x25519_public_key(publicKey, secret);
    ok = ok && entropy;
    crypto_wipe(secret, sizeof secret);
    HANDLE game = OpenProcess(PROCESS_DUP_HANDLE, FALSE, gamePid);
    ok = ok && !game; if (game) CloseHandle(game);
    game = OpenProcess(PROCESS_VM_READ, FALSE, gamePid);
    ok = ok && !game; if (game) CloseHandle(game);
    void* tooMuch = VirtualAlloc(nullptr, 129ull * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    ok = ok && !tooMuch; if (tooMuch) VirtualFree(tooMuch, 0, MEM_RELEASE);
    wchar_t exe[32768]; GetModuleFileNameW(nullptr, exe, 32768);
    STARTUPINFOW si{}; si.cb = sizeof si; PROCESS_INFORMATION child{};
    const BOOL spawned = CreateProcessW(exe, nullptr, nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, nullptr, &si, &child);
    ok = ok && !spawned;
    if (spawned) { TerminateProcess(child.hProcess, 1); CloseHandle(child.hThread); CloseHandle(child.hProcess); }
    // Consume what the real sandboxed game published before attach; echo it through the other ring.
    uint8_t data[sec::MAX_DATAGRAM]; uint16_t link = 0, size = 0;
    ok = ok && channel.pop(out, &link, data, &size) == sec::Pop::Ok && link == 7 && size == 4 && std::memcmp(data, "ring", 4) == 0;
    ok = ok && channel.push(in, 7, data, size) == sec::Push::Ok;
    channel.ringGame();
    juice_turn_server_t server{};
    server.host = "127.0.0.1"; server.port = 3478;
    server.username = "sandbox-fixture"; server.password = "sandbox-fixture";
    juice_config_t config{};
    config.concurrency_mode = JUICE_CONCURRENCY_MODE_POLL;
    config.relay_only = true; config.turn_servers = &server; config.turn_servers_count = 1;
    config.cb_socket = probeSocket; config.user_ptr = &probeSocketGood;
    probeAgent = juice_create(&config);
    ok = ok && probeAgent && juice_gather_candidates(probeAgent) == JUICE_ERR_SUCCESS && probeSocketGood;
    return ok ? "true" : "false";
  }
#endif

  void attach(int64_t id, const json::Value& v) {
    std::string error;
#ifdef _WIN32
    const auto section = v.integer("section", 1, int64_t(1) << 52);
    const auto toApp = v.integer("toApp", 1, int64_t(1) << 52);
    const auto toGame = v.integer("toGame", 1, int64_t(1) << 52);
#ifdef YG_LINK_EMBED
    if (!section || !toApp || !toGame || *section != int64_t(ownedHandles[0]) ||
        *toApp != int64_t(ownedHandles[1]) || *toGame != int64_t(ownedHandles[2]))
      return answer(answer_error(id, "attach_failed"));
#endif
    if (attached || !section || !toApp || !toGame || !channel.adopt(*section, *toApp, *toGame))
      return answer(answer_error(id, "attach_failed"));
#ifdef YG_LINK_EMBED
    std::fill_n(ownedHandles, 3, uint64_t(0));
    channel.sectionHandle = *section;
    channel.toAppHandle = *toApp;
    channel.toGameHandle = *toGame;
#endif
#else
    (void)v;
#ifdef YG_LINK_EMBED
    if (!channel.attached() || channel.dead())
      return answer(answer_error(id, "attach_failed"));
#else
    if (!channel.attached()) {
#if YG_LINK_TEST
      if (dir.empty() || !channel.attach(pid, dir, &error)) std::_Exit(2);
#else
      std::_Exit(2);
#endif
    }
    if (channel.dead()) std::_Exit(2);
#endif
#endif
    {
      std::lock_guard lock(m);
      if (!attached) {
        attached = true;
#ifdef _WIN32
        out.ring = channel.mem() + sec::OUT_RING;
        in.ring = channel.mem() + sec::IN_RING;
#endif
      }
    }
#if defined(_WIN32) && YG_LINK_TEST
    if (const auto game = v.integer("probeGamePid", 1, MAXDWORD)) {
      answer("{\"re\":" + std::to_string(id) + ",\"ok\":true,\"probe\":" + sandboxProbe(DWORD(*game)) + "}");
      return;
    }
#endif
#ifndef _WIN32
    if (dir.empty()) {
      // Acknowledgement only: the app uses its lease's child fd numbers for directAttach.
      answer("{\"re\":" + std::to_string(id) + ",\"ok\":true}");
      return;
    }
#endif
    answer("{\"re\":" + std::to_string(id) + ",\"ok\":true,\"section\":" + std::to_string(channel.sectionHandle) +
           ",\"toApp\":" + std::to_string(channel.toAppHandle) + ",\"toGame\":" + std::to_string(channel.toGameHandle) +
           ",\"version\":1}");
  }

  // Never writes stdout while holding `m` (a slow reader must not stall libjuice's callbacks).
  void offer(int64_t id, const json::Value& v) {
    int64_t superseded = -1;
    const char* error = offerLocked(id, v, &superseded);
    if (superseded >= 0) answer(answer_error(superseded, "superseded"));
#if !defined(_WIN32) && !defined(YG_LINK_EMBED)
    if (error && std::strcmp(error, "bad_request") == 0) std::_Exit(2);
#endif
    if (error) answer(answer_error(id, error));
  }
  const char* offerLocked(int64_t id, const json::Value& v, int64_t* superseded) {
    const auto link = v.integer("link", 1, 65534), localSeat = v.integer("localSeat", 0, 65535),
               peerSeat = v.integer("peerSeat", 0, 65535), port = v.integer("port", 1, 65535);
    const auto controlling = v.flag("controlling"), relayOnly = v.flag("relayOnly"), turn = v.flag("turn");
    const auto host = v.str("host");
    if (!link || !localSeat || !peerSeat || !port || !controlling || !relayOnly || !turn || !host) return "bad_request";
    // The virtual address is the app's fixed mapping of the link id, never a real address.
    const Ipv4 fake{10, 255, uint8_t(*link >> 8), uint8_t(*link & 255)};
    if (*host != ipv4_text(fake) || *port != 7777) return "bad_request";
    std::lock_guard lock(m);
    if (!attached || channelClosed) return "no_channel";
    Link* l = find(uint16_t(*link));
    if (!l) {
      if (links.size() >= size_t(MAX_LINKS)) return "rate_links";
      bool used[sec::HEADER_LINKS] = {};
      for (const auto& [_, other] : links) used[other->slot] = true;
      // Prefer a free header slot, then the closed one longest ago (slots only hold closed links
      // once every slot has been used).
      int slot = -1;
#ifdef _WIN32
      uint8_t* mem = channel.mem();
#else
      uint8_t mem[sec::RING_HEADER]{};
      if (!channel.read(0, mem, sizeof mem)) return "no_channel";
#endif
      for (int i = 0; i < sec::HEADER_LINKS && slot < 0; ++i)
        if (!used[i] && sec::get16le(mem + sec::OFF_LINK_ID + 2 * i) == 0) slot = i;
      for (int i = 0; i < sec::HEADER_LINKS && slot < 0; ++i)
        if (!used[i]) slot = i;
      auto created = std::make_shared<Link>();
      created->id = uint16_t(*link);
      created->slot = slot;
      created->localSeat = uint16_t(*localSeat);
      created->peerSeat = uint16_t(*peerSeat);
      created->controlling = *controlling;
      created->ufrag = ice_string(8);
      created->pwd = ice_string(24);
      created->secretLive = generate_keypair(&created->pair);
      if (created->ufrag.empty() || created->pwd.empty() || !created->secretLive) return "helper_failed";
      const int64_t now = now_ns();
      created->openedAt = now;
      created->lastStats = now;
      sec::put16le(mem + sec::OFF_LINK_ID + 2 * slot, created->id);
      std::memcpy(mem + sec::OFF_FAKE_IP + 4 * slot, fake.data(), 4);
      sec::put16le(mem + sec::OFF_FAKE_PORT + 2 * slot, 7777);
#ifndef _WIN32
      if (!channel.write(sec::OFF_LINK_ID + 2 * slot, mem + sec::OFF_LINK_ID + 2 * slot, 2) ||
          !channel.write(sec::OFF_FAKE_IP + 4 * slot, fake.data(), 4) ||
          !channel.write(sec::OFF_FAKE_PORT + 2 * slot, mem + sec::OFF_FAKE_PORT + 2 * slot, 2)) return "no_channel";
#endif
      links[created->id] = created;
      l = created.get();
      headerState(*l, sec::CONNECTING);
    } else if (l->controlling != *controlling || l->localSeat != *localSeat || l->peerSeat != *peerSeat || l->up) {
      return "bad_request";
    }
    const bool wasLanAllowed = l->lanAllowed;
    l->relayOnly = l->relayOnly || localRelayOnly || *relayOnly;
    l->lanAllowed = v.flag("lanAllowed").value_or(false) && !l->relayOnly;
#ifdef __linux__
    // pasta still has unreachable private routes and a synthetic host candidate. Fail closed.
    l->lanAllowed = false;
#endif
    l->turn = l->turn || *turn || l->relayOnly;
    l->ice = parse_ice(v.get("ice"), TEST);
#if !defined(_WIN32) && !defined(YG_LINK_EMBED)
    // parse_ice retains Windows' default hostname. Never pass it to libjuice on POSIX.
    Ipv4 literal{};
    if (!parse_ipv4(l->ice.stunHost, &literal)) l->ice.stunHost.clear();
    if (!l->ice.turnHost.empty() && !parse_ipv4(l->ice.turnHost, &literal)) return "bad_request";
#endif
    if (l->relayOnly)
      l->remote.erase(std::remove_if(l->remote.begin(), l->remote.end(),
                                     [](const Candidate& c) { return c.type != CandidateType::Relay; }),
                      l->remote.end());
    // A LAN grant makes both apps re-gather/re-send their candidateState (including done).
    // Only that expanded policy needs a fresh final batch; ordinary agent replacement retains it.
    if (l->lanAllowed && !wasLanAllowed) l->remoteDone = false;
    // The first offer exchanges only public key + ICE attributes. Gathering waits for the
    // authenticated app handshake, so a peer socket cannot precede mutual direct consent.
    l->wantAgent = l->haveRemote;
    l->wantSince = now_ns();
    *superseded = l->offerId;
    l->offerId = id;
    l->offerDeadline = l->wantSince + OFFER_LIMIT;
    return nullptr;
  }

  // Creates (or replaces) the agent of a link that wants one once its servers resolved.
  void makeAgents() {
    struct Plan {
      uint16_t id;
      uint64_t generation;
      bool relayOnly, turn, controlling, lanAllowed;
      std::string ufrag, pwd, stun, turnHost, turnUser, turnPass;
      uint16_t stunPort, turnPort, bindPort;
    };
    std::vector<Plan> plans;
    {
      std::lock_guard lock(m);
      const int64_t now = now_ns();
      for (auto& [id, l] : links) {
        if (!l->wantAgent) continue;
        // Start once, before resolution/gathering. Replacement offers cannot renew this budget.
        if (l->turn && !l->turnStarted) l->turnStarted = l->wantSince;
        bool pending = false, failed;
        Plan p{id, l->generation + 1, l->relayOnly, l->turn, l->controlling, l->lanAllowed, l->ufrag, l->pwd, "", "", "", "", 0, 0, 0};
#ifndef _WIN32
        if (udpPortBase) p.bindPort = uint16_t(udpPortBase + l->slot);
#endif
        if (!l->relayOnly && !l->ice.stunHost.empty()) {
          if (auto ip = resolver.lookup(l->ice.stunHost, &failed); ip && (classify(*ip) == AddressClass::Public || (TEST && *ip == LOOPBACK))) p.stun = ipv4_text(*ip), p.stunPort = l->ice.stunPort;
          else pending = pending || !failed;
        }
        if (l->turn && !l->ice.turnHost.empty()) {
          if (auto ip = resolver.lookup(l->ice.turnHost, &failed); ip && (classify(*ip) == AddressClass::Public || (TEST && *ip == LOOPBACK))) {
            p.turnHost = ipv4_text(*ip);
            p.turnPort = l->ice.turnPort;
            p.turnUser = l->ice.turnUser;
            p.turnPass = l->ice.turnPass;
          } else {
            pending = pending || !failed;
          }
        }
        if (pending && now - l->wantSince < RESOLVE_LIMIT) continue;
        l->wantAgent = false;
        plans.push_back(std::move(p));
      }
    }
    for (Plan& p : plans) {
      auto* context = new AgentContext{this, p.id, p.generation};
      juice_config_t config{};
      config.concurrency_mode = JUICE_CONCURRENCY_MODE_POLL;
      config.stun_server_host = p.stun.empty() ? nullptr : p.stun.c_str();
      config.stun_server_port = p.stunPort;
      juice_turn_server_t turnServer{};
      if (!p.turnHost.empty()) {
        turnServer.host = p.turnHost.c_str();
        turnServer.port = p.turnPort;
        turnServer.username = p.turnUser.c_str();
        turnServer.password = p.turnPass.c_str();
        config.turn_servers = &turnServer;
        config.turn_servers_count = 1;
      }
      // Unmarked agents remain IPv4 only; marked LAN agents can also gather private IPv6.
      config.bind_address = (p.relayOnly || p.lanAllowed) ? nullptr : (TEST ? "127.0.0.1" : "0.0.0.0");
      config.local_port_range_begin = p.bindPort;
      config.local_port_range_end = p.bindPort;
      config.relay_only = p.relayOnly;
      config.ice_role = p.controlling ? 1 : 2;
      config.cb_state_changed = &Helper::onState;
      config.cb_candidate = &Helper::onCandidate;
      config.cb_gathering_done = &Helper::onGathered;
      config.cb_turn_allocation = &Helper::onTurnAllocation;
      config.cb_recv_pair = &Helper::onRecv;
      config.cb_pair_changed = &Helper::onPair;
      config.cb_wire = &Helper::onWire;
      config.cb_remote_address = &Helper::onRemoteAddress;
      config.cb_remote_address6 = &Helper::onRemoteAddress6;
      config.cb_send_address = &Helper::onSendAddress;
      config.max_remote_candidates = MAX_REMOTE;
      config.user_ptr = context;
      juice_agent_t* agent = juice_create(&config);
      wipe(p.turnPass.data(), p.turnPass.size());
      if (agent && juice_set_local_ice_attributes(agent, p.ufrag.c_str(), p.pwd.c_str()) != JUICE_ERR_SUCCESS) {
        juice_destroy(agent);
        agent = nullptr;
      }
      juice_agent_t* old = nullptr;
      AgentContext* oldContext = nullptr;
      bool live = false;
      {
        std::lock_guard lock(m);
        Link* l = find(p.id);
        if (l && agent && l->generation + 1 == p.generation) {
          live = true;
          old = l->agent;
          oldContext = l->context;
          l->agent = agent;
          l->context = context;
          l->generation = p.generation;
          l->agentRelayOnly = p.relayOnly;
          l->agentTurn = !p.turnHost.empty();
          l->relayPath = p.relayOnly;
          l->agentState = JUICE_STATE_DISCONNECTED;
          l->stateChanged = false;
          l->gathered = false;
          l->gatherReported = false;
          l->localCandidates.clear();
          l->localHost = l->localSrflx = l->localRelay = 0;
          l->turnAllocation = l->agentTurn ? 1 : 0;
          l->remoteOnAgent = false;
          l->remoteDoneOnAgent = false;
          l->remoteAdded = 0;
          l->agentHandshake = 0;
          l->noPathSent = false;
          l->proven = false;
          l->pairEpoch = l->provenPair = 0;
        }
      }
      if (!live) {
        if (agent) juice_destroy(agent);
        delete context;
        int64_t failed = -1;
        {
          std::lock_guard lock(m);
          if (Link* l = find(p.id); l && l->offerId >= 0) std::swap(failed, l->offerId);
        }
        if (failed >= 0) answer(answer_error(failed, "helper_failed"));
        continue;
      }
      if (old) juice_destroy(old);
      delete oldContext;
      if (juice_gather_candidates(agent) != JUICE_ERR_SUCCESS) {
        std::lock_guard lock(m);
        if (Link* l = find(p.id)) {
          l->gathered = true;  // answer now, with nothing
          if (l->turnAllocation == 1) l->turnAllocation = -1;
          l->stateChanged = true;
        }
      }
      applyRemote(p.id);
    }
  }

  void finishOffers() {
    struct Ready { uint16_t link; int64_t offerId; std::vector<std::string> sdps; bool relayOnly, done, lanAllowed; std::string ufrag, pwd, pub, stun; };
    std::vector<Ready> ready;
    {
      std::lock_guard lock(m);
      const int64_t now = now_ns();
      for (auto& [id, l] : links) {
        if (l->haveRemote) {
          if (l->wantAgent || !l->agent || !(l->gathered || now >= l->offerDeadline) ||
              (l->offerId < 0 && l->gatherReported)) continue;
          l->gatherReported = true;
        } else if (l->offerId < 0) continue;
        ready.push_back({id, l->offerId, l->localCandidates, l->relayOnly, l->haveRemote && l->gathered, l->lanAllowed, l->ufrag, l->pwd, base64url(l->pair.pub.data(), 32), l->ice.stunHost});
        l->offerId = -1;
      }
    }
    for (Ready& r : ready) {
      // The one host address that may be offered: the interface that routes to the STUN server,
      // unless it is a VPN, tunnel or virtual adapter.
      std::optional<Ipv4> host;
      bool failed;
      if (!TEST && !r.relayOnly && !r.stun.empty())
        if (auto stun = resolver.lookup(r.stun, &failed); stun) {
          Ipv4 local;
          if (routed_ipv4(*stun, &local) && !virtual_interface(local)) host = local;
        }
      std::string list;
      for (const std::string& c : local_candidates(r.sdps, r.relayOnly, host, TEST, r.lanAllowed)) {
        Candidate parsed;
        if (!parse_candidate(c, &parsed)) continue;
        if (private_address(parsed)) {
          std::lock_guard lock(m);
          Link* l = find(r.link);
          if (!l || !l->lanAllowed || l->relayOnly) continue;
          auto& sent = l->advertisedPrivate;
          if (std::find(sent.begin(), sent.end(), c) == sent.end()) {
            if (sent.size() >= 8) continue;
            sent.push_back(c);
          }
        }
        list += (list.empty() ? "" : ",") + json::quote(c);
      }
      if (r.offerId < 0) {
        answer("{\"event\":\"candidates\",\"link\":" + std::to_string(r.link) + ",\"candidates\":[" + list + "],\"done\":" + (r.done ? "true}" : "false}"));
        continue;
      }
      answer("{\"re\":" + std::to_string(r.offerId) + ",\"ok\":true,\"desc\":" + json::quote(description_text(r.ufrag, r.pwd)) +
             ",\"pub\":\"" + r.pub + "\",\"candidates\":[" + list + "],\"done\":" + (r.done ? "true}" : "false}"));
    }
  }

  // Remote description and accepted candidates onto the current agent (after a handshake).
  void applyRemote(uint16_t id) {
    juice_agent_t* agent = nullptr;
    std::string desc;
    std::vector<std::string> adds;
    bool first = false, done = false;
    {
      std::lock_guard lock(m);
      Link* l = find(id);
      if (!l || !l->agent || !l->haveRemote || !l->keyed) return;
      if (l->relayOnly && !l->agentRelayOnly) return;  // waits for the relay-only agent
      agent = l->agent;
      if (!l->remoteOnAgent) {
        first = true;
        desc = description_text(l->remoteUfrag, l->remotePwd);
        l->remoteOnAgent = true;
        l->agentHandshake = now_ns();
        if (!l->firstHandshake) l->firstHandshake = l->agentHandshake;
      }
      for (; l->remoteAdded < l->remote.size(); ++l->remoteAdded) {
        Candidate c = l->remote[l->remoteAdded];
        if (l->agentRelayOnly && c.type != CandidateType::Relay) continue;
        adds.push_back("a=" + format_candidate(c));
      }
      if (l->remoteDone && !l->remoteDoneOnAgent) { done = true; l->remoteDoneOnAgent = true; }
    }
    if (first && juice_set_remote_description(agent, desc.c_str()) != JUICE_ERR_SUCCESS) {
      closeLink(id, "unreachable");
      return;
    }
    for (const std::string& a : adds) juice_add_remote_candidate(agent, a.c_str());
    // End-of-candidates follows every accepted candidate, including an empty final batch.
    if (done) juice_set_remote_gathering_done(agent);
  }

  void handshake(const json::Value& v) {
    const auto link = v.integer("link", 1, 65534);
    const auto desc = v.str("desc"), pub = v.str("pub");
    const auto relayOnly = v.flag("relayOnly");
    const json::Value* b = v.get("binding");
    if (!link) return;
    Binding binding;
    bool ok = desc && pub && relayOnly && b;
    if (ok) {
      const auto room = b->str("room"), game = b->str("game"), match = b->str("match"), localId = b->str("localId"),
                 peerId = b->str("peerId"), localGeneration = b->str("localGeneration"), peerGeneration = b->str("peerGeneration");
      ok = room && game && match && localId && peerId && localGeneration && peerGeneration && *localId != *peerId;
      if (ok) binding = {*room, *game, *match, *localId, *peerId, *localGeneration, *peerGeneration};
    }
    std::string ufrag, pwd;
    PublicKey remotePub{};
    ok = ok && parse_description(*desc, &ufrag, &pwd) && from_base64url(*pub, remotePub.data(), 32);
    const char* failure = nullptr;
    bool destroyAgent = false;
    {
      std::lock_guard lock(m);
      Link* l = find(uint16_t(*link));
      if (!l) return;
      if (!ok) {
        failure = "unreachable";
      } else {
        // The binding: the peer's public key and the app's context (a keyless BLAKE2b, kept only to
        // check that a later handshake repeats it).
        std::string canon = binding.room + '\0' + binding.game + '\0' + binding.match + '\0' + binding.localId + '\0' +
                            binding.peerId + '\0' + binding.localGeneration + '\0' + binding.peerGeneration;
        canon.append(reinterpret_cast<const char*>(remotePub.data()), 32);
        uint8_t digest[32];
        crypto_blake2b(digest, 32, reinterpret_cast<const uint8_t*>(canon.data()), canon.size());
        if (l->keyed) {
          if (std::memcmp(digest, l->binding, 32) != 0) failure = "unreachable";
        } else if (!l->secretLive ||
                   !derive_keys(l->pair.secret, l->pair.pub, remotePub, l->controlling, binding, &l->tx, &l->rx)) {
          failure = "unreachable";
        } else {
          l->keyed = true;
          std::memcpy(l->binding, digest, 32);
          wipe(l->pair.secret.data(), 32);
          l->secretLive = false;
        }
        // ICE restarts are not supported: the peer's credentials stay fixed for the link.
        if (!failure && l->haveRemote && (l->remoteUfrag != ufrag || l->remotePwd != pwd)) failure = "unreachable";
        if (!failure) {
          if (!l->haveRemote) { l->wantAgent = true; l->wantSince = now_ns(); l->offerDeadline = l->wantSince + OFFER_LIMIT; }
          l->haveRemote = true;
          l->remoteUfrag = ufrag;
          l->remotePwd = pwd;
          if (*relayOnly && !l->relayOnly) {
            // The other side asked for relay only after this agent was made: stop probing at once;
            // the app prepares a relay-only offer next.
            l->relayOnly = true;
            l->turn = true;
            destroyAgent = l->agent && !l->agentRelayOnly;
          }
        }
      }
    }
    if (failure) return closeLink(uint16_t(*link), failure);
    if (destroyAgent) dropAgent(uint16_t(*link));
    applyRemote(uint16_t(*link));
  }

  void dropAgent(uint16_t id) {
    juice_agent_t* agent = nullptr;
    AgentContext* context = nullptr;
    {
      std::lock_guard lock(m);
      Link* l = find(id);
      if (!l) return;
      agent = l->agent;
      context = l->context;
      l->agent = nullptr;
      l->context = nullptr;
      l->remoteDoneOnAgent = false;
      ++l->generation;
      l->proven = false;
    }
    if (agent) juice_destroy(agent);
    delete context;
  }

  // Revocation-only command: the app sends it synchronously before resolving a replacement
  // offer's server names. A grant still requires the full per-link app offer.
  void lanOff(const json::Value& v) {
    const auto id = v.integer("link", 1, 65534);
    if (!id || v.flag("allowed") != std::optional<bool>(false)) return;
    {
      std::lock_guard lock(m);
      if (Link* l = find(uint16_t(*id))) l->lanAllowed = false;
    }
    dropAgent(uint16_t(*id));
  }

  void candidates(const json::Value& v) {
    const auto link = v.integer("link", 1, 65534);
    const json::Value* list = v.get("candidates");
    if (!link || !list || list->type != json::Value::Type::Array) return;
    {
      std::lock_guard lock(m);
      Link* l = find(uint16_t(*link));
      if (!l) return;
      l->remoteDone = l->remoteDone || v.flag("done").value_or(false);
      for (const json::Value& item : list->array) {
        if (l->remoteSeen >= MAX_REMOTE_SEEN || int(l->remote.size()) >= MAX_REMOTE) break;
        ++l->remoteSeen;
        Candidate c;
        if (item.type != json::Value::Type::String || !parse_candidate(item.string, &c)) continue;
        if (TEST && !c.v6 && c.ip == TEST_ALIAS) c.ip = LOOPBACK;
        if (remote_verdict(c, l->relayOnly, TEST, l->lanAllowed) != Verdict::Ok) continue;
        const bool dup = std::any_of(l->remote.begin(), l->remote.end(), [&](const Candidate& o) {
          return same_endpoint(o, c) && o.type == c.type;
        });
        if (!dup) {
          if (private_address(c) && l->remotePrivate >= 8) continue;
          if (private_address(c)) ++l->remotePrivate;
          l->remote.push_back(c);
        }
      }
    }
    applyRemote(uint16_t(*link));
  }

  // Timers, controls and events for every link.
  void tick(int64_t now = 0) {
    struct Send { juice_agent_t* agent; uint64_t pair; std::vector<uint8_t> packet; };
    std::vector<Send> sends;
    std::vector<std::string> events;
    std::vector<std::pair<uint16_t, const char*>> closes;
    std::vector<std::pair<uint16_t, juice_agent_t*>> pathChecks;
    bool corrupt = false, notReading = false;
    {
      std::lock_guard lock(m);
      if (!now) now = now_ns();
      if (attached && !channelClosed) {
        const sec::Push s = channel.state(in);
        perfConsumed(now);
        perfLine(now, events);
        if (s == sec::Push::Corrupt) corrupt = true;
        else if (s == sec::Push::Ok) stallSince = 0;
        else if (stallSince && now - stallSince >= RING_STALL) notReading = true;
      }
      for (auto& [id, lp] : links) {
        Link& l = *lp;
        if (l.stateChanged)
          events.push_back("{\"event\":\"state\",\"link\":" + std::to_string(id) +
              ",\"state\":" + std::to_string(l.agentState) + diagnostics(l, now) + "}");
        const bool selected = l.agentState == JUICE_STATE_CONNECTED || l.agentState == JUICE_STATE_COMPLETED;
        if (l.agent && (l.stateChanged || (l.proven && !l.upEmitted) || now - l.lastPathCheck >= PATH_EVERY)) {
          l.stateChanged = false;
          if (selected) { l.lastPathCheck = now; pathChecks.emplace_back(id, l.agent); }
        }
        uint8_t stamp[8];
        put64(stamp, uint64_t(now));
        if (l.agent && selected && l.keyed && !l.proven && l.remoteOnAgent && now - l.lastConfirm >= CONFIRM_EVERY) {
          l.lastConfirm = now;
          std::vector<uint8_t> b(MAX_SEALED);
          if (const size_t n = sealFor(l, Kind::Confirm, stamp, 8, b.data(), now)) sends.push_back({l.agent, 0, {b.begin(), b.begin() + long(n)}});
        }
        if (l.agent && l.up && l.proven && now - l.lastPing >= PING_EVERY) {
          l.lastPing = now;
          std::vector<uint8_t> b(MAX_SEALED);
          if (const size_t n = sealFor(l, Kind::Ping, stamp, 8, b.data(), now)) sends.push_back({l.agent, l.provenPair, {b.begin(), b.begin() + long(n)}});
        }
        if (l.up && l.validSinceAlive && now - l.lastAlive >= ALIVE_EVERY && l.upEmitted) {
          l.lastAlive = now;
          l.validSinceAlive = false;
          events.push_back("{\"event\":\"alive\",\"link\":" + std::to_string(id) + "}");
        }
        if (now - l.lastStats >= STATS_EVERY) {
          l.lastStats = now;
          events.push_back(stats(l));
        }
        if (l.byeReceived) closes.emplace_back(id, l.byeWhy == BYE_ROOM_CLOSED ? "room_closed" : "peer_left");
        else if (l.up && now - l.lastValid >= LOST_AFTER) closes.emplace_back(id, "lost");
        else if (!l.up && setup_expired(l, now)) {
          if (l.turnAllocation == 1) l.turnAllocation = -1;
          closes.emplace_back(id, "unreachable");
        }
        else if (!l.proven && l.agent && l.remoteOnAgent && !l.agentTurn && !l.noPathSent && !l.ice.turnHost.empty() &&
                 (now - l.agentHandshake >= NO_PATH_AFTER || l.agentState == JUICE_STATE_FAILED)) {
          l.noPathSent = true;
          events.push_back("{\"event\":\"no_path\",\"link\":" + std::to_string(id) + diagnostics(l, now) + "}");
        }
      }
    }
    for (const Send& s : sends) {
      if (s.pair) juice_send_pair(s.agent, reinterpret_cast<const char*>(s.packet.data()), s.packet.size(), s.pair);
      else juice_send(s.agent, reinterpret_cast<const char*>(s.packet.data()), s.packet.size());
    }
    for (const auto& [id, agent] : pathChecks) checkPath(id, agent);
    for (const std::string& e : events) emit(e);
    for (const auto& [id, code] : closes) closeLink(id, code);
    if (corrupt) closeChannel("corrupt");
    else if (notReading) closeAll("game_not_reading");
  }

  // The selected pair: its kind for `up`, and a change of pair after proof (until a valid packet
  // arrives on the new pair, game datagrams wait).
  void checkPath(uint16_t id, juice_agent_t* agent) {
    bool localRelay = false, relay = false;
    const uint64_t epoch = juice_selected_pair(agent, &localRelay, &relay);
    if (!epoch) return;
    char localSdp[512]{}, remoteSdp[512]{};
    Candidate remote;
    const bool haveSelected = juice_get_selected_candidates(agent, localSdp, sizeof localSdp, remoteSdp, sizeof remoteSdp) == JUICE_ERR_SUCCESS;
    std::string selected(remoteSdp);
    // Classification only: a peer-reflexive endpoint still passed the exact candidate gate.
    if (const auto pos = selected.find(" typ prflx"); pos != std::string::npos) selected.replace(pos, 10, " typ host");
    const bool lan = !relay && haveSelected && parse_candidate(selected, &remote) && private_address(remote);
    std::string event;
    const char* failure = nullptr;
    {
      std::lock_guard lock(m);
      Link* l = find(id);
      if (!l || l->agent != agent) return;
      if (l->agentRelayOnly && !localRelay) failure = "helper_failed";  // never: the patch forbids it
      if (!failure && l->pairEpoch != epoch) return; // a newer selection callback already updated it
      if (l->provenPair != epoch) l->proven = false;
      l->relayPath = relay;
      l->path = relay ? "relay" : (lan ? "lan" : "direct");
      const int64_t now = now_ns();
      if (!failure && l->proven && !l->upEmitted && (!l->rtt.empty() || now - l->provenAt >= UP_EVENT_WAIT)) {
        l->upEmitted = true;
        l->reportedPath = l->path;
        l->lastAlive = now;
        const double rtt = l->rtt.empty() ? 0 : double(l->rtt.back()) / 1e6;
        char ms[32];
        std::snprintf(ms, sizeof ms, "%.0f", rtt);
        event = "{\"event\":\"up\",\"link\":" + std::to_string(id) + ",\"path\":\"" + l->path + "\",\"rttMs\":" + ms + "}";
      } else if (!failure && l->proven && l->upEmitted && l->reportedPath != l->path) {
        // Publish only after the selected pair has passed sealed proof again.
        l->reportedPath = l->path;
        event = "{\"event\":\"path\",\"link\":" + std::to_string(id) + ",\"path\":\"" + l->path + "\"}";
      }
    }
    if (failure) return closeLink(id, failure);
    if (!event.empty()) emit(event);
  }

  // The game's out ring -> sealed datagrams. True when anything was there.
  bool drain() {
    bool any = false;
    for (int budget = 0; budget < 4 * int(sec::SLOTS); ++budget) {
      uint8_t sealed[MAX_SEALED];
      size_t length = 0;
      uint64_t provenPair = 0;
      juice_agent_t* agent = nullptr;
      bool corrupt = false;
      {
        std::lock_guard lock(m);
        if (!attached || channelClosed) return any;
        uint16_t link = 0, size = 0;
        uint8_t data[MAX_GAME_DATAGRAM];
        const sec::Pop p = channel.pop(out, &link, data, &size);
        if (p == sec::Pop::Empty) return any;
        any = true;
        ++drained;
        Link* l = find(link);
        if (p == sec::Pop::Corrupt) {
          drop(nullptr, sec::CORRUPT);
          corrupt = true;
        } else if (p == sec::Pop::TooLarge) {
          drop(l, sec::TOO_LARGE);
        } else if (!l) {
          drop(nullptr, sec::NO_LINK);
        } else if (!l->up || !l->proven || !l->agent) {
          drop(l, sec::NOT_UP);
        } else if ((length = sealFor(*l, Kind::Data, data, size, sealed, now_ns()))) {
          agent = l->agent;
          provenPair = l->provenPair;
          ++l->outDatagrams;
          l->outBytes += size;
          ++perf.out;
        }
      }
      if (corrupt) {
        closeChannel("corrupt");
        return any;
      }
      // The pump is the only thread that destroys agents, so `agent` is alive here.
      if (agent) {
        const int64_t sendAt = now_ns();
        juice_send_pair(agent, reinterpret_cast<const char*>(sealed), length, provenPair);
        perf.sendWaitMax = std::max(perf.sendWaitMax, now_ns() - sendAt);
      }
    }
    return any;
  }

  void run() {
    const int64_t start = now_ns();
    outBudget.init(start);
    inBudget.init(start);
    wireIn.init(start, PREAUTH_FACTOR);
    wireOut.init(start, PREAUTH_FACTOR);
    for (;;) {
      const int64_t now = now_ns();
      const bool polling = now < pollUntil;
      const int woke = channel.wait(polling ? 1 : 20, !polling);
      // Pump passes are at most 20 ms apart when idle; a longer gap means this thread was not scheduled,
      // or a pass spent that long sending, emitting or closing.
      const int64_t passAt = now_ns();
      if (perf.lastPass) perf.pumpGapMax = std::max(perf.pumpGapMax, passAt - perf.lastPass);
      perf.lastPass = passAt;
      std::deque<json::Value> batch;
#ifdef YG_LINK_EMBED
      bool stop = false;
#endif
      {
        std::lock_guard lock(commandsMutex);
        batch.swap(commands);
#ifdef YG_LINK_EMBED
        stop = stopRequested;
#endif
      }
#ifdef YG_LINK_EMBED
      if (stop) return shutdown();
#endif
      for (json::Value& c : batch) {
        const auto op = c.str("op");
        const auto id = c.integer("id", 0, int64_t(1) << 52);
        if (!op) continue;
        if (*op == "stop") return shutdown();
        if (*op == "attach" && id) attach(*id, c);
        else if (*op == "offer" && id) offer(*id, c);
        else if (*op == "handshake") handshake(c);
        else if (*op == "candidates") candidates(c);
        else if (*op == "lan") lanOff(c);
        else if (*op == "close") {
          if (const auto link = c.integer("link", 1, 65534)) {
            const auto why = c.str("why");
            closeLink(uint16_t(*link), nullptr, why && *why == "room_closed" ? BYE_ROOM_CLOSED : BYE_LEFT);
          }
        } else if (id) {
          answer(answer_error(*id, "bad_request"));
        }
      }
#ifndef _WIN32
      if (channel.dead()) { closeChannel("corrupt"); return shutdown(); }
#endif
      makeAgents();
      finishOffers();
      drained = 0;
      const bool any = drain();
      perf.outBatchMax = std::max(perf.outBatchMax, drained);
      // A game that rings without writing gets a 1 ms poll instead for a second.
      if ((woke & 1) && !any) {
        const int64_t t = now_ns();
        if (t - spuriousWindow >= 1000 * MS) {
          spuriousWindow = t;
          spurious = 0;
        }
        if (++spurious > SPURIOUS_PER_SECOND) pollUntil = t + 1000 * MS;
      }
      tick();
    }
  }

  void shutdown() {
    {
      std::lock_guard lock(m);
      channelClosed = true;
      if (attached) channel.store32(sec::OFF_CLOSED, 1);
    }
    closeAll(nullptr);
    if (attached) channel.ringGame();
#ifndef YG_LINK_EMBED
    std::fflush(stdout);
#endif
  }
};

#if !defined(_WIN32) && !defined(YG_LINK_EMBED)
// Control protocol boundary: malformed commands are fatal, never silently skipped.
bool validCommand(const json::Value& v) {
  const auto op = v.str("op");
  if (!op) return false;
  if (*op == "stop") return true;
  if (*op == "attach") return bool(v.integer("id", 0, int64_t(1) << 52));
  if (*op == "close") return bool(v.integer("link", 1, 65534));
  if (*op == "lan") return bool(v.integer("link", 1, 65534)) && v.flag("allowed") == std::optional<bool>(false);
  if (*op == "offer") {
    if (!v.integer("id", 0, int64_t(1) << 52) || !v.integer("link", 1, 65534) ||
        !v.integer("localSeat", 0, 65535) || !v.integer("peerSeat", 0, 65535) ||
        !v.integer("port", 1, 65535) || !v.str("host") || !v.flag("controlling") ||
        !v.flag("relayOnly") || !v.flag("turn")) return false;
    // Validate explicit server URLs before parse_ice can replace/refuse a hostname.
    const auto* raw = v.get("ice");
    std::vector<const json::Value*> servers;
    if (raw && raw->type == json::Value::Type::Array) {
      for (const auto& server : raw->array) servers.push_back(&server);
    } else if (raw && raw->type == json::Value::Type::Object) servers.push_back(raw);
    else if (raw && raw->type != json::Value::Type::Null) return false;
    if (servers.size() > 16) return false;
    for (const auto* server : servers) {
      if (server->type != json::Value::Type::Object) return false;
      const auto* urls = server->get("urls");
      if (!urls) return false;
      auto numeric = [server](const json::Value& url) {
        if (url.type != json::Value::Type::String || url.string.size() > 300) return false;
        const size_t colon = url.string.find(':');
        if (colon == std::string::npos) return false;
        const std::string scheme = url.string.substr(0, colon);
        if (scheme != "stun" && scheme != "turn") return false;
        const std::string host = url.string.substr(colon + 1);
        const size_t port = host.find(':');
        Ipv4 address{};
        if (!parse_ipv4(host.substr(0, port), &address)) return false;
        if (port != std::string::npos) {
          const std::string digits = host.substr(port + 1);
          if (digits.empty() || digits.size() > 5 || digits.find_first_not_of("0123456789") != std::string::npos) return false;
          const long n = std::strtol(digits.c_str(), nullptr, 10);
          if (n < 1 || n > 65535) return false;
        }
        if (scheme == "turn") {
          const auto user = server->str("username"), pass = server->str("credential");
          if (!user || !pass || user->empty() || pass->empty() || user->size() > 256 || pass->size() > 256) return false;
        }
        return true;
      };
      if (urls->type == json::Value::Type::Array) {
        if (urls->array.size() > 8) return false;
        for (const auto& url : urls->array) if (!numeric(url)) return false;
      } else if (!numeric(*urls)) return false;
    }
    return true;
  }
  if (*op == "handshake") {
    const auto* b = v.get("binding");
    if (!v.integer("link", 1, 65534) || !v.str("desc") || !v.str("pub") || !v.flag("relayOnly") || !b) return false;
    for (const char* key : {"room", "game", "match", "localId", "peerId", "localGeneration", "peerGeneration"})
      if (!b->str(key)) return false;
    std::string ufrag, pwd; PublicKey pub{};
    return parse_description(*v.str("desc"), &ufrag, &pwd) && from_base64url(*v.str("pub"), pub.data(), 32);
  }
  if (*op == "candidates") {
    const auto* c = v.get("candidates");
    if (!v.integer("link", 1, 65534) || !v.flag("done") || !c || c->type != json::Value::Type::Array || c->array.size() > 8) return false;
    for (const auto& item : c->array) {
      Candidate candidate;
      if (item.type != json::Value::Type::String || !parse_candidate(item.string, &candidate)) return false;
    }
    return true;
  }
  return false;
}
#endif
#ifndef YG_LINK_EMBED
void reader(Helper* h) {
  std::string line;
  bool overlong = false;
  for (;;) {
    const int c = std::fgetc(stdin);
    if (c == EOF) break;
    if (c != '\n') {
      if (line.size() < 65536) line += char(c);
      else overlong = true;
      continue;
    }
#ifndef _WIN32
    const auto message = overlong ? std::nullopt : json::parse(line);
    if (!message || message->type != json::Value::Type::Object || !validCommand(*message)) std::_Exit(2);
#endif
    if (!overlong)
      if (auto v = json::parse(line); v && v->type == json::Value::Type::Object) {
        std::lock_guard lock(h->commandsMutex);
        if (h->commands.size() < 1024) h->commands.push_back(std::move(*v));
#ifndef _WIN32
        else std::_Exit(2);
#endif
      }
    line.clear();
    overlong = false;
    h->channel.wake();
  }
#ifndef _WIN32
  if (overlong || !line.empty()) std::_Exit(2);
#endif
  // The app is gone: stop.
  json::Value stop;
  stop.type = json::Value::Type::Object;
  json::Value op;
  op.type = json::Value::Type::String;
  op.string = "stop";
  stop.object.emplace_back("op", std::move(op));
  {
    std::lock_guard lock(h->commandsMutex);
    h->commands.push_back(std::move(stop));
  }
  h->channel.wake();
}

#endif
void discard_log(juice_log_level_t, const char*) {}
#if YG_LINK_TEST && !defined(YG_LINK_EMBED)
// Test builds only (loopback addresses): YG_LINK_TEST_LOG=1 sends libjuice's debug lines to stderr.
void test_log(juice_log_level_t, const char* message) { std::fprintf(stderr, "juice: %s\n", message); }
#endif
}  // namespace

#ifndef YG_LINK_EMBED
int main(int argc, char** argv) {
  // libjuice prints to stdout by default, and its lines carry addresses: never.
  juice_set_log_handler(&discard_log);
  juice_set_log_level(JUICE_LOG_LEVEL_NONE);
#if YG_LINK_TEST
  if (const char* v = std::getenv("YG_LINK_TEST_LOG"); v && v[0] == '1') {
    juice_set_log_handler(&test_log);
    juice_set_log_level(JUICE_LOG_LEVEL_DEBUG);
  }
#endif
#ifdef _WIN32
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
  auto* helper = new Helper();  // never freed: detached threads may outlive main's return
#ifdef _WIN32
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string flag = argv[i], value = argv[i + 1];
    if (flag == "--pid") helper->pid = std::strtol(value.c_str(), nullptr, 10);
    else if (flag == "--relay-only") helper->localRelayOnly = value != "0";
    else if (flag == "--dir") helper->dir = value;
  }
#else
  int sectionFd = -1, waitFd = -1, wakeFd = -1;
  if ((argc - 1) % 2) return 2;
  for (int i = 1; i < argc; i += 2) {
    const std::string flag = argv[i], value = argv[i + 1];
#if YG_LINK_TEST
    if (flag == "--dir") { helper->dir = value; continue; }
    if (flag == "--pid") continue;
#endif
    if (flag == "--relay-only") {
      if (value != "0" && value != "1") return 2;
      helper->localRelayOnly = value == "1"; continue;
    }
    if (flag == "--udp-port-base") {
      if (helper->udpPortBase || value.empty() || value.size() > 5 || value.find_first_not_of("0123456789") != std::string::npos) return 2;
      const long port = std::strtol(value.c_str(), nullptr, 10);
      if (port < 1024 || port > 65533) return 2;
      helper->udpPortBase = uint16_t(port); continue;
    }
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos) return 2;
    char* end = nullptr; errno = 0;
    const long fd = std::strtol(value.c_str(), &end, 10);
    if (errno || *end || fd < 3 || fd > INT_MAX) return 2;
    int* target = flag == "--section-fd" ? &sectionFd : flag == "--wait-fd" ? &waitFd : flag == "--wake-fd" ? &wakeFd : nullptr;
    if (!target || *target != -1) return 2;
    *target = int(fd);
  }
  if (!helper->dir.empty()) {
    if (sectionFd != -1 || waitFd != -1 || wakeFd != -1) return 2;
  } else if (!helper->channel.adopt(sectionFd, waitFd, wakeFd)) return 2;
#endif
  std::thread(reader, helper).detach();
  helper->run();
  std::fflush(stdout);
  std::_Exit(0);  // without joining the detached control reader
}

#else
namespace yglink::embed {
struct Engine {
  // The resolver owns detached work. Keep its enclosing Helper alive after the pump stops.
  Helper* helper = new Helper();
  std::mutex lifecycle;
  std::thread pump;
  bool stopped = false;
  ~Engine() { stop(*this); }
};

std::shared_ptr<Engine> start(std::function<void(std::string)> line,
                              uint64_t section, uint64_t toApp, uint64_t toGame) {
  static std::once_flag once;
  static bool ready = false;
  std::call_once(once, [] {
    juice_set_log_handler(&discard_log);
    juice_set_log_level(JUICE_LOG_LEVEL_NONE);
#ifdef _WIN32
    WSADATA wsa{};
    ready = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
#else
    ready = true;
#endif
  });
  if (!ready) return {};
  auto engine = std::make_shared<Engine>();
  engine->helper->output = std::move(line);
#ifdef _WIN32
  engine->helper->ownedHandles[0] = section;
  engine->helper->ownedHandles[1] = toApp;
  engine->helper->ownedHandles[2] = toGame;
#else
  if (!engine->helper->channel.adopt(int(section), int(toApp), int(toGame))) return {};
#endif
  Helper* h = engine->helper;
  engine->pump = std::thread([h] {
    bool clean = true;
    try { h->run(); } catch (...) {
      clean = false;
      try { h->shutdown(); } catch (...) {}
    }
    std::lock_guard lock(h->commandsMutex);
    h->stopping = true;
    // A failed teardown may have left callbacks alive. Keep their channel as well as the Helper.
    if (clean) h->channelOwner.reset();
#ifdef _WIN32
    for (uint64_t& value : h->ownedHandles) {
      if (value) CloseHandle(reinterpret_cast<HANDLE>(uintptr_t(value)));
      value = 0;
    }
#endif
  });
  return engine;
}

void command(Engine& engine, const std::string& text) noexcept {
  try {
    std::lock_guard life(engine.lifecycle);
    if (engine.stopped) return;
    auto value = json::parse(text);
    if (!value || value->type != json::Value::Type::Object) return;
    {
      std::lock_guard lock(engine.helper->commandsMutex);
      if (engine.helper->stopping || engine.helper->commands.size() >= 1024) return;
      engine.helper->commands.push_back(std::move(*value));
      engine.helper->channel.wake();
    }
  } catch (...) {}
}

void stop(Engine& engine) noexcept {
  try {
    // Wait for an in-flight callback, including one that reenters stop on the pump itself.
    {
      std::lock_guard lock(engine.helper->outputMutex);
      engine.helper->output = {};
    }
    std::thread pump;
    {
      std::lock_guard life(engine.lifecycle);
      if (engine.stopped) return;
      engine.stopped = true;
      {
        std::lock_guard lock(engine.helper->commandsMutex);
        if (!engine.helper->stopping) {
          engine.helper->stopRequested = true;
          engine.helper->channel.wake();
        }
      }
      pump = std::move(engine.pump);
    }
    if (pump.joinable()) {
      if (pump.get_id() == std::this_thread::get_id()) pump.detach();
      else pump.join();
    }
  } catch (...) {}
}
}  // namespace yglink::embed
#endif
