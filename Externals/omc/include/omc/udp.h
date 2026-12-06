/* Optional: a plain UDP socket and join codes, so two builds can meet with nothing else running.
 * The host's port must be reachable: same network, a VPN, or a forwarded port. If your build already
 * has its own connection, skip this file and pass packets to omc/session.h yourself.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_UDP_H
#define OMC_UDP_H
#include "omc/session.h"
#ifdef __cplusplus
extern "C" {
#endif

#define OMC_CODE 64
typedef struct omc_udp omc_udp;

/* Opens `port` (0 = any) and writes the join code. public_address: "203.0.113.5:7000" when players
 * outside your network should reach you there, else NULL. IPv4. */
omc_udp* omc_udp_host(uint16_t port, const char* public_address, char code[OMC_CODE]);
/* NULL: not a join code. It sends to the addresses in the code, so only pass one your player typed or
 * pasted. Given a link (below), use omc_code_secret instead and open no socket. */
omc_udp* omc_udp_join(const char* code);
void omc_udp_free(omc_udp*);

/* For omc_config: secret, and send with ctx = the omc_udp. */
#define OMC_SECRET 10
const void* omc_udp_secret(const omc_udp*); /* OMC_SECRET bytes */
void omc_udp_send(void* udp, const void* packet, size_t len);

/* Hands waiting packets to the session. Waits up to wait_us for the first one. */
void omc_udp_poll(omc_udp*, omc_session*, uint32_t wait_us);
uint64_t omc_now_us(void);

/* The same in two steps, if you want the packets yourself: one waiting packet (0 = none), then
 * omc_udp_accept once omc_receive has said it is really theirs. */
#define OMC_PACKET 1200
size_t omc_udp_read(omc_udp*, uint8_t packet[OMC_PACKET], uint32_t wait_us);
void omc_udp_accept(omc_udp*);

/* A connection someone else supplies, for players a direct one can't reach. It carries whole packets of
 * up to OMC_PACKET bytes to the one other player. It may lose, repeat or reorder them, and must not
 * resend or queue them up: a late packet is worth nothing. In omc_config, send and ctx are the link's.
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
} omc_link;
void omc_link_poll(const omc_link*, omc_session*, uint32_t wait_us); /* in place of omc_udp_poll */
/* The secret in a join code, without opening a socket. 0 = ok. Any other secret both players have works
 * as well: only the socket needs a join code. */
int omc_code_secret(const char* code, uint8_t secret[OMC_SECRET]);

#ifdef __cplusplus
}
#endif
#endif
