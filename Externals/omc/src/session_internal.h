/* Internal session helpers. SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_SESSION_INTERNAL_H
#define OMC_SESSION_INTERNAL_H
#include "omc/session.h"
#include "omc/omc1.h"

#ifdef __cplusplus
extern "C" {
#endif
/* Snapshot before unlink. A one-sided result can still end with a timeout,
 * even when there are no identities and therefore no signed receipt. */
typedef enum { OMC_END_NONE, OMC_END_VOID, OMC_END_RESULT } omc_end_state;
omc_end_state omc_session_end_state(const omc_session*);
omc_end_state omc_session_end_state_v4(const omc_session_v4*);

/* Borrowed HELLO field 5, already normalized by the session. */
const char* omc_session_local_name(const omc_session*);
/* Receive time of GO on a playing guest, before the next emulated retrace. */
uint64_t omc_session_guest_go_us(const omc_session*);
void omc_session_poll_play(omc_session*, uint64_t now);

/* Only drivers that can propose a finish may offer the test cutoff. */
void omc_session_offer_test_end(omc_session*);
uint32_t omc_session_test_end(const omc_session*);

/* The Dolphin kit offers field 19 only. Called on the session thread,
 * including for a driver's next ticket and for between-frame pad reads. */
void omc_session_offer_suggestions(omc_session*);
void omc_session_suggest_pads(omc_session*, const uint8_t* pads, size_t len);

/* Driver-only hooks. Poll never consumes an external simulation plan. */
const omc_event_v4* omc_session_poll_v4(omc_session_v4*, uint64_t now, size_t* n);
void omc_session_auto_delay_v4(omc_session_v4*, uint8_t delay);
void omc_session_refuse_v4(omc_session_v4*, int detail);

static inline int omc_schema_valid(const uint8_t* id, size_t len) {
  size_t i;
  if (!len || len > OMC_INPUT_SCHEMA_MAX) return 0;
  for (i = 0; i < len; i++)
    if (id[i] < '!' || id[i] > '~') return 0;
  return 1;
}

/* Called after authentication and replay checks, before dispatch can send any replies.
 * Returning zero advances freshness without marking the packet delivered.
 * OMC_ROUTE_HINT only checks an existing route and never changes freshness. */
enum { OMC_ROUTE_HINT = -1 };
typedef int (*omc_route_fn)(void* ctx, const omc_session*, int newest, uint64_t now);
/* Only the transport distinguishes these drops. Public omc_receive returns 0 for both. */
enum { OMC_RX_BAD_MAC = -1, OMC_RX_REPLAY = -2 };
int omc_receive_routed(omc_session*, const void*, size_t, uint64_t, omc_route_fn, void*);

/* Out-of-band path validation has no session sequence, ack or liveness effects. */
enum { OMC_CHALLENGE = 1, OMC_RESPONSE = 2, OMC_NONCE = 16, OMC_PATH_PACKET = 6 + OMC_NONCE + 8 };
void omc_path_packet(const omc_session*, uint8_t type, const uint8_t* nonce, uint8_t* out);
int omc_path_valid(const omc_session*, const uint8_t* packet);
#ifdef __cplusplus
}
#endif
#endif
