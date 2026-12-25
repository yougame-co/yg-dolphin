/* Internal verifier diagnostics and optional evidence from the saved attempt.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_RECEIPT_V4_H
#define OMC_RECEIPT_V4_H
#include "omc/omc1.h"
#include "fields.h"

typedef struct {
  const uint8_t* commit_digest; /* SHA-256 of the exact accepted bytes */
  const char* issuer;
  const uint8_t* key_id;
  const uint8_t* group; /* sorted raw fingerprints, or NULL for no group */
  size_t group_count;
} omc_attempt_v4;

/* Exactly one proof per peer. Only OMC0 permits a fallback checkpoint. */
int omc_signatures_cover(int peers, int results, int checkpoints);

/* Snapshot the optional local attachments while the caller owns their bytes. */
int omc_local_vouchers_v4(body*, const omc_identity*, const omc_roster_v4*, uint8_t peer);
void omc_append_vouchers_v4(body* receipt, const body* attachments);

/* NULL means accepted. On failure no output is written. */
const char* omc_receipt_check_v4(omc_receipt_v4*, const void*, size_t, const uint8_t issuer[32],
                                 const omc_attempt_v4*);
#endif
