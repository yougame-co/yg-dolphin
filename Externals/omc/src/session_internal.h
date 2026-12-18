/* Internal session helpers. SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_SESSION_INTERNAL_H
#define OMC_SESSION_INTERNAL_H
#include "omc/session.h"
#include "omc/omc1.h"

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
 * Returning zero advances freshness without marking the packet delivered. */
typedef int (*omc_route_fn)(void* ctx, const omc_session*, int newest, uint64_t now);
/* Only the transport distinguishes these drops. Public omc_receive returns 0 for both. */
enum { OMC_RX_BAD_MAC = -1, OMC_RX_REPLAY = -2 };
int omc_receive_routed(omc_session*, const void*, size_t, uint64_t, omc_route_fn, void*);

/* Out-of-band path validation has no session sequence, ack or liveness effects. */
enum { OMC_CHALLENGE = 1, OMC_RESPONSE = 2, OMC_NONCE = 16, OMC_PATH_PACKET = 6 + OMC_NONCE + 8 };
void omc_path_packet(const omc_session*, uint8_t type, const uint8_t* nonce, uint8_t* out);
int omc_path_valid(const omc_session*, const uint8_t* packet);
#endif
