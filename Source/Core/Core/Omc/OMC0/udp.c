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
#include "udp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bytes.h"
#include "omc/hash.h"

#define MAX_TO 4

struct omc0_udp {
  SOCKET fd;
  uint8_t secret[OMC_SECRET];
  struct sockaddr_in to[MAX_TO]; /* every address that may be theirs, until one answers */
  int n_to;
  struct sockaddr_in cand[MAX_TO + 1]; /* matchmade: every address go gave, the relay last */
  int n_cand;
  struct sockaddr_in from; /* the packet just read */
  int fresh;               /* and it may still be answered */
  int fixed;               /* matchmade: take packets only from cand[], never another address */
  struct sockaddr_in probe; /* the matchmaker's probe address, while queued */
  uint8_t queue[64], key[64];
  size_t queue_len, key_len;
  struct sockaddr_in seen; /* our address as the matchmaker saw it; port 0 = not yet */
  struct sockaddr_in relay; /* the go's relay, while it may carry the match */
  uint8_t relay_id[64], relay_key[64], machine;
  size_t relay_id_len, relay_key_len; /* 0 = no relay */
  uint8_t cookie[8]; /* the relay's, for our address; zeros until it gives one */
  int relay_joined;
  uint64_t join_at;
  uint64_t heard_direct, heard_relay; /* when a real session packet last came each way; 0 = never */
  struct sockaddr_in direct;          /* and from where, directly */
  int peer;                           /* their seat (machine), -1 = not known */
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

static omc0_udp* open_udp(uint16_t port) {
  struct sockaddr_in a;
  omc0_udp* u = (omc0_udp*)calloc(1, sizeof *u);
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
    omc0_udp_free(u);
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

omc0_udp* omc0_udp_host(uint16_t port, const char* public_address, char code[OMC_CODE]) {
  uint8_t b[OMC_SECRET + MAX_TO * 6 + 1], h[32], more[8];
  struct sockaddr_in a;
  socklen_t len = sizeof a;
  unsigned ip[4], p;
  size_t n = OMC_SECRET, i, n_more;
  omc0_udp* u = open_udp(port);
  if (u) u->peer = 1; /* the host is machine 0 */
  if (!u) return NULL;
  if (omc_random(u->secret, OMC_SECRET) || getsockname(u->fd, (struct sockaddr*)&a, &len)) {
    omc0_udp_free(u);
    return NULL;
  }
  memcpy(b, u->secret, OMC_SECRET);
  own_address(b + n), memcpy(b + n + 4, &a.sin_port, 2), n += 6;
  n_more = more_addresses(b + OMC_SECRET, more);
  for (i = 0; i < n_more; i += 4, n += 6) memcpy(b + n, more + i, 4), memcpy(b + n + 4, &a.sin_port, 2);
  if (public_address) {
    if (sscanf(public_address, "%u.%u.%u.%u:%u", &ip[0], &ip[1], &ip[2], &ip[3], &p) != 5 ||
        (ip[0] | ip[1] | ip[2] | ip[3]) > 255 || p > 65535) {
      omc0_udp_free(u);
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

int omc0_code_secret(const char* code, uint8_t secret[OMC_SECRET]) {
  uint8_t b[MAX_CODE];
  if (!read_code(code, b)) return 1;
  memcpy(secret, b, OMC_SECRET);
  return 0;
}

uint64_t omc0_clock_now_us(omc0_clock clock) {
  return clock.read_us ? clock.read_us(clock.ctx) : omc0_now_us();
}

void omc0_link_poll(const omc0_link* l, omc0_session* s, uint32_t wait_us) {
  omc0_clock host = {0};
  omc0_link_poll_clock(l, s, wait_us, host);
}

void omc0_link_poll_clock(const omc0_link* l, omc0_session* s, uint32_t wait_us, omc0_clock clock) {
  uint8_t b[OMC_PACKET];
  size_t n;
  int most = 1000; /* a link that always has something must not stop the game */
  for (; most-- && (n = l->read(l->ctx, b, wait_us)); wait_us = 0)
    if (n <= sizeof b) omc0_receive(s, b, n, omc0_clock_now_us(clock));
}

omc0_udp* omc0_udp_join(const char* code) {
  uint8_t b[MAX_CODE];
  size_t n = read_code(code, b), i;
  omc0_udp* u;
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

omc0_udp* omc0_udp_open(uint16_t port) {
  omc0_udp* u = open_udp(port);
  if (u && omc_random(u->secret, OMC_SECRET)) omc0_udp_free(u), u = NULL;
  return u;
}

/* The packet so far, with its 8-byte MAC added. Returns the full length. */
static size_t probe_mac(const omc0_udp* u, uint8_t* b, size_t n) {
  uint8_t h[32];
  omc_hmac_sha256(u->key, u->key_len, b, n, h);
  memcpy(b + n, h, 8);
  return n + 8;
}

static size_t probe_head(const omc0_udp* u, uint8_t* b, int type) {
  memcpy(b, "OMCP", 4), b[4] = 0, b[5] = (uint8_t)type, b[6] = (uint8_t)u->queue_len;
  memcpy(b + 7, u->queue, u->queue_len);
  return 7 + u->queue_len;
}

int omc0_udp_probe(omc0_udp* u, const char* address, const char* queue, const void* key,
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
static size_t relay_packet(const omc0_udp* u, uint8_t* b, int type) {
  uint8_t h[32];
  size_t n = 7 + u->relay_id_len;
  memcpy(b, "OMCP", 4), b[4] = 0, b[5] = (uint8_t)type, b[6] = (uint8_t)u->relay_id_len;
  memcpy(b + 7, u->relay_id, u->relay_id_len), b[n++] = u->machine;
  memcpy(b + n, u->cookie, 8), n += 8;
  omc_hmac_sha256(u->relay_key, u->relay_key_len, b, n, h);
  memcpy(b + n, h, 8);
  return n + 8;
}

static void send_join(omc0_udp* u, uint64_t now) {
  uint8_t b[RELAY_PACKET];
  size_t n = relay_packet(u, b, JOIN);
  u->join_at = now;
  sendto(u->fd, (const char*)b, (int)n, 0, (struct sockaddr*)&u->relay, sizeof u->relay);
}

static int take_probe(omc0_udp* u, const uint8_t* p, size_t n) {
  uint8_t b[7 + 64 + 6 + 8];
  size_t at;
  if (n < 4 || memcmp(p, "OMCP", 4)) return 0;
  if (u->relay_id_len && same_address(&u->from, &u->relay)) {
    uint8_t want[RELAY_PACKET], old[8];
    size_t m = 7 + u->relay_id_len + 1 + 8 + 8;
    at = m - 16;
    if (n != m) return 1;
    if (p[5] == COOKIE) { /* a cookie for our address: join again with it, at once if it is new */
      memcpy(old, u->cookie, 8), memcpy(u->cookie, p + at, 8);
      relay_packet(u, want, COOKIE);
      if (memcmp(want, p, m)) memcpy(u->cookie, old, 8);
      else if (memcmp(old, u->cookie, 8)) u->relay_joined = 0, send_join(u, omc0_now_us());
    } else if (relay_packet(u, want, JOINED) == m && !memcmp(want, p, m)) {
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

int omc0_udp_seen(const omc0_udp* u, char address[22]) {
  const uint8_t* ip = (const uint8_t*)&u->seen.sin_addr.s_addr;
  if (!u->seen.sin_port) return 0;
  snprintf(address, 22, "%u.%u.%u.%u:%u", ip[0], ip[1], ip[2], ip[3], ntohs(u->seen.sin_port));
  return 1;
}

int omc0_udp_peers(omc0_udp* u, const char* const* addresses, int n) {
  struct sockaddr_in a[MAX_TO];
  int i;
  if (!u || n < 1 || n > MAX_TO || u->relay_id_len) return 1; /* peers first, then the relay */
  for (i = 0; i < n; i++)
    if (parse_address(addresses[i], &a[i])) return 1;
  if (getenv("OMC_TEST_FORCE_RELAY") && !strcmp(getenv("OMC_TEST_FORCE_RELAY"), "1")) {
    /* Test switch, never set by games: keep no direct entry, so only the relay (omc0_udp_relay) carries it. */
    fprintf(stderr, "omc: OMC_TEST_FORCE_RELAY=1: %d direct entries skipped, relay only\n", n);
    u->n_to = u->n_cand = 0, u->fixed = 1, u->queue_len = 0;
    return 0;
  }
  memcpy(u->to, a, sizeof a[0] * (size_t)n), u->n_to = n, u->fixed = 1;
  memcpy(u->cand, a, sizeof a[0] * (size_t)n), u->n_cand = n;
  u->queue_len = 0; /* queued no more */
  return 0;
}

int omc0_udp_relay(omc0_udp* u, const char* address, const void* id, size_t id_len, int machine,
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
  send_join(u, omc0_now_us());
  return 0;
}

void omc0_udp_free(omc0_udp* u) {
  if (!u) return;
  if (u->fd != INVALID_SOCKET) closesocket(u->fd);
  free(u);
}

const void* omc0_udp_secret(const omc0_udp* u) { return u->secret; }

void omc0_udp_send(void* udp, const void* p, size_t len) {
  omc0_udp* u = (omc0_udp*)udp;
  /* A host knows nobody yet when it refuses someone, from inside omc0_receive: answer the sender. */
  int i, n = u->n_to ? u->n_to : u->fresh;
  if (u->relay_id_len) {
    /* Two paths. Machine 0 picks: direct while it hears them directly, else every path. Machine 1
     * answers on each path it hears them on (every path until it hears them at all). Both settle on
     * direct when it works both ways, and on the relay otherwise. docs/RELAY.md */
    uint64_t now = omc0_now_us();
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

/* What a read does with a packet once it is in, sender in u->from. */
static size_t take(omc0_udp* u, uint8_t packet[OMC_PACKET], int n) {
  if (n <= 0 || take_probe(u, packet, (size_t)n)) return 1; /* 1: nothing useful, but there may be more */
  if (u->fixed) { /* matchmade: only from an address the matchmaker gave */
    int i, listed = 0;
    for (i = 0; i < u->n_cand; i++) listed |= same_address(&u->from, &u->cand[i]);
    if (!listed) return 1;
  }
  u->fresh = 1;
  return (size_t)n;
}

size_t omc0_udp_read(omc0_udp* u, uint8_t packet[OMC_PACKET], uint32_t wait_us) {
  struct pollfd p;
  socklen_t len = sizeof u->from;
  int n;
  p.fd = u->fd, p.events = POLLIN, p.revents = 0;
  u->fresh = 0;
  if (WSAPoll(&p, 1, (int)(wait_us / 1000)) < 1) return 0;
  n = (int)recvfrom(u->fd, (char*)packet, OMC_PACKET, 0, (struct sockaddr*)&u->from, &len);
  return take(u, packet, n);
}

size_t omc0_udp_recv(omc0_udp* u, uint8_t packet[OMC_PACKET], omc0_udp_from* from, uint32_t wait_us) {
  struct pollfd p;
  struct sockaddr_in a;
  socklen_t len = sizeof a;
  int n;
  p.fd = u->fd, p.events = POLLIN, p.revents = 0;
  if (WSAPoll(&p, 1, (int)(wait_us / 1000)) < 1) return 0;
  memset(&a, 0, sizeof a);
  n = (int)recvfrom(u->fd, (char*)packet, OMC_PACKET, 0, (struct sockaddr*)&a, &len);
  if (n <= 0) return 0;
  memcpy(from->addr, &a, sizeof a < sizeof from->addr ? sizeof a : sizeof from->addr);
  return (size_t)n;
}

size_t omc0_udp_take(omc0_udp* u, uint8_t packet[OMC_PACKET], size_t n, const omc0_udp_from* from) {
  u->fresh = 0;
  memset(&u->from, 0, sizeof u->from);
  memcpy(&u->from, from->addr, sizeof u->from < sizeof from->addr ? sizeof u->from : sizeof from->addr);
  return take(u, packet, (int)n);
}

int omc0_udp_has_destination(const omc0_udp* u) {
  return u->n_to || u->relay_id_len;
}

void omc0_udp_accept(omc0_udp* u) {
  uint64_t now;
  if (!u->fresh) return;
  now = omc0_now_us();
  if (!u->relay_id_len) {
    u->to[0] = u->from, u->n_to = 1, u->heard_direct = now;
    return;
  }
  if (same_address(&u->from, &u->relay)) u->heard_relay = now;
  else u->heard_direct = now, u->direct = u->from;
}

int omc0_udp_path(const omc0_udp* u) {
  uint64_t now = omc0_now_us();
  return (u->heard_direct && now - u->heard_direct < PATH_US ? OMC_PATH_DIRECT : 0) |
         (u->heard_relay && now - u->heard_relay < PATH_US ? OMC_PATH_RELAY : 0);
}

void omc0_udp_say_path(omc0_udp* u, const omc0_session* s) {
  int p = omc0_udp_path(u);
  omc0_stats st;
  p = p & OMC_PATH_DIRECT ? OMC_PATH_DIRECT : p; /* direct carries it whenever it is open */
  if (!p || p == u->said || !s) return;
  omc0_get_stats(s, &st);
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

void omc0_udp_poll(omc0_udp* u, omc0_session* s, uint32_t wait_us) {
  uint8_t b[OMC_PACKET];
  size_t n;
  int most = 1000; /* a flood must not stop the game */
  for (; most-- && (n = omc0_udp_read(u, b, wait_us)); wait_us = 0)
    if (omc0_receive(s, b, n, omc0_now_us())) omc0_udp_accept(u);
  omc0_udp_say_path(u, s);
}

uint64_t omc0_now_us(void) {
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
