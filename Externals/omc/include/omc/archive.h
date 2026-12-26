/* Public OMR v1. See docs/ARCHIVE.md. SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_ARCHIVE_H
#define OMC_ARCHIVE_H
#include <stddef.h>
#include "omc/identity.h"
#ifdef __cplusplus
extern "C" {
#endif

/* From this match's verified declarations, frozen at admission. Zero means private.
 * share_replay defaults to true in each declaration. Resolve it before filling this.
 * The profile must explicitly recognize its safe, complete setup encoding. */
typedef struct {
  uint32_t size;
  char profile[64], mode[64];
  uint8_t minor, public_audience, share_replay[2], declarations[2][32];
  void* ctx;
  int (*safe_setup)(void* ctx, const uint8_t* setup, size_t len); /* 1 = safe */
  /* On the evidence worker, POST to the discovered replays base + suffix.
   * Return HTTP status (0 for network error). For /votes 200, decode exactly
   * 128 lowercase hex digits into peer_sig, or return 0. No cookies. */
  int (*post)(void* ctx, const char* suffix, const uint8_t* bytes, size_t len, uint8_t peer_sig[64]);
  /* Optional, read only when size is sizeof(omc_archive). For a host whose own uploader
   * confirms the receipt, trades the votes and sends the file only after the other
   * signature verifies (YouGame Native's yg_online_archive_vote). When set, publish calls
   * it once with this peer's length-prefixed single-signature vote and the public OMR,
   * instead of post. Return 1 when both were copied and queued. */
  int (*handoff)(void* ctx, const uint8_t* vote, size_t vote_len, const uint8_t* file, size_t bytes);
} omc_archive;
/* The size before handoff. Such a configuration still publishes through post. */
#define OMC_ARCHIVE_SIZE_V1 offsetof(omc_archive, handoff)

enum { OMC_ARCHIVED, OMC_ARCHIVE_SKIPPED, OMC_ARCHIVE_PENDING, OMC_ARCHIVE_FAILED };
/* The driver does this for a configured archive. Also usable by independent members.
 * A pending vote has sent no file. Identical calls are safe to retry. A handoff that
 * accepts the vote and file is pending: the host finishes or drops it. */
int omc_archive_publish(const omc_archive*, const omc_record*, const void* receipt, size_t len,
                        const omc_key* session);
/* Reconstruct the manifest from the expected policy, complete receipt and downloaded
 * OMR. Check both signatures (host then guest) and canonical bytes before Watch.
 * 0 = valid. Playback still checks the simulation's actual state at each checkpoint. */
int omc_archive_verify(const omc_archive*, const void* receipt, size_t len, const uint8_t* file,
                       size_t bytes, const uint8_t signatures[2][64]);
#ifdef __cplusplus
}
#endif
#endif
