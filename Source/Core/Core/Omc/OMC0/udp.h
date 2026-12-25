/* Optional: a plain UDP socket and join codes, so two builds can meet with nothing else running.
 * The host's port must be reachable: same network, a VPN, or a forwarded port. If your build already
 * has its own connection, skip this file and pass packets to omc/session.h yourself.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC0_UDP_H
#define OMC0_UDP_H
#include "session.h"
#ifdef __cplusplus
extern "C" {
#endif

#define OMC_CODE 64
typedef struct omc0_udp omc0_udp;

/* Opens `port` (0 = any) and writes the join code. public_address: "203.0.113.5:7000" when players
 * outside your network should reach you there, else NULL. IPv4. */
omc0_udp* omc0_udp_host(uint16_t port, const char* public_address, char code[OMC_CODE]);
/* NULL: not a join code. It sends to the addresses in the code, so only pass one your player typed or
 * pasted. Given a link (below), use omc0_code_secret instead and open no socket. */
omc0_udp* omc0_udp_join(const char* code);
void omc0_udp_free(omc0_udp*);

/* ---- Matchmade: a matchmaker introduces the two computers (docs/MATCHMAKER.md) ----
 * 1. omc0_udp_open, the socket you will play on. 2. omc0_udp_probe about every 500 ms while queued, until
 * omc0_udp_seen says the matchmaker heard it (or its socket says so). 3. On go: omc0_udp_peers with its
 * direct entries, and the go's secret in omc0_config (not omc0_udp_secret). Both sides then send to each
 * other at once, which opens both routers. Players a direct path can't join need the go's relay. */
omc0_udp* omc0_udp_open(uint16_t port); /* 0 = any port */
/* address: the queue answer's probe address, "203.0.113.9:7400". queue: its queue id, 1 to 64 bytes.
 * key: its probe key, 16 to 64 bytes. 0 = sent; a probe may be lost, so send it again until seen. */
int omc0_udp_probe(omc0_udp*, const char* address, const char* queue, const void* key, size_t key_len);
/* 1 once the matchmaker's answer arrived (omc0_udp_read and omc0_udp_poll take it in), with the address
 * and port this socket has outside the player's router: "198.51.100.7:51234". Else 0. */
int omc0_udp_seen(const omc0_udp*, char address[22]);
/* The other side's addresses from go, as the matchmaker observed them, best first, at most 4. From now on
 * the socket sends to all of them, takes packets only from them, and keeps the first that answers with a
 * real packet. It never takes an address from the other player. 0 = ok.
 * Test switch: with OMC_TEST_FORCE_RELAY=1 in the environment (games never set it) it keeps no direct entry
 * and says so on stderr, so only omc0_udp_relay's relay carries the match ("omc: path relay"). */
int omc0_udp_peers(omc0_udp*, const char* const* addresses, int n);
/* The go's relay entry (docs/RELAY.md), for players a direct path can't join. Call it after omc0_udp_peers,
 * or alone when go has no direct entry. id: the go's ticket id, 1 to 64 bytes; machine: 0 or 1, from go;
 * key: the relay entry's key, 16 to 64 bytes. The socket then sends through the relay too, until both
 * sides hear each other directly, and goes back to it if that stops. The relay sees only packets it
 * cannot read or change. 0 = ok. */
int omc0_udp_relay(omc0_udp*, const char* address, const void* id, size_t id_len, int machine, const void* key,
                  size_t key_len);

/* Which ways their real session packets came in the last 3 s: direct, through the relay, both, or 0. For
 * a game's network panel ("relayed"). */
#define OMC_PATH_DIRECT 1
#define OMC_PATH_RELAY 2
int omc0_udp_path(const omc0_udp*);
/* Names the path that carries the match on stderr, once its round trip is known and again on every switch:
 * "omc: path direct|relay peer=<their seat> rtt=<ms>" (peer=? when the socket doesn't know their seat).
 * omc0_udp_poll calls it; a game that reads packets itself (omc0_udp_read) calls it once a frame. Direct
 * carries it whenever it is open. docs/RELAY.md "Which path carried it". */
void omc0_udp_say_path(omc0_udp*, const omc0_session*);

/* For omc0_config: secret, and send with ctx = the omc0_udp. */
#define OMC_SECRET 10
const void* omc0_udp_secret(const omc0_udp*); /* OMC_SECRET bytes */
void omc0_udp_send(void* udp, const void* packet, size_t len);

/* Hands waiting packets to the session. Waits up to wait_us for the first one. */
void omc0_udp_poll(omc0_udp*, omc0_session*, uint32_t wait_us);
uint64_t omc0_now_us(void);

/* A session-local monotonic source. A zero-initialized clock uses omc0_now_us.
 * Keep ctx alive through the last poll. Use the same source for omc0_update. */
typedef struct {
  uint64_t (*read_us)(const void* ctx);
  const void* ctx;
} omc0_clock;
uint64_t omc0_clock_now_us(omc0_clock clock);

/* The same in two steps, if you want the packets yourself: one waiting packet (0 = none), then
 * omc0_udp_accept once omc0_receive has said it is really theirs. */
#define OMC_PACKET 1200
size_t omc0_udp_read(omc0_udp*, uint8_t packet[OMC_PACKET], uint32_t wait_us);
void omc0_udp_accept(omc0_udp*);
/* Does not count the temporary reply address inside receive. A code host that never
 * received an authenticated guest packet has no address to send LEAVE to. */
int omc0_udp_has_destination(const omc0_udp*);

/* The same read split in two, for a game that receives on its own thread to stamp each packet when it
 * arrives (a session's RTT and pace then leave out the time a packet waited to be read):
 * - omc0_udp_recv waits up to wait_us for one datagram and copies it with its sender. It touches only the
 *   socket, so it may run on one other thread beside everything else here. 0 = nothing came.
 * - omc0_udp_take then does, on the session's thread, everything else omc0_udp_read does with it (relay and
 *   probe packets, a matchmade game's address check): 1 = nothing useful, else its length. Then
 *   omc0_receive and omc0_udp_accept as after omc0_udp_read. */
typedef struct {
  uint8_t addr[16]; /* the sender, kept as the socket gave it */
} omc0_udp_from;
size_t omc0_udp_recv(omc0_udp*, uint8_t packet[OMC_PACKET], omc0_udp_from* from, uint32_t wait_us);
size_t omc0_udp_take(omc0_udp*, uint8_t packet[OMC_PACKET], size_t n, const omc0_udp_from* from);

/* A connection someone else supplies, for players a direct one can't reach. It carries whole packets of
 * up to OMC_PACKET bytes to the one other player. It may lose, repeat or reorder them, and must not
 * resend or queue them up: a late packet is worth nothing. In omc0_config, send and ctx are the link's.
 * - read is called from one thread. send is called from one thread at a time, may overlap read, and must
 *   not block. (A session is still one thread's, or behind your lock.)
 * - Every packet is checked against the secret here too: a relay may be carrying them.
 * - A dead link needs no signal: read keeps returning 0 after its wait, and the session times out. */
typedef struct {
  void* ctx;
  void (*send)(void* ctx, const void* packet, size_t len);
  /* The next packet's length, or 0 for none. Waits up to wait_us for one. */
  size_t (*read)(void* ctx, uint8_t packet[OMC_PACKET], uint32_t wait_us);
  /* The match no longer uses the link; ctx is valid until then. The build that was given the link calls
   * it once, after the last send and read, also when a match never starts. Any thread, no locks held. */
  void (*done)(void* ctx);
} omc0_link;
void omc0_link_poll(const omc0_link*, omc0_session*, uint32_t wait_us); /* in place of omc0_udp_poll */
void omc0_link_poll_clock(const omc0_link*, omc0_session*, uint32_t wait_us, omc0_clock clock);
/* The secret in a join code, without opening a socket. 0 = ok. Any other secret both players have works
 * as well: only the socket needs a join code. */
int omc0_code_secret(const char* code, uint8_t secret[OMC_SECRET]);

#ifdef __cplusplus
}
#endif
#endif
