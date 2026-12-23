/* The matchmade path over real sockets on this computer: probe, seen, peers, both sides sending at once.
 * The matchmaker here is a plain socket, so the probe format is checked byte by byte.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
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
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#define SOCKET int
#define closesocket close
#define WSAPoll poll
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "omc/hash.h"
#include "omc/udp.h"
#include "omc/mesh.h"
#include "../src/evidence.h"
#include "../src/fields.h"

static int failed;
#define CHECK(x) \
  do { \
    if (!(x)) printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x), failed = 1; \
  } while (0)

static SOCKET raw_open(struct sockaddr_in* at) {
  socklen_t n = sizeof *at;
  SOCKET fd = socket(AF_INET, SOCK_DGRAM, 0);
  memset(at, 0, sizeof *at);
  at->sin_family = AF_INET, at->sin_addr.s_addr = htonl(0x7f000001u);
  bind(fd, (struct sockaddr*)at, sizeof *at);
  getsockname(fd, (struct sockaddr*)at, &n);
  return fd;
}

static int raw_read(SOCKET fd, uint8_t* b, size_t cap, struct sockaddr_in* from, int wait_ms) {
  struct pollfd p;
  socklen_t n = sizeof *from;
  p.fd = fd, p.events = POLLIN, p.revents = 0;
  if (WSAPoll(&p, 1, wait_ms) < 1) return 0;
  return (int)recvfrom(fd, (char*)b, (int)cap, 0, (struct sockaddr*)from, &n);
}

static void text(const struct sockaddr_in* a, char out[22]) {
  const uint8_t* ip = (const uint8_t*)&a->sin_addr.s_addr;
  snprintf(out, 22, "%u.%u.%u.%u:%u", ip[0], ip[1], ip[2], ip[3], ntohs(a->sin_port));
}

static void mac(const uint8_t* key, size_t key_len, uint8_t* b, size_t n) {
  uint8_t h[32];
  omc_hmac_sha256(key, key_len, b, n, h);
  memcpy(b + n, h, 8);
}

/* What a matchmaker does with a probe: check it, note where it came from. 0 = a good probe. */
static int take(const uint8_t* p, int n, const char* queue, const uint8_t* key, size_t key_len) {
  uint8_t b[256];
  size_t q = strlen(queue), at = 7 + q;
  if (n < (int)(at + 1 + 8) || memcmp(p, "OMCP\0\1", 6) || p[6] != q || memcmp(p + 7, queue, q))
    return 1;
  if (n != (int)(at + 1 + p[at] * 6 + 8) || p[at] > 4) return 1;
  memcpy(b, p, (size_t)n - 8), mac(key, key_len, b, (size_t)n - 8);
  return memcmp(b, p, (size_t)n);
}

static void answer(SOCKET fd, const struct sockaddr_in* to, const struct sockaddr_in* seen,
                   const char* queue, const uint8_t* key, size_t key_len) {
  uint8_t b[256];
  size_t q = strlen(queue), n;
  memcpy(b, "OMCP\0\2", 6), b[6] = (uint8_t)q, memcpy(b + 7, queue, q), n = 7 + q;
  memcpy(b + n, &seen->sin_addr.s_addr, 4), memcpy(b + n + 4, &seen->sin_port, 2), n += 6;
  mac(key, key_len, b, n), n += 8;
  sendto(fd, (const char*)b, (int)n, 0, (const struct sockaddr*)to, sizeof *to);
}

typedef struct {
  omc_udp* udp;
  omc_session* s;
  int connected, left;
} side;

static void start(side* d, int host, const uint8_t* secret) {
  static const uint8_t fp[32];
  omc_config c;
  memset(&c, 0, sizeof c);
  c.struct_size = sizeof c;
  c.host = host, c.secret = secret, c.secret_len = 16, c.profile = "toy@0", c.build = "test";
  c.input_bytes = 1, c.hash_every = 30, c.frame_us = 16683, c.max_prediction = 8;
  c.send = omc_udp_send, c.ctx = d->udp, c.meet_us = OMC_MEET_US;
  d->s = omc_session_new(&c);
  omc_offer_mode(d->s, "1v1", fp);
}

static void step(side* d) {
  const omc_event* e;
  int n;
  if (!d->s) return;
  omc_udp_poll(d->udp, d->s, 2000);
  for (e = omc_update(d->s, omc_now_us(), &n); n--; e++) {
    if (e->type == OMC_CONNECTED) d->connected = 1;
    if (e->type == OMC_LEFT || e->type == OMC_REJECTED) d->left = 1;
  }
}

static void run(side* d, int n, int ms) {
  uint64_t end = omc_now_us() + (uint64_t)ms * 1000;
  while (omc_now_us() < end && !(d[0].connected && d[1].connected)) {
    int i;
    for (i = 0; i < n; i++) step(&d[i]);
  }
}

/* ---- a relay, as docs/RELAY.md describes it ---- */
static const uint8_t relay_id[16] = "0123456789abcdef";
static const uint8_t no_cookie[8];

static size_t join_packet(uint8_t* b, int type, int machine, const uint8_t* cookie, const uint8_t* key) {
  memcpy(b, "OMCP\0", 5), b[5] = (uint8_t)type, b[6] = 16, memcpy(b + 7, relay_id, 16), b[23] = (uint8_t)machine;
  memcpy(b + 24, cookie, 8);
  mac(key, 16, b, 32);
  return 40;
}

/* This relay's cookie for an address: any value only it can make will do. */
static void cookie_for(const struct sockaddr_in* a, uint8_t out[8]) {
  uint8_t h[32];
  omc_hmac_sha256((const uint8_t*)"relay's own", 11, &a->sin_addr.s_addr, 4, h);
  omc_hmac_sha256(h, 32, &a->sin_port, 2, h);
  memcpy(out, h, 8);
}

typedef struct {
  SOCKET fd;
  struct sockaddr_in at[2];
  int joined[2], cookies, forwarded;
} relay;

/* One packet: a join under the right key gets a cookie for its address, and with that cookie a seat and
 * joined; anything else from a seated machine goes to the other one. */
static void relay_step(relay* r, const uint8_t* key) {
  uint8_t b[1500], want[40], c[8];
  struct sockaddr_in from;
  int n = raw_read(r->fd, b, sizeof b, &from, 0), m;
  if (n <= 0) return;
  cookie_for(&from, c);
  for (m = 0; m < 2; m++) {
    if (n != 40 || b[23] != m) continue;
    if (join_packet(want, 3, m, c, key) && !memcmp(want, b, 40)) {
      r->at[m] = from, r->joined[m] = 1, join_packet(want, 4, m, c, key);
      sendto(r->fd, (const char*)want, 40, 0, (struct sockaddr*)&from, sizeof from);
      return;
    }
    memcpy(want, b, 32), mac(key, 16, want, 32);
    if (!memcmp(want, b, 40)) { /* a good join with no cookie, or another address's */
      join_packet(want, 5, m, c, key), r->cookies++;
      sendto(r->fd, (const char*)want, 40, 0, (struct sockaddr*)&from, sizeof from);
      return;
    }
  }
  for (m = 0; m < 2; m++)
    if (r->joined[0] && r->joined[1] && r->at[m].sin_port == from.sin_port &&
        r->at[m].sin_addr.s_addr == from.sin_addr.s_addr) {
      sendto(r->fd, (const char*)b, n, 0, (struct sockaddr*)&r->at[1 - m], sizeof from), r->forwarded++;
      return;
    }
}

/* Until both connect, or for all of ms with stay. */
static void run_relay(side* d, relay* r, const uint8_t* key, int ms, int stay) {
  uint64_t end = omc_now_us() + (uint64_t)ms * 1000;
  while (omc_now_us() < end && (stay || !(d[0].connected && d[1].connected))) {
    int i;
    for (i = 0; i < 40; i++) relay_step(r, key);
    step(&d[0]), step(&d[1]);
  }
}

static void addr_of(omc_udp* u, char out[22]) {
  struct sockaddr_in a;
  socklen_t n = sizeof a;
  getsockname(*(SOCKET*)u, (struct sockaddr*)&a, &n); /* fd is omc_udp's first field */
  a.sin_addr.s_addr = htonl(0x7f000001u);
  text(&a, out);
}

/* Two sides with a relay and these direct entries (NULL: none). */
static void pair_up(side* d, const char* at, const uint8_t* key, const uint8_t* secret, int direct_0, int direct_1) {
  char a0[22], a1[22];
  const char* p[1];
  memset(d, 0, 2 * sizeof *d);
  d[0].udp = omc_udp_open(0), d[1].udp = omc_udp_open(0);
  addr_of(d[0].udp, a0), addr_of(d[1].udp, a1);
  p[0] = direct_0 ? a1 : "127.0.0.1:9";
  CHECK(!omc_udp_peers(d[0].udp, p, 1));
  p[0] = direct_1 ? a0 : "127.0.0.1:9";
  CHECK(!omc_udp_peers(d[1].udp, p, 1));
  CHECK(!omc_udp_relay(d[0].udp, at, relay_id, 16, 0, key, 16));
  CHECK(!omc_udp_relay(d[1].udp, at, relay_id, 16, 1, key, 16));
  start(&d[0], 1, secret), start(&d[1], 0, secret);
}

static void unpair(side* d) {
  omc_session_free(d[0].s), omc_session_free(d[1].s);
  omc_udp_free(d[0].udp), omc_udp_free(d[1].udp);
}

static void relayed(const uint8_t* secret) {
  static const char vector[] =
      "4f4d43500003103031323334353637383961626364656601000000000000000019480d372fb60fac";
  uint8_t key[16], other[16], b[40];
  char hex[81], at[22];
  relay r;
  side d[2];
  int i, before;
  memset(key, 7, sizeof key), memset(other, 8, sizeof other), memset(&r, 0, sizeof r), memset(d, 0, sizeof d);
  join_packet(b, 3, 1, no_cookie, key); /* the bytes docs/RELAY.md gives, and relay/'s test checks */
  for (i = 0; i < 40; i++) snprintf(hex + 2 * i, 3, "%02x", b[i]);
  if (strcmp(hex, vector)) printf("join vector %s\n", hex);
  CHECK(!strcmp(hex, vector));
  r.fd = raw_open(&r.at[0]), text(&r.at[0], at), memset(&r.at[0], 0, sizeof r.at[0]);
  d[0].udp = omc_udp_open(0), d[1].udp = omc_udp_open(0);
  CHECK(omc_udp_relay(d[0].udp, at, relay_id, 16, 2, key, 16)); /* machine 0 or 1 */
  CHECK(omc_udp_relay(d[0].udp, at, relay_id, 16, 0, key, 15)); /* key too short */
  CHECK(omc_udp_relay(d[0].udp, "1.2.3.4", relay_id, 16, 0, key, 16));

  /* A machine under the wrong key never gets in: no path, no match. */
  CHECK(!omc_udp_relay(d[0].udp, at, relay_id, 16, 0, key, 16));
  CHECK(!omc_udp_relay(d[1].udp, at, relay_id, 16, 1, other, 16));
  CHECK(omc_udp_relay(d[0].udp, at, relay_id, 16, 0, key, 16)); /* once */
  {
    const char* p[1] = {"127.0.0.1:9"};
    CHECK(omc_udp_peers(d[0].udp, p, 1)); /* peers first, then the relay */
  }
  start(&d[0], 1, secret), start(&d[1], 0, secret);
  run_relay(d, &r, key, 700, 0);
  CHECK(r.joined[0] && !r.joined[1] && r.cookies == 1 && !r.forwarded && !d[0].connected && !d[1].connected);
  unpair(d);

  /* Relay only: they meet through it, each after one cookie. */
  memset(&r.joined, 0, sizeof r.joined), r.cookies = r.forwarded = 0;
  memset(d, 0, sizeof d);
  d[0].udp = omc_udp_open(0), d[1].udp = omc_udp_open(0);
  CHECK(!omc_udp_relay(d[0].udp, at, relay_id, 16, 0, key, 16));
  CHECK(!omc_udp_relay(d[1].udp, at, relay_id, 16, 1, key, 16));
  start(&d[0], 1, secret), start(&d[1], 0, secret);
  run_relay(d, &r, key, 5000, 0);
  CHECK(d[0].connected && d[1].connected && !d[0].left && !d[1].left && r.forwarded > 0 && r.cookies == 2);
  unpair(d);

  /* Direct entries that lead nowhere, and the relay: the relay carries the match, and keeps it. */
  memset(&r.joined, 0, sizeof r.joined), r.forwarded = 0;
  pair_up(d, at, key, secret, 0, 0);
  run_relay(d, &r, key, 5000, 0);
  CHECK(d[0].connected && d[1].connected && r.forwarded > 0);
  before = r.forwarded;
  run_relay(d, &r, key, 1000, 1);
  CHECK(r.forwarded > before && !d[0].left && !d[1].left);
  unpair(d);

  /* Both paths open: they race, then settle on direct, and the relay goes quiet. */
  memset(&r.joined, 0, sizeof r.joined), r.forwarded = 0;
  pair_up(d, at, key, secret, 1, 1);
  run_relay(d, &r, key, 5000, 0);
  CHECK(d[0].connected && d[1].connected);
  run_relay(d, &r, key, 4000, 1);
  before = r.forwarded;
  run_relay(d, &r, key, 1000, 1);
  CHECK(r.forwarded == before && !d[0].left && !d[1].left);
  unpair(d);

  /* The other game boots 25 s after ours (OMC_MEET_US counts from our own session start): it still meets,
   * over the relay, with direct entries that lead nowhere. */
  {
    const char* p[1] = {"127.0.0.1:9"};
    memset(&r.joined, 0, sizeof r.joined), r.forwarded = 0;
    memset(d, 0, sizeof d);
    d[0].udp = omc_udp_open(0);
    CHECK(!omc_udp_peers(d[0].udp, p, 1) && !omc_udp_relay(d[0].udp, at, relay_id, 16, 0, key, 16));
    start(&d[0], 1, secret);
    run_relay(d, &r, key, 25000, 1);
    CHECK(!d[0].left && !d[0].connected);
    d[1].udp = omc_udp_open(0);
    CHECK(!omc_udp_peers(d[1].udp, p, 1) && !omc_udp_relay(d[1].udp, at, relay_id, 16, 1, key, 16));
    start(&d[1], 0, secret);
    run_relay(d, &r, key, 5000, 0);
    CHECK(d[0].connected && d[1].connected && !d[0].left && !d[1].left && r.forwarded > 0);
    unpair(d);
  }

  closesocket(r.fd);
}

/* Real loopback sources, with an injected clock for replay and challenge deadlines. */
enum fault { GOOD, BAD_MAC, WRONG_ID, REFLECTED };

static void deliver(side* d, SOCKET fd, const uint8_t* b, int n, uint64_t now) {
  struct sockaddr_in to;
  socklen_t len = sizeof to;
  struct pollfd ready;
  ready.fd = *(SOCKET*)d->udp, ready.events = POLLIN, ready.revents = 0;
  getsockname(ready.fd, (struct sockaddr*)&to, &len);
  to.sin_addr.s_addr = htonl(0x7f000001u);
  CHECK(sendto(fd, (const char*)b, n, 0, (struct sockaddr*)&to, len) == n);
  CHECK(WSAPoll(&ready, 1, 500) == 1);
  omc_udp_poll_at(d->udp, d->s, now);
}

static void sync_from(side* d, SOCKET fd, uint32_t seq, uint64_t now, enum fault fault,
                      const uint8_t* secret) {
  uint8_t b[48] = {0}, key[32];
  uint32_t wire = htonl(seq);
  memcpy(b, "OMC0", 4), b[5] = 33, b[6] = fault != REFLECTED;
  memcpy(b + 16, &wire, 4);
  omc_hmac_sha256(secret, 16, "omc id", 6, key);
  memcpy(b + 8, key, 8);
  if (fault == WRONG_ID) b[8] ^= 1;
  omc_hmac_sha256(secret, 16, "omc key", 7, key);
  mac(key, sizeof key, b, 40);
  if (fault == BAD_MAC) b[47] ^= 1;
  deliver(d, fd, b, sizeof b, now);
}

static void check_route(side* d, SOCKET current, SOCKET other) {
  struct sockaddr_in from;
  uint8_t reply[OMC_PACKET];
  omc_udp_send(d->udp, "ping", 4);
  CHECK(raw_read(current, reply, sizeof reply, &from, 500) == 4 && !memcmp(reply, "ping", 4));
  CHECK(!raw_read(other, reply, sizeof reply, &from, 0));
}

static void get_challenge(SOCKET fd, uint8_t b[30], const uint8_t key[32]) {
  struct sockaddr_in from;
  uint8_t h[32];
  CHECK(raw_read(fd, b, 30, &from, 500) == 30);
  CHECK(!memcmp(b, "OMU0\1\0", 6));
  omc_hmac_sha256(key, 32, b, 22, h);
  CHECK(!memcmp(b + 22, h, 8));
}

static void migration_security(const uint8_t* secret) {
  struct sockaddr_in a;
  SOCKET fd[18];
  char first[22];
  const char* addr = first;
  side d = {0};
  omc_stats st = {sizeof st};
  uint8_t b[30] = {0}, key[32], previous[30];
  int i, n;
  omc_hmac_sha256(secret, 16, "omc key", 7, key);
  for (i = 0; i < 18; i++) fd[i] = raw_open(&a);
  text(&a, first); /* fd[17] */
  d.udp = omc_udp_open(0);
  start(&d, 1, secret);
  omc_update(d.s, 0, &n);
  CHECK(!omc_udp_peers(d.udp, &addr, 1));
  omc_udp_set_migration(d.udp, 1);
  sync_from(&d, fd[17], UINT32_MAX - 2, 0, GOOD, secret);
  sync_from(&d, fd[0], 90, 0, BAD_MAC, secret);
  sync_from(&d, fd[0], 91, 0, WRONG_ID, secret);
  sync_from(&d, fd[0], 92, 0, REFLECTED, secret);
  sync_from(&d, fd[17], UINT32_MAX, 0, GOOD, secret);
  sync_from(&d, fd[0], UINT32_MAX, 0, GOOD, secret); /* duplicate */
  check_route(&d, fd[17], fd[0]);

  /* A captured fresh packet (including wrap to zero) earns only a challenge.
   * Reflecting it, changing the type, or answering on another port cannot move us. */
  sync_from(&d, fd[0], 0, 100, GOOD, secret);
  get_challenge(fd[0], b, key);
  deliver(&d, fd[0], b, sizeof b, 110);
  b[4] = 2, b[5] = 1;
  deliver(&d, fd[0], b, sizeof b, 120);
  mac(key, sizeof key, b, 22);
  deliver(&d, fd[1], b, sizeof b, 130);
  check_route(&d, fd[17], fd[0]);
  sync_from(&d, fd[17], 0, 8000, GOOD, secret); /* original arrives after the relayed copy */
  CHECK(!omc_get_stats(d.s, &st) && st.rtt_count == 3 && st.rtt_us == 1000);
  sync_from(&d, fd[17], 0, 8100, GOOD, secret); /* only delivered once */
  sync_from(&d, fd[17], 1, 8200, GOOD, secret);
  CHECK(!omc_get_stats(d.s, &st) && st.rtt_count == 4);
  sync_from(&d, fd[0], 2, 10000, GOOD, secret); /* retry throttled */
  check_route(&d, fd[17], fd[0]);
  deliver(&d, fd[0], b, sizeof b, 2000100); /* expired */
  check_route(&d, fd[17], fd[0]);
  sync_from(&d, fd[0], UINT32_MAX - 1, 2100000, GOOD, secret); /* reordered across wrap */
  sync_from(&d, fd[0], 0, 2100000, GOOD, secret); /* spent */
  sync_from(&d, fd[0], 0x80000002u, 2100000, GOOD, secret); /* ambiguous half-range */
  check_route(&d, fd[17], fd[0]);
  memcpy(previous, b, sizeof b);
  sync_from(&d, fd[0], 3, 2200000, GOOD, secret);
  get_challenge(fd[0], b, key);
  deliver(&d, fd[0], previous, sizeof previous, 2200100); /* wrong nonce */
  check_route(&d, fd[17], fd[0]);
  b[4] = 2, b[5] = 1, mac(key, sizeof key, b, 22);
  deliver(&d, fd[0], b, sizeof b, 2200200);
  check_route(&d, fd[0], fd[17]);

  /* Sixteen confirmed moves in two seconds, then a stable seventeenth.
   * Every move can finish immediately, well before the seven-second timeout. */
  for (i = 1; i <= 17; i++) {
    uint64_t now = 3000000u + (i - 1) * 125000u;
    sync_from(&d, fd[i], 3u + i, now, GOOD, secret);
    get_challenge(fd[i], b, key);
    check_route(&d, fd[i - 1], fd[i]);
    b[4] = 2, b[5] = 1, mac(key, sizeof key, b, 22);
    deliver(&d, fd[i], b, sizeof b, now + 1000);
    check_route(&d, fd[i], fd[i - 1]);
  }
  sync_from(&d, fd[17], 21, 5100000, GOOD, secret);
  check_route(&d, fd[17], fd[16]);
  {
    omc_saved saved = {0};
    char path[800], log[8192] = {0};
    FILE* f;
    omc_session_save(d.s);
    CHECK(omc_evidence_collect(&omc_session_evidence(d.s)->writer, &saved, 1));
    snprintf(path, sizeof path, "%s/match.log", saved.dir);
    f = fopen(path, "rb");
    CHECK(f && fread(log, 1, sizeof log - 1, f));
    if (f) fclose(f);
    CHECK(strstr(log, "migration event=candidate\n"));
    CHECK(strstr(log, "migration event=challenge_sent\n"));
    CHECK(strstr(log, "migration event=confirmed\n"));
    {
      const char* spoof = strstr(log, "migration event=rejected reason=spoof\n");
      const char* replay = strstr(log, "migration event=rejected reason=replay\n");
      CHECK(spoof && !strstr(spoof + 1, "migration event=rejected reason=spoof\n"));
      CHECK(replay && !strstr(replay + 1, "migration event=rejected reason=replay\n"));
    }
  }
  omc_session_free(d.s), omc_udp_free(d.udp);
  for (i = 0; i < 18; i++) closesocket(fd[i]);
}

/* Independent wire encoder for the loopback OMC1 paths. Machine 1 has a
 * lower and two higher peers, all with their own packet number space. */
static void mesh_mac(uint8_t* b, size_t n, uint8_t src, uint8_t dst) {
  uint8_t secret[32], key[32], in[27];
  memset(secret, src == 1 ? dst + 1 : src + 1, 32);
  memcpy(in, "omc1 link", 9), memcpy(in + 9, relay_id, 16);
  in[25] = src, in[26] = dst;
  omc_hmac_sha256(secret, 32, in, sizeof in, key);
  mac(key, 32, b, n - 8);
}

static void mesh_sync(uint8_t b[50], uint8_t src, uint8_t dst, uint32_t seq) {
  uint32_t wire = htonl(seq);
  memset(b, 0, 50);
  memcpy(b, "OMC1", 4), b[5] = 33, memcpy(b + 8, relay_id, 8);
  memcpy(b + 16, &wire, 4), b[24] = src, b[25] = dst;
  mesh_mac(b, 50, src, dst);
}

static int mesh_in(omc_callbacks_v4* cb, SOCKET fd, struct sockaddr_in* game, uint8_t* b, int n, int path) {
  uint8_t in[OMC_PACKET], peer = 0, got = 0;
  size_t size;
  CHECK(sendto(fd, (char*)b, n, 0, (struct sockaddr*)game, sizeof *game) == n);
  /* Wait for this particular loopback datagram, including the ones whose
   * only effect is a challenge. read itself is nonblocking. */
  {
    struct pollfd ready;
    omc_udp* socket;
    memcpy(&socket, cb->ctx, sizeof socket);
    memcpy(&ready.fd, socket, sizeof ready.fd);
    ready.events = POLLIN, ready.revents = 0;
    CHECK(WSAPoll(&ready, 1, 500) == 1);
  }
  size = cb->read(cb->ctx, &peer, &got, in, sizeof in);
  if (!size) return 0;
  CHECK(size == (size_t)n && peer == b[24] && got == path && !memcmp(in, b, size));
  return 1;
}

static void mesh_hex(const uint8_t* b, size_t len, char* out) {
  size_t i;
  for (i = 0; i < len; ++i) snprintf(out + i * 2, 3, "%02x", b[i]);
}

static void mesh_launch(void) {
  /* The local machine is 2, playing on a sparse port. Peer 0 owns two seats. */
  const uint8_t roster[] = {3,4,9,2,128, 0,0,0,255, 1,1,0,255, 3,0,1,255, 7,2,0,255};
  const uint8_t policy[] = {0,0,1,0};
  uint8_t manifest[300] = {'O','M','L','1',2,3,0x12,0x34}, sig[64], delegated[136];
  uint8_t* p = manifest + 72;
  omc_ticket t = {0};
  omc_mesh_launch_v4 hand;
  omc_key issuer, game, player;
  omc_seat seat;
  body b = {0};
  char routes[601], ticket[4097], id[273];
  int i;
  CHECK(!omc_key_new(&issuer) && !omc_key_new(&game) && !omc_key_new(&player));
  memcpy(manifest + 8, issuer.id, 32);
  memset(manifest + 40, 3, 32);
  for (i = 0; i < 2; i++) {
    *p++ = (uint8_t)i;
    memset(p, i + 1, 32), p += 32;
    *p++ = 1;
    memcpy(p, "\177\0\0\1", 4), put16(p + 4, 8000 + i), p += 6;
    *p++ = i ? OMC_RELAY_SEAT : OMC_RELAY_NONE;
    if (i) {
      memcpy(p, "\177\0\0\1", 4), put16(p + 4, 9000), p += 6;
      memset(p, 10, 32), p += 32;
    }
  }
  strcpy(t.matchmaker, "pool.example"), strcpy(t.profile, "toy"), strcpy(t.mode, "ffa");
  t.not_after = 1800003600, t.n_seats = 4;
  for (i = 0; i < 4; i++) {
    t.seats[i].machine = roster[6 + 4*i], t.seats[i].seat = roster[7 + 4*i], t.seats[i].team = 255;
    memset(t.seats[i].player, i + 1, 32);
  }
  memcpy(t.seats[3].player, player.id, 32);
  CHECK(!omc_seat_sign(&seat, &player, t.profile, game.id, 0, t.not_after));
  memcpy(delegated, game.secret, 32), memcpy(delegated + 32, player.id, 32);
  put64(delegated + 64, t.not_after), memcpy(delegated + 72, seat.delegation, 64);
  b.p = malloc(2048), b.cap = 2048;
  b.n = omc_ticket_write(&t, &issuer, b.p, b.cap);
  CHECK(b.n > 69);
  b.n -= 69;
  field(&b, 7, roster, sizeof roster), field(&b, 8, policy, sizeof policy), field(&b, 9, manifest + 40, 32);
  CHECK(!omc_sign(&issuer, "omc1 ticket", b.p, b.n, sig));
  field(&b, 15, sig, 64);
  mesh_hex(manifest, (size_t)(p - manifest), routes);
  mesh_hex(delegated, sizeof delegated, id);
  mesh_hex(b.p, b.n, ticket);
  CHECK(!omc_mesh_launch_read_v4(routes, ticket, id, "toy", &hand));
  CHECK(hand.config.local_peer == 2 && hand.config.n_pairs == 2 && hand.port == 0x1234 &&
        hand.config.roster.ports[2].local_seat == 1 && hand.config.roster.port_mask[2] == 128 &&
        hand.config.roster.policy.friends && hand.config.me == &hand.identity &&
        !strcmp(hand.routes[0].direct[0], "127.0.0.1:8000") && !strcmp(hand.routes[1].relay, "127.0.0.1:9000"));
  omc_mesh_launch_clear_v4(&hand);
  routes[80] ^= 1;
  CHECK(omc_mesh_launch_read_v4(routes, ticket, id, "toy", &hand) && !hand.config.me);
  routes[80] ^= 1;
  routes[strlen(routes)-2] = 0;
  CHECK(omc_mesh_launch_read_v4(routes, ticket, id, "toy", &hand));
  free(b.p);
}

static void mesh_paths(void) {
  uint8_t ticket[31] = {1,0,0,0,0,2,0,0,0,0,3,0,0,0,16};
  omc_config_v4 c = {0};
  omc_pair_v4 pairs[3] = {{0}, {2}, {3}};
  omc_callbacks_v4 cb = {0};
  omc_route_v4 paths[4] = {0};
  struct sockaddr_in addr[6], game, from;
  SOCKET fd[6];
  int i;
  uint8_t b[50], in[1201], probe[2][47], check[47];
  memcpy(ticket + 15, relay_id, 16);
  mesh_launch();
  c.struct_size = sizeof c, c.roster.struct_size = sizeof c.roster, cb.struct_size = sizeof cb;
  c.local_peer = 1, c.roster.n_peers = 4;
  c.ticket = ticket, c.ticket_len = sizeof ticket, c.pairs = pairs, c.n_pairs = 3;
  for (i = 0; i < 6; i++) fd[i] = raw_open(&addr[i]);
  for (i = 0; i < 3; i++) {
    int peer = pairs[i].peer_id;
    memset(pairs[i].pair_secret, peer + 1, 32);
    paths[peer].n_direct = 1;
    text(&addr[peer], paths[peer].direct[0]);
    text(&addr[1], paths[peer].relay);
    paths[peer].relay_kind = OMC_RELAY_SEAT;
    memset(paths[peer].seat_key, 7, 32);
  }
  pairs[2].peer_id = 2;
  CHECK(omc_udp_mesh_v4(&c, 0, paths, 1, &cb) && !cb.send);
  pairs[2].peer_id = 3;
  memcpy(pairs[2].pair_secret, pairs[1].pair_secret, 32);
  CHECK(omc_udp_mesh_v4(&c, 0, paths, 1, &cb) && !cb.send);
  memset(pairs[2].pair_secret, 4, 32);
  CHECK(!omc_udp_mesh_v4(&c, 0, paths, 1, &cb));
  if (!cb.send) return;
  for (i = 0; i < 3; i++) {
    int peer = pairs[i].peer_id;
    mesh_sync(b, 1, (uint8_t)peer, 1);
    cb.send(cb.ctx, (uint8_t)peer, b, sizeof b);
    CHECK(raw_read(fd[peer], in, sizeof in, &game, 500) == 50 && !memcmp(in, b, 50));
    if (!i) {
      CHECK(raw_read(fd[1], in, sizeof in, &from, 500) == 41);
      CHECK(!memcmp(in, "OMCP\1\3\20", 7) && !memcmp(in + 7, relay_id, 16) && in[23] == 1 && in[24] == 4);
      memcpy(check, in, 41);
      mac(paths[0].seat_key, 32, check, 33);
      CHECK(!memcmp(check, in, 41));
    }
    CHECK(raw_read(fd[1], in, sizeof in, &from, 500) == 50 && !memcmp(in, b, 50));
  }
  {
    uint8_t h[32];
    memset(b, 0, sizeof b);
    memcpy(b, "OMC0", 4), b[5] = 1;
    omc_hmac_sha256(pairs[0].pair_secret, 32, "omc id", 6, h);
    memcpy(b + 8, h, 8);
    omc_hmac_sha256(pairs[0].pair_secret, 32, "omc key", 7, h);
    mac(h, 32, b, 42);
    CHECK(!mesh_in(&cb, fd[2], &game, b, 50, 0));
    CHECK(mesh_in(&cb, fd[0], &game, b, 50, OMC_PATH_DIRECT));
  }
  for (i = 0; i < 3; i++) {
    int peer = pairs[i].peer_id;
    mesh_sync(b, (uint8_t)peer, 1, 1);
    b[49] ^= 1;
    CHECK(!mesh_in(&cb, fd[peer], &game, b, 50, 0));
    b[49] ^= 1;
    CHECK(mesh_in(&cb, fd[i ? peer : 1], &game, b, 50, i ? OMC_PATH_DIRECT : OMC_PATH_RELAY));
    CHECK(!mesh_in(&cb, fd[i ? 1 : peer], &game, b, 50, 0)); /* same bytes, second route */
    mesh_sync(b, 1, (uint8_t)peer, 2);
    cb.send(cb.ctx, (uint8_t)peer, b, 50);
    CHECK(raw_read(fd[i ? peer : 1], in, sizeof in, &from, 500) == 50 && !memcmp(in, b, 50));
    CHECK(!raw_read(fd[i ? 1 : peer], in, sizeof in, &from, 0));
  }
  for (i = 0; i < 2; i++) {
    uint8_t peer = (uint8_t)(2 + i);
    mesh_sync(b, peer, 1, 0x80000001u);
    CHECK(!mesh_in(&cb, fd[4+i], &game, b, 50, 0));
    CHECK(!raw_read(fd[4+i], in, sizeof in, &from, 0));
    mesh_sync(b, peer, 1, 4);
    CHECK(!mesh_in(&cb, fd[4+i], &game, b, 50, 0));
    CHECK(raw_read(fd[4+i], probe[i], 47, &from, 500) == 47);
    memcpy(check, probe[i], 47);
    mesh_mac(check, 47, 1, peer);
    CHECK(!memcmp(check, probe[i], 47) && !memcmp(check, "OMU1\1\1", 6) && check[6] == peer);
    probe[i][4] = 2, probe[i][5] = peer, probe[i][6] = 1;
    mesh_mac(probe[i], 47, peer, 1);
  }
  CHECK(!mesh_in(&cb, fd[5], &game, probe[0], 47, 0)); /* wrong address */
  memcpy(check, probe[0], 47), check[5] = 3;
  mesh_mac(check, 47, 3, 1);
  CHECK(!mesh_in(&cb, fd[5], &game, check, 47, 0)); /* another peer's nonce */
  for (i = 0; i < 2; i++) {
    uint8_t peer = (uint8_t)(2 + i);
    mesh_sync(b, 1, peer, 3);
    cb.send(cb.ctx, peer, b, 50);
    CHECK(raw_read(fd[peer], in, sizeof in, &from, 500) == 50);
    CHECK(!mesh_in(&cb, fd[4+i], &game, probe[i], 47, 0));
    cb.send(cb.ctx, peer, b, 50);
    CHECK(raw_read(fd[4+i], in, sizeof in, &from, 500) == 50);
    mesh_sync(b, peer, 1, 4);
    CHECK(!mesh_in(&cb, fd[4+i], &game, b, 50, 0)); /* trigger can't be replayed */
    mesh_sync(b, peer, 1, 5);
    CHECK(mesh_in(&cb, fd[4+i], &game, b, 50, OMC_PATH_DIRECT));
  }
  cb.done(cb.ctx);
  for (i = 0; i < 6; i++) closesocket(fd[i]);
}

int main(int argc, char** argv) {
  static const char* qa = "queue-a";
  static const char* qb = "queue-bb";
  uint8_t ka[16], kb[32], secret[16], buf[1500];
  struct sockaddr_in mm, from, at_a, at_b, wrong;
  char mm_text[22], a_text[22], b_text[22], seen[22];
  side d[3];
  SOCKET fd, other;
  int n, i, got_a = 0, got_b = 0;
#ifdef _WIN32
  WSADATA w;
  WSAStartup(MAKEWORD(2, 2), &w);
#endif
  memset(d, 0, sizeof d);
  omc_random(ka, sizeof ka), omc_random(kb, sizeof kb), omc_random(secret, sizeof secret);
  if (argc == 2 && !strcmp(argv[1], "--mesh")) {
    mesh_paths();
    return failed;
  }
  if (argc == 2 && !strcmp(argv[1], "--migration")) {
    migration_security(secret);
    return failed;
  }
  fd = raw_open(&mm), other = raw_open(&wrong);
  text(&mm, mm_text);
  d[0].udp = omc_udp_open(0), d[1].udp = omc_udp_open(0), d[2].udp = omc_udp_open(0);
  CHECK(d[0].udp && d[1].udp && d[2].udp);

  /* Refused before anything is sent. */
  CHECK(omc_udp_probe(d[0].udp, "1.2.3.4", qa, ka, sizeof ka));
  CHECK(omc_udp_probe(d[0].udp, "1.2.3.4:0", qa, ka, sizeof ka));
  CHECK(omc_udp_probe(d[0].udp, "1.2.3.400:5", qa, ka, sizeof ka));
  CHECK(omc_udp_probe(d[0].udp, "1.2.3.4:5x", qa, ka, sizeof ka));
  CHECK(omc_udp_probe(d[0].udp, mm_text, qa, ka, 15));
  CHECK(omc_udp_probe(d[0].udp, mm_text, "", ka, sizeof ka));
  CHECK(!omc_udp_seen(d[0].udp, seen));

  /* Probes reach the matchmaker; it sees each socket's address. */
  CHECK(!omc_udp_probe(d[0].udp, mm_text, qa, ka, sizeof ka));
  CHECK(!omc_udp_probe(d[1].udp, mm_text, qb, kb, sizeof kb));
  for (i = 0; i < 2; i++) {
    n = raw_read(fd, buf, sizeof buf, &from, 1000);
    if (!take(buf, n, qa, ka, sizeof ka)) at_a = from, got_a = 1;
    else if (!take(buf, n, qb, kb, sizeof kb)) at_b = from, got_b = 1;
    /* a probe under the other's key is not theirs */
    CHECK(take(buf, n, qa, kb, sizeof kb) || take(buf, n, qb, ka, sizeof ka));
  }
  CHECK(got_a && got_b);
  text(&at_a, a_text), text(&at_b, b_text);

  /* Answers that must be ignored: wrong key, wrong queue, from another socket. */
  answer(fd, &at_a, &wrong, qa, kb, sizeof kb);
  answer(fd, &at_a, &wrong, qb, ka, sizeof ka);
  answer(other, &at_a, &wrong, qa, ka, sizeof ka);
  for (i = 0; i < 20; i++) omc_udp_read(d[0].udp, buf, 5000);
  CHECK(!omc_udp_seen(d[0].udp, seen));

  answer(fd, &at_a, &at_a, qa, ka, sizeof ka);
  answer(fd, &at_b, &at_b, qb, kb, sizeof kb);
  {
    omc_udp_from src;
    size_t len = omc_udp_recv(d[0].udp, buf, &src, 1000000);
    CHECK(len > 1 && !omc_udp_seen(d[0].udp, seen));
    CHECK(omc_udp_take(d[0].udp, buf, OMC_PACKET + 1, &src) == 1);
    CHECK(!omc_udp_seen(d[0].udp, seen));
    CHECK(omc_udp_take(d[0].udp, buf, len, &src) == 1 && omc_udp_seen(d[0].udp, seen));
  }
  for (i = 0; i < 20 && !(omc_udp_seen(d[0].udp, seen) && omc_udp_seen(d[1].udp, seen)); i++)
    omc_udp_read(d[0].udp, buf, 5000), omc_udp_read(d[1].udp, buf, 5000);
  CHECK(omc_udp_seen(d[0].udp, seen) && !strcmp(seen, a_text));
  CHECK(omc_udp_seen(d[1].udp, seen) && !strcmp(seen, b_text));

  /* go: each gets the other's observed address, plus one nobody answers on. */
  {
    const char* to_a[2] = {"127.0.0.1:9", b_text};
    const char* to_b[1] = {a_text};
    const char* bad[1] = {"127.0.0.1"};
    CHECK(omc_udp_peers(d[2].udp, bad, 1));
    CHECK(omc_udp_peers(d[2].udp, to_b, 0));
    CHECK(!omc_udp_peers(d[0].udp, to_a, 2));
    CHECK(!omc_udp_peers(d[1].udp, to_b, 1));
    CHECK(!omc_udp_peers(d[2].udp, to_b, 1)); /* an intruder with the secret, at an address A wasn't given */
  }
  CHECK(omc_udp_probe(d[0].udp, mm_text, qa, ka, sizeof ka)); /* not queued any more */

  /* The intruder's real packets reach A, but A takes nothing from an address it wasn't given. */
  start(&d[0], 1, secret), start(&d[2], 0, secret);
  {
    side pair[2];
    pair[0] = d[0], pair[1] = d[2];
    run(pair, 2, 600);
    CHECK(!pair[0].connected && !pair[1].connected);
    d[0] = pair[0];
    omc_session_free(pair[1].s), omc_udp_free(pair[1].udp);
  }

  /* Both start together, as on go; neither has heard the other before. */
  start(&d[1], 0, secret);
  run(d, 2, 5000);
  CHECK(d[0].connected && d[1].connected && !d[0].left && !d[1].left);
  for (i = 0; i < 2; i++) {
    omc_saved saved = {0};
    char path[800], line[128], log[2048] = {0};
    FILE* f;
    omc_leave(d[i].s, "quit");
    omc_session_save(d[i].s);
    CHECK(omc_evidence_collect(&omc_session_evidence(d[i].s)->writer, &saved, 1));
    snprintf(path, sizeof path, "%s/match.log", saved.dir);
    snprintf(line, sizeof line, "peer path=direct peer_addr=%s", i ? a_text : b_text);
    f = fopen(path, "rb");
    CHECK(f && fread(log, 1, sizeof log - 1, f) && strstr(log, line));
    if (f) fclose(f);
  }

  omc_session_free(d[0].s), omc_session_free(d[1].s);
  omc_udp_free(d[0].udp), omc_udp_free(d[1].udp);
  closesocket(fd), closesocket(other);
  relayed(secret);
  mesh_paths();
  if (!failed) printf("udp: ok\n");
  return failed;
}
