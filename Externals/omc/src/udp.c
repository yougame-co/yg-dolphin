/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
typedef int socklen_t;
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#define SOCKET int
#define INVALID_SOCKET (-1)
#define closesocket close
#define WSAPoll poll
#endif
#include "omc/udp.h"
#include "omc/mesh.h"
#include "fields.h"
#include "crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bytes.h"
#include "session_internal.h"
#include "evidence.h"
#include "omc/hash.h"

#define MAX_TO 4
#define CHALLENGE_US 2000000u
#define RETRY_US 200000u

struct omc_udp {
  SOCKET fd;
  uint8_t secret[OMC_SECRET];
  struct sockaddr_in to[MAX_TO]; /* every address that may be theirs, until one answers */
  int n_to;
  struct sockaddr_in cand[MAX_TO + 1]; /* matchmade: every address go gave, the relay last */
  int n_cand;
  struct sockaddr_in from; /* the packet just read */
  int fresh;               /* and it may still be answered */
  int fixed;               /* matchmade: start with cand[], including any relay */
  int migrate;
  struct sockaddr_in pending; /* port 0 until a challenge is outstanding */
  uint8_t nonce[OMC_NONCE];
  uint64_t challenge_at, sent_at;
  struct sockaddr_in probe; /* the matchmaker's probe address, while queued */
  uint8_t queue[64], key[64];
  size_t queue_len, key_len;
  struct sockaddr_in seen; /* our address as the matchmaker saw it; port 0 = not yet */
  struct sockaddr_in relay; /* the go's relay, while it may carry the match */
  uint8_t relay_id[64], relay_key[64], machine, n_peers; /* n_peers = 0 for OMCP v0 */
  size_t relay_id_len, relay_key_len; /* 0 = no relay */
  uint8_t cookie[8]; /* the relay's, for our address; zeros until it gives one */
  int relay_joined;
  uint64_t join_at;
  uint64_t heard_direct, heard_relay; /* when a real session packet last came each way; 0 = never */
  struct sockaddr_in direct;          /* and from where, directly */
  int peer;                           /* their seat (machine), -1 = not known */
  struct sockaddr_in logged;
  int logged_path;
  int said;                           /* the path last named on stderr (OMC_PATH_*), 0 = none yet */
};

/* Matchmaker probe packets: "OMCP", version 0, type, queue id (u8 length, bytes), body, then the first
 * 8 bytes of HMAC-SHA256(probe key, everything before). Body: probe (1) = u8 count, then ip[4] port[2]
 * of each private address; seen (2) = ip[4] port[2] as observed. Session packets start "OMC0". */
#define PROBE 1
#define SEEN 2
/* Relay packets, the same frame under the relay key, with the go's ticket id in place of the queue id.
 * Body: machine u8, cookie[8]. join (3) game -> relay, joined (4) and cookie (5) relay -> game.
 * docs/RELAY.md */
#define JOIN 3
#define JOINED 4
#define COOKIE 5
#define RELAY_PACKET (7 + 64 + 1 + 8 + 8)
#define JOIN_US 250000u      /* until joined */
#define KEEP_JOIN_US 5000000u /* after: the router may have moved us, and the cookie ages */
#define PATH_US 3000000u     /* a path heard from within this is open */

static const char digits[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

/* Code = base32 of secret[10], then ip[4] port[2] for each address, then one check byte. */
static void encode(const uint8_t* b, size_t n, char* out) {
  uint32_t acc = 0;
  int have = 0;
  while (n--) {
    acc = acc << 8 | *b++, have += 8;
    while (have >= 5) have -= 5, *out++ = digits[acc >> have & 31];
  }
  if (have) *out++ = digits[acc << (5 - have) & 31];
  *out = 0;
}

static size_t decode(const char* s, uint8_t* out, size_t cap) {
  uint32_t acc = 0;
  size_t n = 0;
  int have = 0;
  for (; *s; s++) {
    char c = *s >= 'a' && *s <= 'z' ? (char)(*s - 32) : *s;
    const char* at;
    if (c == ' ' || c == '-' || c == '\n' || c == '\r') continue;
    if (c == 'O') c = '0';
    if (c == 'I' || c == 'L') c = '1';
    at = strchr(digits, c);
    if (!at) return 0;
    acc = acc << 5 | (uint32_t)(at - digits), have += 5;
    if (have >= 8) {
      if (n == cap) return 0;
      have -= 8, out[n++] = (uint8_t)(acc >> have);
    }
  }
  return n;
}

static omc_udp* open_udp(uint16_t port) {
  struct sockaddr_in a;
  omc_udp* u = (omc_udp*)calloc(1, sizeof *u);
#ifdef _WIN32
  WSADATA w;
  WSAStartup(MAKEWORD(2, 2), &w);
#endif
  if (!u) return NULL;
  u->peer = -1;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET, a.sin_port = htons(port);
  u->fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (u->fd == INVALID_SOCKET || bind(u->fd, (struct sockaddr*)&a, sizeof a)) {
    omc_udp_free(u);
    return NULL;
  }
  return u;
}

/* The address other machines on this network know us by. Connecting a UDP socket sends nothing. */
static void own_address(uint8_t ip[4]) {
  struct sockaddr_in a;
  socklen_t n = sizeof a;
  SOCKET fd = socket(AF_INET, SOCK_DGRAM, 0);
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET, a.sin_port = htons(9), a.sin_addr.s_addr = htonl(0xC6336401u);
  if (fd == INVALID_SOCKET || connect(fd, (struct sockaddr*)&a, sizeof a) ||
      getsockname(fd, (struct sockaddr*)&a, &n))
    a.sin_addr.s_addr = htonl(0x7f000001u);
  memcpy(ip, &a.sin_addr.s_addr, 4);
  if (fd != INVALID_SOCKET) closesocket(fd);
}

/* This machine's other addresses. With a VPN on, the first one is often the VPN's, where nobody on this
 * network can reach us. */
static size_t more_addresses(const uint8_t own[4], uint8_t out[8]) {
  size_t n = 0;
#ifdef _WIN32
  struct addrinfo want, *all = NULL, *i;
  memset(&want, 0, sizeof want);
  want.ai_family = AF_INET, want.ai_socktype = SOCK_DGRAM;
  if (getaddrinfo("", "", &want, &all)) return 0;
  for (i = all; i && n < 8; i = i->ai_next) {
    const struct sockaddr* a = i->ai_addr;
#else
  struct ifaddrs *all = NULL, *i;
  if (getifaddrs(&all)) return 0;
  for (i = all; i && n < 8; i = i->ifa_next) {
    const struct sockaddr* a = i->ifa_addr;
#endif
    uint8_t ip[4];
    if (!a || a->sa_family != AF_INET) continue;
    memcpy(ip, &((const struct sockaddr_in*)(const void*)a)->sin_addr, 4);
    if (ip[0] == 127 || (ip[0] == 169 && ip[1] == 254) || !memcmp(ip, own, 4)) continue;
    memcpy(out + n, ip, 4), n += 4;
  }
#ifdef _WIN32
  freeaddrinfo(all);
#else
  freeifaddrs(all);
#endif
  return n;
}

omc_udp* omc_udp_host(uint16_t port, const char* public_address, char code[OMC_CODE]) {
  uint8_t b[OMC_SECRET + MAX_TO * 6 + 1], h[32], more[8];
  struct sockaddr_in a;
  socklen_t len = sizeof a;
  unsigned ip[4], p;
  size_t n = OMC_SECRET, i, n_more;
  omc_udp* u = open_udp(port);
  if (u) u->peer = 1; /* the host is machine 0 */
  if (!u) return NULL;
  if (omc_random(u->secret, OMC_SECRET) || getsockname(u->fd, (struct sockaddr*)&a, &len)) {
    omc_udp_free(u);
    return NULL;
  }
  memcpy(b, u->secret, OMC_SECRET);
  own_address(b + n), memcpy(b + n + 4, &a.sin_port, 2), n += 6;
  n_more = more_addresses(b + OMC_SECRET, more);
  for (i = 0; i < n_more; i += 4, n += 6) memcpy(b + n, more + i, 4), memcpy(b + n + 4, &a.sin_port, 2);
  if (public_address) {
    if (sscanf(public_address, "%u.%u.%u.%u:%u", &ip[0], &ip[1], &ip[2], &ip[3], &p) != 5 ||
        (ip[0] | ip[1] | ip[2] | ip[3]) > 255 || p > 65535) {
      omc_udp_free(u);
      return NULL;
    }
    b[n++] = (uint8_t)ip[0], b[n++] = (uint8_t)ip[1], b[n++] = (uint8_t)ip[2];
    b[n++] = (uint8_t)ip[3], put16(b + n, p), n += 2;
  }
  omc_sha256(b, n, h), b[n++] = h[0];
  encode(b, n, code);
  return u;
}

#define MAX_CODE (OMC_SECRET + MAX_TO * 6 + 1)
static size_t read_code(const char* code, uint8_t b[MAX_CODE]) {
  uint8_t h[32];
  size_t n = decode(code, b, MAX_CODE);
  if (n < OMC_SECRET + 7 || (n - OMC_SECRET - 1) % 6) return 0;
  omc_sha256(b, n - 1, h);
  return h[0] == b[n - 1] ? n : 0;
}

int omc_code_secret(const char* code, uint8_t secret[OMC_SECRET]) {
  uint8_t b[MAX_CODE];
  if (!read_code(code, b)) return 1;
  memcpy(secret, b, OMC_SECRET);
  return 0;
}

int omc_code_valid(const char* code) {
  uint8_t b[MAX_CODE];
  const int ok = code && read_code(code, b) != 0;
  memset(b, 0, sizeof b); /* the secret it read */
  return ok;
}

uint64_t omc_clock_now_us(omc_clock clock) {
  return clock.read_us ? clock.read_us(clock.ctx) : omc_now_us();
}

void omc_link_poll(const omc_link* l, omc_session* s, uint32_t wait_us) {
  omc_clock host = {0};
  omc_link_poll_clock(l, s, wait_us, host);
}

void omc_link_poll_clock(const omc_link* l, omc_session* s, uint32_t wait_us, omc_clock clock) {
  uint8_t b[OMC_PACKET];
  size_t n;
  int most = 1000; /* a link that always has something must not stop the game */
  for (; most-- && (n = l->read(l->ctx, b, wait_us)); wait_us = 0)
    if (n <= sizeof b) omc_receive(s, b, n, omc_clock_now_us(clock));
}

omc_udp* omc_udp_join(const char* code) {
  uint8_t b[MAX_CODE];
  size_t n = read_code(code, b), i;
  omc_udp* u;
  if (!n) return NULL;
  u = open_udp(0);
  if (!u) return NULL;
  u->peer = 0;
  memcpy(u->secret, b, OMC_SECRET);
  for (i = OMC_SECRET; i + 6 < n; i += 6) {
    struct sockaddr_in* a = &u->to[u->n_to++];
    a->sin_family = AF_INET;
    memcpy(&a->sin_addr.s_addr, b + i, 4), memcpy(&a->sin_port, b + i + 4, 2);
  }
  return u;
}

/* "203.0.113.5:7000", nothing more. 0 = ok. */
static int parse_address(const char* s, struct sockaddr_in* a) {
  unsigned ip[4], p;
  char extra;
  if (!s || sscanf(s, "%3u.%3u.%3u.%3u:%5u%c", &ip[0], &ip[1], &ip[2], &ip[3], &p, &extra) != 5 ||
      (ip[0] | ip[1] | ip[2] | ip[3]) > 255 || !p || p > 65535)
    return 1;
  memset(a, 0, sizeof *a);
  a->sin_family = AF_INET, a->sin_port = htons((uint16_t)p);
  a->sin_addr.s_addr = htonl(ip[0] << 24 | ip[1] << 16 | ip[2] << 8 | ip[3]);
  return 0;
}

static int same_address(const struct sockaddr_in* a, const struct sockaddr_in* b) {
  return a->sin_port == b->sin_port && a->sin_addr.s_addr == b->sin_addr.s_addr;
}

omc_udp* omc_udp_open(uint16_t port) {
  omc_udp* u = open_udp(port);
  if (u && omc_random(u->secret, OMC_SECRET)) omc_udp_free(u), u = NULL;
  return u;
}

/* The packet so far, with its 8-byte MAC added. Returns the full length. */
static size_t probe_mac(const omc_udp* u, uint8_t* b, size_t n) {
  uint8_t h[32];
  omc_hmac_sha256(u->key, u->key_len, b, n, h);
  memcpy(b + n, h, 8);
  return n + 8;
}

static size_t probe_head(const omc_udp* u, uint8_t* b, int type) {
  memcpy(b, "OMCP", 4), b[4] = 0, b[5] = (uint8_t)type, b[6] = (uint8_t)u->queue_len;
  memcpy(b + 7, u->queue, u->queue_len);
  return 7 + u->queue_len;
}

int omc_udp_probe(omc_udp* u, const char* address, const char* queue, const void* key,
                  size_t key_len) {
  uint8_t b[7 + 64 + 1 + MAX_TO * 6 + 8], own[4], more[8], ips[12];
  struct sockaddr_in a, me;
  socklen_t len = sizeof me;
  size_t n, q = queue ? strlen(queue) : 0, n_ips, i;
  if (!u || u->fixed || parse_address(address, &a) || !q || q > 64 || key_len < 16 || key_len > 64 ||
      getsockname(u->fd, (struct sockaddr*)&me, &len))
    return 1;
  u->probe = a;
  memcpy(u->queue, queue, q), u->queue_len = q;
  memcpy(u->key, key, key_len), u->key_len = key_len;
  /* Private addresses, for two players behind one router: the matchmaker passes them on only then. */
  own_address(own);
  n_ips = own[0] == 127 ? 0 : (memcpy(ips, own, 4), 4);
  n = more_addresses(own, more);
  memcpy(ips + n_ips, more, n), n_ips += n;
  n = probe_head(u, b, PROBE);
  b[n++] = (uint8_t)(n_ips / 4);
  for (i = 0; i < n_ips; i += 4) memcpy(b + n, ips + i, 4), memcpy(b + n + 4, &me.sin_port, 2), n += 6;
  n = probe_mac(u, b, n);
  return sendto(u->fd, (const char*)b, (int)n, 0, (struct sockaddr*)&u->probe, sizeof u->probe) !=
         (int)n;
}

/* A seen answer from the probe address, for our queue id, under our key. 1 = it was one (taken or not). */
static size_t relay_packet(const omc_udp* u, uint8_t* b, int type) {
  uint8_t h[32];
  size_t n = 7 + u->relay_id_len;
  memcpy(b, "OMCP", 4), b[4] = !!u->n_peers, b[5] = (uint8_t)type, b[6] = (uint8_t)u->relay_id_len;
  memcpy(b + 7, u->relay_id, u->relay_id_len), b[n++] = u->machine;
  if (u->n_peers) b[n++] = u->n_peers;
  memcpy(b + n, u->cookie, 8), n += 8;
  omc_hmac_sha256(u->relay_key, u->relay_key_len, b, n, h);
  memcpy(b + n, h, 8);
  return n + 8;
}

static void send_join(omc_udp* u, uint64_t now) {
  uint8_t b[RELAY_PACKET];
  size_t n = relay_packet(u, b, JOIN);
  u->join_at = now;
  sendto(u->fd, (const char*)b, (int)n, 0, (struct sockaddr*)&u->relay, sizeof u->relay);
}

static int same_bytes(const uint8_t* a, const uint8_t* b, size_t n) {
  volatile unsigned diff = 0;
  while (n--) diff |= *a++ ^ *b++;
  return !diff;
}

static int take_probe(omc_udp* u, const uint8_t* p, size_t n) {
  uint8_t b[7 + 64 + 6 + 8];
  size_t at;
  if (n < 4 || memcmp(p, "OMCP", 4)) return 0;
  if (u->relay_id_len && same_address(&u->from, &u->relay)) {
    uint8_t want[RELAY_PACKET], old[8];
    size_t m = 7 + u->relay_id_len + 1 + !!u->n_peers + 8 + 8;
    at = m - 16;
    if (n != m) return 1;
    if (p[5] == COOKIE) { /* a cookie for our address: join again with it, at once if it is new */
      memcpy(old, u->cookie, 8), memcpy(u->cookie, p + at, 8);
      relay_packet(u, want, COOKIE);
      if (!same_bytes(want, p, m)) memcpy(u->cookie, old, 8);
      else if (memcmp(old, u->cookie, 8)) u->relay_joined = 0, send_join(u, omc_now_us());
    } else if (relay_packet(u, want, JOINED) == m && same_bytes(want, p, m)) {
      u->relay_joined = 1; /* joined, for our id, machine and cookie */
    }
    return 1;
  }
  if (!u->queue_len || !same_address(&u->from, &u->probe) || n != 7 + u->queue_len + 6 + 8) return 1;
  at = probe_head(u, b, SEEN);
  memcpy(b + at, p + at, 6);
  if (probe_mac(u, b, at + 6) != n || memcmp(b, p, n)) return 1;
  memset(&u->seen, 0, sizeof u->seen);
  u->seen.sin_family = AF_INET;
  memcpy(&u->seen.sin_addr.s_addr, p + at, 4), memcpy(&u->seen.sin_port, p + at + 4, 2);
  return 1;
}

int omc_udp_seen(const omc_udp* u, char address[22]) {
  const uint8_t* ip = (const uint8_t*)&u->seen.sin_addr.s_addr;
  if (!u->seen.sin_port) return 0;
  snprintf(address, 22, "%u.%u.%u.%u:%u", ip[0], ip[1], ip[2], ip[3], ntohs(u->seen.sin_port));
  return 1;
}

int omc_udp_peers(omc_udp* u, const char* const* addresses, int n) {
  struct sockaddr_in a[MAX_TO];
  int i;
  if (!u || n < 1 || n > MAX_TO || u->relay_id_len) return 1; /* peers first, then the relay */
  for (i = 0; i < n; i++)
    if (parse_address(addresses[i], &a[i])) return 1;
  if (getenv("OMC_TEST_FORCE_RELAY") && !strcmp(getenv("OMC_TEST_FORCE_RELAY"), "1")) {
    /* Test switch, never set by games: keep no direct entry, so only the relay (omc_udp_relay) carries it. */
    fprintf(stderr, "omc: OMC_TEST_FORCE_RELAY=1: %d direct entries skipped, relay only\n", n);
    u->n_to = u->n_cand = 0, u->fixed = 1, u->queue_len = 0;
    return 0;
  }
  memcpy(u->to, a, sizeof a[0] * (size_t)n), u->n_to = n, u->fixed = 1;
  memcpy(u->cand, a, sizeof a[0] * (size_t)n), u->n_cand = n;
  u->queue_len = 0; /* queued no more */
  return 0;
}

int omc_udp_relay(omc_udp* u, const char* address, const void* id, size_t id_len, int machine,
                  const void* key, size_t key_len) {
  struct sockaddr_in a;
  if (!u || parse_address(address, &a) || !id || id_len < 1 || id_len > 64 || (machine != 0 && machine != 1) ||
      !key || key_len < 16 || key_len > 64 || u->relay_id_len)
    return 1;
  if (!u->fixed) u->n_to = u->n_cand = 0; /* no direct entry (or OMC_TEST_FORCE_RELAY): the relay is the only way */
  u->relay = a, u->cand[u->n_cand++] = a, u->fixed = 1, u->queue_len = 0;
  memcpy(u->relay_id, id, id_len), u->relay_id_len = id_len, u->machine = (uint8_t)machine;
  u->peer = 1 - machine;
  memcpy(u->relay_key, key, key_len), u->relay_key_len = key_len;
  send_join(u, omc_now_us());
  return 0;
}

void omc_udp_free(omc_udp* u) {
  if (!u) return;
  if (u->fd != INVALID_SOCKET) closesocket(u->fd);
  free(u);
}

const void* omc_udp_secret(const omc_udp* u) { return u->secret; }

void omc_udp_send(void* udp, const void* p, size_t len) {
  omc_udp* u = (omc_udp*)udp;
  /* A host knows nobody yet when it refuses someone, from inside omc_receive: answer the sender. */
  int i, n = u->n_to ? u->n_to : u->fresh;
  if (u->relay_id_len) {
    /* Two paths. Machine 0 picks: direct while it hears them directly, else every path. Machine 1
     * answers on each path it hears them on (every path until it hears them at all). Both settle on
     * direct when it works both ways, and on the relay otherwise. docs/RELAY.md */
    uint64_t now = omc_now_us();
    int d = u->heard_direct && now - u->heard_direct < PATH_US;
    int r = u->heard_relay && now - u->heard_relay < PATH_US;
    if (now - u->join_at >= (u->relay_joined ? KEEP_JOIN_US : JOIN_US)) send_join(u, now);
    if (u->machine == 0 ? !d : !d && !r) {
      for (i = 0; i < u->n_cand; i++)
        sendto(u->fd, (const char*)p, (int)len, 0, (struct sockaddr*)&u->cand[i], sizeof u->from);
      return;
    }
    if (d) sendto(u->fd, (const char*)p, (int)len, 0, (struct sockaddr*)&u->direct, sizeof u->from);
    if (r && u->machine == 1)
      sendto(u->fd, (const char*)p, (int)len, 0, (struct sockaddr*)&u->relay, sizeof u->from);
    return;
  }
  for (i = 0; i < n; i++)
    sendto(u->fd, (const char*)p, (int)len, 0, (struct sockaddr*)(u->n_to ? &u->to[i] : &u->from),
           sizeof u->from);
}

void omc_udp_set_migration(omc_udp* u, int enabled) {
  u->migrate = !!enabled;
  u->pending.sin_port = 0;
}

static int listed(const struct sockaddr_in* from, const struct sockaddr_in* addresses, int n) {
  int i;
  for (i = 0; i < n; i++)
    if (same_address(from, &addresses[i])) return 1;
  return 0;
}

/* Only the descriptor is shared with the arrival thread. Route, probe
 * and relay state stay on the session thread, including for split reads. */
typedef char from_fits[sizeof(struct sockaddr_in) <= sizeof(((omc_udp_from*)0)->addr) ? 1 : -1];

size_t omc_udp_recv(omc_udp* u, uint8_t packet[OMC_PACKET], omc_udp_from* from, uint32_t wait_us) {
  struct pollfd p;
  struct sockaddr_in addr;
  socklen_t len = sizeof addr;
  int n;
  p.fd = u->fd, p.events = POLLIN, p.revents = 0;
  if (WSAPoll(&p, 1, (int)(wait_us / 1000)) < 1) return 0;
  n = (int)recvfrom(u->fd, (char*)packet, OMC_PACKET, 0, (struct sockaddr*)&addr, &len);
  if (n <= 0 || len != sizeof addr) return 0;
  memcpy(from->addr, &addr, sizeof addr);
  return (size_t)n;
}

static size_t take_packet(omc_udp* u, uint8_t packet[OMC_PACKET], size_t n,
                          const omc_udp_from* from, int routed) {
  u->fresh = 0;
  if (!n || n > OMC_PACKET || !from || !packet) return 1;
  memcpy(&u->from, from->addr, sizeof u->from);
  if (take_probe(u, packet, n)) return 1;
  /* Only the authenticated poll path may consider a new source. A relay-only ticket
   * (including forced relay) never supplies a direct route to migrate. */
  if (!(u->relay_id_len && same_address(&u->from, &u->relay)) &&
      (u->fixed || u->direct.sin_port) && (!routed || !u->migrate || !u->n_to) &&
      !listed(&u->from, u->to, u->n_to))
    return 1;
  u->fresh = !routed; /* legacy split reads can answer an initial refusal in omc_receive */
  return n;
}

size_t omc_udp_take(omc_udp* u, uint8_t packet[OMC_PACKET], size_t n, const omc_udp_from* from) {
  return take_packet(u, packet, n, from, 0);
}

static size_t read_packet(omc_udp* u, uint8_t packet[OMC_PACKET], uint32_t wait_us, int routed) {
  omc_udp_from from;
  size_t n = omc_udp_recv(u, packet, &from, wait_us);
  u->fresh = 0;
  return n ? take_packet(u, packet, n, &from, routed) : 0;
}

size_t omc_udp_read(omc_udp* u, uint8_t packet[OMC_PACKET], uint32_t wait_us) {
  return read_packet(u, packet, wait_us, 0);
}

/* Bound journal traffic per match. The normal peer log records the confirmed address. */
static void migration_event(const omc_session* s, const char* line) {
  omc_evidence* e = omc_session_evidence(s);
  if (e->migrations >= 32) return;
  e->migrations++;
  omc_evidence_line(e, line);
}

static void reject_migration(const omc_udp* u, const omc_session* s, int reason) {
  omc_evidence* e;
  unsigned bit = reason == OMC_RX_BAD_MAC ? 1u : 2u;
  if (!u->migrate || !u->n_to || listed(&u->from, u->to, u->n_to) ||
      (u->relay_id_len && same_address(&u->from, &u->relay))) return;
  e = omc_session_evidence(s);
  if (e->migration_rejections & bit) return;
  e->migration_rejections |= bit;
  omc_evidence_line(e, reason == OMC_RX_BAD_MAC ? "migration event=rejected reason=spoof\n"
                                               : "migration event=rejected reason=replay\n");
}

static int send_path(omc_udp* u, const omc_session* s, uint8_t type, const uint8_t* nonce) {
  uint8_t b[OMC_PATH_PACKET];
  omc_path_packet(s, type, nonce, b);
  return sendto(u->fd, (const char*)b, sizeof b, 0, (struct sockaddr*)&u->from, sizeof u->from) == (int)sizeof b;
}

static void challenge(omc_udp* u, const omc_session* s, uint64_t now) {
  /* Bound outstanding work to one address. Fresh traffic retries a lost probe
   * with the same nonce, so a slow response can still arrive before expiry. */
  if (u->pending.sin_port && now - u->sent_at < RETRY_US) return;
  if (!same_address(&u->pending, &u->from) || now - u->challenge_at >= CHALLENGE_US) {
    migration_event(s, "migration event=candidate\n");
    u->pending.sin_port = 0;
    if (omc_random(u->nonce, sizeof u->nonce)) return;
    u->pending = u->from, u->challenge_at = now;
  }
  u->sent_at = now;
  if (send_path(u, s, OMC_CHALLENGE, u->nonce)) migration_event(s, "migration event=challenge_sent\n");
}

static void set_direct(omc_udp* u) {
  u->direct = u->to[0] = u->from, u->n_to = 1;
  u->heard_direct = omc_now_us();
}

static void take_path(omc_udp* u, const omc_session* s, const uint8_t* b, uint64_t now) {
  if (!u->n_to || (u->relay_id_len && same_address(&u->from, &u->relay))) return;
  if (!omc_path_valid(s, b)) {
    if (!memcmp(b, "OMU0", 4)) reject_migration(u, s, OMC_RX_BAD_MAC);
    return;
  }
  if (b[4] == OMC_CHALLENGE) {
    /* Even a peer that pins its own destination can prove its return path.
     * Never echo a relayed challenge to an unlisted address. */
    if (listed(&u->from, u->to, u->n_to)) send_path(u, s, OMC_RESPONSE, b + 6);
    return;
  }
  if (b[4] != OMC_RESPONSE || !u->migrate) return;
  if (!u->pending.sin_port || !same_address(&u->pending, &u->from) ||
      now - u->challenge_at >= CHALLENGE_US || memcmp(b + 6, u->nonce, sizeof u->nonce)) {
    reject_migration(u, s, OMC_RX_REPLAY);
    return;
  }
  u->pending.sin_port = 0;
  migration_event(s, "migration event=confirmed\n");
  set_direct(u);
  u->cand[0] = u->from, u->n_cand = 1;
  if (u->relay_id_len) u->cand[u->n_cand++] = u->relay;
}

static int accept_route(void* ctx, const omc_session* s, int newest, uint64_t now) {
  omc_udp* u = (omc_udp*)ctx;
  if (newest == OMC_ROUTE_HINT)
    return listed(&u->from, u->to, u->n_to) || (u->relay_id_len && same_address(&u->from, &u->relay));
  if (u->relay_id_len && same_address(&u->from, &u->relay)) {
    u->heard_relay = omc_now_us();
    return 1;
  }
  if (!u->from.sin_port || u->from.sin_addr.s_addr == INADDR_ANY || (u->fixed && !u->n_to))
    return 0;
  if (u->n_to && !listed(&u->from, u->to, u->n_to)) {
    if (u->migrate && newest) challenge(u, s, now);
    return 0; /* no dispatch or replies on an unconfirmed path */
  }
  set_direct(u);
  return 1;
}

void omc_udp_accept(omc_udp* u) {
  if (!u->fresh) return;
  u->fresh = 0;
  accept_route(u, NULL, 0, omc_now_us());
}

int omc_udp_path(const omc_udp* u) {
  uint64_t now = omc_now_us();
  return (u->heard_direct && now - u->heard_direct < PATH_US ? OMC_PATH_DIRECT : 0) |
         (u->heard_relay && now - u->heard_relay < PATH_US ? OMC_PATH_RELAY : 0);
}

void omc_udp_say_path(omc_udp* u, const omc_session* s) {
  int p = omc_udp_path(u);
  omc_stats st = {sizeof st};
  p = p & OMC_PATH_DIRECT ? OMC_PATH_DIRECT : p; /* direct carries it whenever it is open */
  if (!p || !s) return;
  {
    const struct sockaddr_in* a = p == OMC_PATH_RELAY ? &u->relay : u->relay_id_len ? &u->direct : &u->to[0];
    omc_evidence* e = omc_session_evidence(s);
    if (p != u->logged_path || !same_address(a, &u->logged) || !e->address[0]) {
      const uint8_t* ip = (const uint8_t*)&a->sin_addr.s_addr;
      char address[22];
      snprintf(address, sizeof address, "%u.%u.%u.%u:%u", ip[0], ip[1], ip[2], ip[3], ntohs(a->sin_port));
      omc_evidence_peer(e, p == OMC_PATH_DIRECT ? "direct" : "relay", address);
      u->logged = *a, u->logged_path = p;
    }
  }
  if (p == u->said) return;
  omc_get_stats(s, &st);
  if (!st.rtt_us) return; /* say it once the round trip is measured */
  u->said = p;
  if (u->peer < 0)
    fprintf(stderr, "omc: path %s peer=? rtt=%u\n", p == OMC_PATH_DIRECT ? "direct" : "relay",
            (unsigned)((st.rtt_us + 500) / 1000));
  else
    fprintf(stderr, "omc: path %s peer=%d rtt=%u\n", p == OMC_PATH_DIRECT ? "direct" : "relay", u->peer,
            (unsigned)((st.rtt_us + 500) / 1000));
  fflush(stderr);
}

static void poll_packets(omc_udp* u, omc_session* s, uint32_t wait_us, const uint64_t* clock) {
  uint8_t b[OMC_PACKET];
  size_t n;
  int most = 1000; /* a flood must not stop the game */
  for (; most-- && (n = read_packet(u, b, wait_us, 1)); wait_us = 0) {
    uint64_t now = clock ? *clock : omc_now_us();
    if (n == OMC_PATH_PACKET) take_path(u, s, b, now);
    else {
      int result = omc_receive_routed(s, b, n, now, accept_route, u);
      if (result < 0) reject_migration(u, s, result);
    }
  }
  omc_udp_say_path(u, s);
}

void omc_udp_poll(omc_udp* u, omc_session* s, uint32_t wait_us) {
  poll_packets(u, s, wait_us, NULL);
}

void omc_udp_poll_at(omc_udp* u, omc_session* s, uint64_t now) {
  poll_packets(u, s, 0, &now);
}

uint64_t omc_now_us(void) {
#ifdef _WIN32
  LARGE_INTEGER f, t;
  QueryPerformanceFrequency(&f), QueryPerformanceCounter(&t);
  return (uint64_t)(t.QuadPart / f.QuadPart) * 1000000u +
         (uint64_t)(t.QuadPart % f.QuadPart) * 1000000u / (uint64_t)f.QuadPart;
#else
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
#endif
}

/* One socket, one election per pair. The v4 session owns the control stream,
 * sequence allocator, ACKs and resends. Its read callback has to authenticate
 * independently before it can learn a route or issue a migration challenge. */
typedef struct {
  struct sockaddr_in cand[MAX_TO], direct, pending, relay;
  uint8_t count, seat, rx[32], tx[32], nonce[16];
  uint8_t legacy_id[32], legacy_key[32];
  uint64_t heard_direct, heard_relay, challenge_at, sent_at;
  uint32_t top;
  uint64_t seen;
} mesh_path;

typedef struct {
  omc_udp* socket;
  omc_udp seats[OMC_MAX_PEERS]; /* one join timer per distinct relay address */
  mesh_path paths[OMC_MAX_PEERS];
  uint8_t local, n, id[16], migrate;
} udp_mesh;

static void mesh_done(void* ctx) {
  udp_mesh* m = ctx;
  omc_udp_free(m->socket);
  crypto_wipe(m, sizeof *m);
  free(m);
}

static void mesh_write(udp_mesh* m, const struct sockaddr_in* to, const void* b, size_t len) {
  sendto(m->socket->fd, (const char*)b, (int)len, 0, (const struct sockaddr*)to, sizeof *to);
}

static void mesh_send(void* ctx, uint8_t to, const void* data, size_t len) {
  udp_mesh* m = ctx;
  const uint8_t* b = data;
  mesh_path* p;
  uint64_t now = omc_now_us();
  int d, r, choose, i;
  if (!b || len < 34 || len > OMC_PACKET || to >= m->n || to == m->local ||
      memcmp(b, "OMC1", 4) || memcmp(b + 8, m->id, 8) || b[24] != m->local || b[25] != to) return;
  p = &m->paths[to];
  if (p->seat != OMC_NO_PEER) {
    omc_udp* seat = &m->seats[p->seat];
    if (!seat->join_at || now - seat->join_at >= (seat->relay_joined ? KEEP_JOIN_US : JOIN_US))
      send_join(seat, now);
  }
  choose = m->local < to;
  d = p->heard_direct && now - p->heard_direct < PATH_US;
  r = p->heard_relay && now - p->heard_relay < PATH_US;
  if (d) mesh_write(m, &p->direct, b, len);
  else if (choose || !r)
    for (i = 0; i < p->count; i++) mesh_write(m, &p->cand[i], b, len);
  if (p->relay.sin_port && (!d || (!choose && r))) mesh_write(m, &p->relay, b, len);
}

static int mesh_tag(const uint8_t key[32], const uint8_t* b, size_t len) {
  uint8_t h[32];
  omc_hmac_sha256(key, 32, b, len - 8, h);
  return same_bytes(h, b + len - 8, 8);
}

static int mesh_relay(const udp_mesh* m, const struct sockaddr_in* a) {
  int i;
  for (i = 0; i < m->n; i++)
    if (same_address(a, &m->paths[i].relay)) return 1;
  return 0;
}

enum { OMU1_SIZE = 7 + 16 + OMC_NONCE + 8 };

static void mesh_probe(udp_mesh* m, uint8_t peer, const struct sockaddr_in* to,
                       uint8_t kind, const uint8_t* nonce) {
  uint8_t b[OMU1_SIZE], h[32];
  memcpy(b, "OMU1", 4);
  b[4] = kind, b[5] = m->local, b[6] = peer;
  memcpy(b + 7, m->id, 16);
  memcpy(b + 23, nonce, OMC_NONCE);
  omc_hmac_sha256(m->paths[peer].tx, 32, b, sizeof b - 8, h);
  memcpy(b + sizeof b - 8, h, 8);
  mesh_write(m, to, b, sizeof b);
}

static int mesh_known(const mesh_path* p, const struct sockaddr_in* a) {
  return p->direct.sin_port ? same_address(a, &p->direct) : listed(a, p->cand, p->count);
}

static void mesh_proof(udp_mesh* m, const uint8_t* b, const struct sockaddr_in* a, uint64_t now) {
  uint8_t from = b[5];
  mesh_path* p;
  if (from >= m->n || from == m->local || b[6] != m->local || memcmp(b + 7, m->id, 16) ||
      mesh_relay(m, a)) return;
  p = &m->paths[from];
  if (!p->count || !mesh_tag(p->rx, b, OMU1_SIZE)) return;
  if (b[4] == OMC_CHALLENGE && mesh_known(p, a))
    mesh_probe(m, from, a, OMC_RESPONSE, b + 23);
  if (b[4] == OMC_RESPONSE && m->migrate && p->pending.sin_port && same_address(&p->pending, a) &&
      now - p->challenge_at < CHALLENGE_US && same_bytes(p->nonce, b + 23, OMC_NONCE)) {
    p->pending.sin_port = 0;
    p->direct = p->cand[0] = *a;
    p->count = 1;
    p->heard_direct = now;
  }
}

/* 2 = newest, 1 = unseen reordered, 0 = duplicate, stale or ambiguous. */
static int mesh_fresh(mesh_path* p, uint32_t seq) {
  uint32_t delta = seq - p->top;
  if (!p->seen || (delta && delta < 0x80000000u)) {
    p->seen = delta >= 64 ? 1 : (p->seen << delta) | 1;
    p->top = seq;
    return 2;
  }
  delta = p->top - seq;
  if (delta >= 64 || ((p->seen >> delta) & 1)) return 0;
  p->seen |= (uint64_t)1 << delta;
  return 1;
}

static int mesh_route(udp_mesh* m, const uint8_t* b, size_t len, const struct sockaddr_in* a,
                      uint64_t now) {
  uint8_t from = b[24];
  mesh_path* p;
  int relay, known, fresh;
  if (from >= m->n || from == m->local || b[25] != m->local || memcmp(b + 8, m->id, 8)) return 0;
  p = &m->paths[from];
  relay = same_address(a, &p->relay);
  known = mesh_known(p, a);
  if (!relay && (mesh_relay(m, a) || !p->count || (!known && !m->migrate))) return 0;
  if (!mesh_tag(p->rx, b, len)) return 0;
  fresh = mesh_fresh(p, get32(b + 16));
  if (!fresh) return 0;
  if (relay) {
    p->heard_relay = now;
    return OMC_PATH_RELAY;
  }
  if (known) {
    p->direct = *a;
    p->heard_direct = now;
    return OMC_PATH_DIRECT;
  }
  /* A candidate can trigger a proof, never delivery or a liveness update. */
  if (fresh != 2 || (p->sent_at && now - p->sent_at < RETRY_US)) return 0;
  if (!same_address(a, &p->pending) || now - p->challenge_at >= CHALLENGE_US) {
    p->pending.sin_port = 0;
    if (omc_random(p->nonce, OMC_NONCE)) return 0;
    p->pending = *a;
    p->challenge_at = now;
  }
  p->sent_at = now;
  mesh_probe(m, from, a, OMC_CHALLENGE, p->nonce);
  return 0;
}

/* Let admission reject an authenticated incompatible HELLO. A forced
 * legacy offer lacks a machine ID, so bind it to a configured direct
 * source and that pair's legacy MAC. Never learn a route from an offer. */
static int mesh_incompatible(const udp_mesh* m, const uint8_t* b, size_t n,
                             const struct sockaddr_in* a) {
  int i;
  if (b[5] != 1 || mesh_relay(m, a)) return -1;
  for (i = 0; i < m->n; i++) {
    const mesh_path* p = &m->paths[i];
    if (i == m->local || !mesh_known(p, a)) continue;
    if (b[3] == '0' && !memcmp(b + 8, p->legacy_id, 8) && mesh_tag(p->legacy_key, b, n)) return i;
    if (n >= 34 && b[24] == i && b[25] == m->local && !memcmp(b + 8, m->id, 8) &&
        mesh_tag(p->rx, b, n)) return i;
  }
  return -1;
}

static size_t mesh_read(void* ctx, uint8_t* from, uint8_t* path, void* data, size_t cap) {
  udp_mesh* m = ctx;
  uint8_t b[OMC_PACKET + 1]; /* detect truncated oversized datagrams */
  struct pollfd fd;
  int budget = 128;
  if (!data || !from || !path) return 0;
  fd.fd = m->socket->fd, fd.events = POLLIN;
  while (budget-- && WSAPoll(&fd, 1, 0) > 0) {
    struct sockaddr_in a;
    socklen_t alen = sizeof a;
    int n = (int)recvfrom(fd.fd, (char*)b, sizeof b, 0, (struct sockaddr*)&a, &alen);
    uint64_t now = omc_now_us();
    int i, route;
    if (n < 4 || n > OMC_PACKET || !a.sin_port || a.sin_addr.s_addr == INADDR_ANY) continue;
    if (!memcmp(b, "OMCP", 4)) {
      for (i = 0; i < m->n; i++) {
        omc_udp* seat = &m->seats[i];
        if (seat->relay_id_len && same_address(&a, &seat->relay)) {
          seat->from = a;
          take_probe(seat, b, (size_t)n);
          break;
        }
      }
    } else if (n == OMU1_SIZE && !memcmp(b, "OMU1", 4)) mesh_proof(m, b, &a, now);
    else if (n >= 32 && (size_t)n <= cap && !memcmp(b, "OMC", 3) && b[3] != '1' &&
             (i = mesh_incompatible(m, b, (size_t)n, &a)) >= 0) {
      memcpy(data, b, (size_t)n);
      *from = (uint8_t)i, *path = OMC_PATH_DIRECT;
      return (size_t)n;
    } else if (n >= 34 && (size_t)n <= cap && !memcmp(b, "OMC1", 4) &&
             (route = mesh_route(m, b, (size_t)n, &a, now))) {
      memcpy(data, b, (size_t)n);
      *from = b[24], *path = (uint8_t)route;
      return (size_t)n;
    }
  }
  return 0;
}

static int mesh_address(const char s[22], struct sockaddr_in* a) {
  return !memchr(s, 0, 22) || parse_address(s, a) || a->sin_addr.s_addr == INADDR_ANY;
}

static int mesh_init_path(udp_mesh* m, const omc_pair_v4* pair, const omc_route_v4* r) {
  uint8_t i = pair->peer_id, bytes[27];
  mesh_path* p = &m->paths[i];
  int j;
  if (r->n_direct > MAX_TO || r->relay_kind > OMC_RELAY_TURN) return 1;
  omc_hmac_sha256(pair->pair_secret, 32, "omc id", 6, p->legacy_id);
  omc_hmac_sha256(pair->pair_secret, 32, "omc key", 7, p->legacy_key);
  memcpy(bytes, "omc1 link", 9);
  memcpy(bytes + 9, m->id, 16);
  bytes[25] = i, bytes[26] = m->local;
  omc_hmac_sha256(pair->pair_secret, 32, bytes, sizeof bytes, p->rx);
  bytes[25] = m->local, bytes[26] = i;
  omc_hmac_sha256(pair->pair_secret, 32, bytes, sizeof bytes, p->tx);
  p->count = r->n_direct;
  if (getenv("OMC_TEST_FORCE_RELAY") && !strcmp(getenv("OMC_TEST_FORCE_RELAY"), "1")) p->count = 0;
  for (j = 0; j < p->count; j++)
    if (mesh_address(r->direct[j], &p->cand[j])) return 1;
  p->seat = OMC_NO_PEER;
  if (!r->relay_kind) return !p->count;
  if (mesh_address(r->relay, &p->relay)) return 1;
  if (r->relay_kind == OMC_RELAY_SEAT) {
    omc_udp* seat = &m->seats[i];
    for (j = 0; j < m->n; j++) {
      if (same_address(&m->seats[j].relay, &p->relay)) {
        p->seat = (uint8_t)j;
        return !same_bytes(m->seats[j].relay_key, r->seat_key, 32);
      }
    }
    p->seat = i;
    seat->fd = m->socket->fd;
    seat->relay = p->relay;
    seat->n_peers = m->n, seat->machine = m->local;
    memcpy(seat->relay_id, m->id, 16), seat->relay_id_len = 16;
    memcpy(seat->relay_key, r->seat_key, 32), seat->relay_key_len = 32;
  }
  return 0;
}

int omc_udp_mesh_v4(const omc_config_v4* c, uint16_t port, const omc_route_v4 routes[OMC_MAX_PEERS],
                    int migrate, omc_callbacks_v4* cb) {
  const uint8_t *v, *ticket;
  size_t len, k;
  uint32_t size;
  int i, j;
  uint8_t seen = 0;
  udp_mesh* m;
  if (!c || c->struct_size != sizeof *c || c->roster.struct_size != sizeof c->roster ||
      !cb || cb->struct_size != sizeof *cb || !routes || !c->pairs || !c->ticket ||
      c->ticket_len > 16384 || c->roster.n_peers < 2 || c->roster.n_peers > OMC_MAX_PEERS ||
      c->local_peer >= c->roster.n_peers || c->n_pairs != (size_t)c->roster.n_peers - 1) return 1;
  /* The session validates T before starting I/O. Here we need only its immutable ID. */
  ticket = c->ticket, len = c->ticket_len;
  for (i = 1; i <= 3; i++) if (next_field(&ticket, &len, &v, &size) != i) return 1;
  if (size != 16 || !(m = calloc(1, sizeof *m))) return 1;
  m->socket = open_udp(port);
  if (!m->socket) goto bad;
  m->n = c->roster.n_peers, m->local = c->local_peer, m->migrate = !!migrate;
  memcpy(m->id, v, 16);
  for (k = 0; k < c->n_pairs; k++) {
    for (j = 0; j < (int)k; j++)
      if (!memcmp(c->pairs[k].pair_secret, c->pairs[j].pair_secret, 32)) goto bad;
    i = c->pairs[k].peer_id;
    if (i >= m->n || i == m->local || (seen & (1u << i)) ||
        mesh_init_path(m, &c->pairs[k], &routes[i])) goto bad;
    seen |= (uint8_t)(1u << i);
  }
  for (i = 0; i < m->n; i++)
    for (j = 0; j < m->paths[i].count; j++)
      if (mesh_relay(m, &m->paths[i].cand[j])) goto bad;
  cb->ctx = m, cb->send = mesh_send, cb->read = mesh_read, cb->done = mesh_done;
  return 0;
bad:
  mesh_done(m);
  return 1;
}
