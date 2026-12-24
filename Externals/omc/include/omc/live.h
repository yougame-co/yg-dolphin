/* Signed, expiring Watch for an OMC0 match. See docs/LIVE.md.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_LIVE_H
#define OMC_LIVE_H
#include "omc/session.h"
#include "omc/identity.h"
#ifdef __cplusplus
extern "C" {
#endif

enum { OMC_LIVE_PRIVATE, OMC_LIVE_PUBLIC, OMC_LIVE_INVITE };
typedef struct {
  uint8_t minor, audience, publisher; /* publisher 0 host, 1 guest */
  uint8_t declarations[2][32], cup[32]; /* verified, host first. Zero cup = none */
  uint8_t n_viewers, viewers[32][32];
} omc_live_policy;
typedef struct {
  omc_live_policy policy;
  char game[64], mode[64];
  uint8_t match[16], peers[2][32], setup[32];
} omc_live_manifest;
typedef struct omc_live omc_live;
typedef struct omc_live_batch omc_live_batch;
typedef int (*omc_live_post)(void* ctx, const char* suffix, const uint8_t* bytes, size_t len);

/* On OMC_START, only after checking all local seats and both modes allow Watch.
 * watch_ports has bit n for each local port n consenting to this audience.
 * Requires a validator for the entire setup. No transport or signing on the game thread. */
omc_live* omc_live_open(omc_session*, const omc_live_policy*, uint8_t watch_ports, int (*safe)(const uint8_t*, size_t));
/* The same for a game that carries its own copy of the session. The proof is a receipt's fields 1 and 3
 * and nothing else, session is this side's key and the record is this match's. Its setup must be the one
 * the match part names. Only omc_session_live_proof below needs adding to such a copy. */
omc_live* omc_live_open_proof(const void* proof, size_t len, const omc_key* session, const omc_record*,
                              const omc_live_policy*, uint8_t watch_ports, int (*safe)(const uint8_t*, size_t));
/* Once a signed match has started: that proof, for this match alone. Returns its size, or 0 when there is
 * none or it does not fit (OMC_LIVE_PROOF always does). It names no result, ticket, voucher or address. */
#define OMC_LIVE_PROOF 4096
size_t omc_session_live_proof(omc_session*, void* out, size_t cap);
const omc_live_manifest* omc_live_info(const omc_live*);
int omc_live_sends(const omc_live*); /* 1 on the side that uploads the inputs */
/* One producer on the session thread. Copies the start, then new confirmed inputs.
 * NULL when caught up or not the publisher. Queue in order on a bounded worker. */
omc_live_batch* omc_live_capture(omc_live*, omc_session*);
/* The same from a record. NULL for a record that started from another state. Capture the rest before
 * the next match replaces it. */
omc_live_batch* omc_live_capture_record(omc_live*, const omc_record*);
uint32_t omc_live_batch_rows(const omc_live_batch*); /* frames in it, 0 for the start */
void omc_live_batch_free(omc_live_batch*);
/* On a /frames HTTP 409 carrying X-OMC-Live-Next, the POST callback returns
 * this value. Do not use it for listing conflicts. */
int omc_live_gap(uint32_t next_sequence);
/* One consumer, off-thread. Routes relative to issuer.live. Return HTTP status or
 * 0 for failure. Retry the same batch until 200. On 202, call again to
 * replay one missing packet per call, checking for opt-outs between calls. Renew both peers independently,
 * expires = Unix seconds, or zero to withdraw. Drain the worker before freeing. */
int omc_live_publish(const omc_live*, uint64_t expires, omc_live_post, void*);
int omc_live_forward(omc_live*, omc_live_batch*, omc_live_post, void*);
void omc_live_free(omc_live*);

/* Viewer checks, 0 = valid. Decode the fixed v1 projection from the listing first.
 * Start a zeroed cursor per connection. On success the payload is [64,len-64),
 * a start L1 u64 BE + setup at seq 0 or whole input rows after it. */
typedef struct { uint32_t seq, next, width; uint8_t digest[32]; } omc_live_cursor;
int omc_live_check(const omc_live_manifest*, const uint64_t expires[2], const uint8_t sig[2][64], uint64_t now);
int omc_live_verify(omc_live_cursor*, const omc_live_manifest*, const uint8_t* batch, size_t len);
int omc_live_watch_sign(const omc_key*, const uint8_t match[16], uint64_t expires, uint8_t sig[64]);

#ifdef __cplusplus
}
#endif
#endif
