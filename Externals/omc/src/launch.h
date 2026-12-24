/* The launcher's variables, read one way for the driver, the session and omc_launch_ticket_read (src/ticket.c).
 * Internal. SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_LAUNCH_H
#define OMC_LAUNCH_H
#include <stddef.h>
#include <stdint.h>

#include "omc/identity.h"
#include "omc/ticket.h"

#define OMC_VARS 24 /* OMC_ lines in a ticket, at most */

typedef struct {
  int n;
  char name[OMC_VARS][24], value[OMC_VARS][OMC_TICKET_VALUE + 1];
} omc_vars;

/* "NAME=value\n" lines, CRLF too; OMC_ lines kept, others skipped. 1: a line it can't keep (refused whole: n = 0). */
int omc_vars_read(omc_vars*, const void* bytes, size_t len);
const char* omc_vars_get(const omc_vars*, const char* name); /* NULL: absent or empty */

/* Resolve the game's release once. Never truncate keys or take a release from a peer's ticket. */
int omc_release_read(char* out, const char* configured);
/* Hex text (either case) into at most cap bytes. 0 = ok; NULL reads as empty. */
int omc_hex(const char* in, uint8_t* out, size_t cap, size_t* len);
/* OMC_EQUIV: "<64 hex>,..." strictly ascending, 1 to OMC_EQUIV_MAX. Their number, 0 when unset or it doesn't
 * parse. group = SHA-256 of the fingerprints, 32 bytes each, in that order. */
int omc_equiv_read(const char* text, uint8_t list[OMC_EQUIV_MAX][32], uint8_t group[32]);
/* OMC_PEERS: up to 4 comma-separated addresses; one of 64 characters or more is skipped. Their number. */
int omc_peers_read(const char* list, char peers[4][64]);
/* OMC_IDENTITY (hex, checked against profile) with OMC_VOUCHER (one hex value per local
 * seat in order, comma separated, empty for a guest). The caller owns voucher storage.
 * 0: handed. Otherwise *me is no identity. */
int omc_identity_with_voucher(omc_identity* me, const char* identity_hex, const char* voucher_hex,
                              const char* profile, uint8_t* voucher, size_t cap, size_t* voucher_len);
#endif
