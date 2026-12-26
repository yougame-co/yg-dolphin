/* A launcher's ticket, read for a game that runs its own omc_session instead of the driver (omc/driver.h).
 *
 * The ticket is the text omc_drv_ticket takes: "NAME=value\n" lines (CRLF too) with the variables omc-client
 * puts in the environment (OMC_SECRET, OMC_MACHINE, OMC_PEERS, ...). The same rules: a value up to 2048
 * characters, at most 24 OMC_ lines, and a ticket with an OMC_ line that can't be kept is refused whole.
 * Lines without the OMC_ prefix are skipped. Not the matchmaker's signed ticket (omc_ticket, omc/identity.h).
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_TICKET_H
#define OMC_TICKET_H
#include <stddef.h>
#include <stdint.h>

#include "omc/identity.h"
#ifdef __cplusplus
extern "C" {
#endif

#define OMC_TICKET_VALUE 2048 /* characters in a value, at most */
#define OMC_EQUIV_MAX 24      /* fingerprints in an equivalence group, at most */

typedef struct {
  uint8_t secret[64]; /* OMC_SECRET: omc_config.secret, 10 to 64 bytes */
  size_t secret_len;
  int host;           /* OMC_MACHINE is "0": omc_config.host */
  uint8_t seats;      /* OMC_SEATS: players on this computer, 1 to 4. 0: not given */
  uint16_t udp_port;  /* OMC_UDP_PORT, 0: any */
  char mode[64];      /* OMC_MODE, "" none */
  uint8_t fingerprint[32]; /* OMC_FINGERPRINT, when has_fingerprint */
  int has_fingerprint;
  char equiv[OMC_EQUIV_MAX * 65]; /* OMC_EQUIV as given, for omc_config.equiv ("" none or it doesn't parse) */
  uint8_t equiv_list[OMC_EQUIV_MAX][32], equiv_group[32]; /* parsed; equiv_group = SHA-256 of the list */
  int n_equiv;
  char player_name[OMC_TICKET_VALUE + 1]; /* OMC_PLAYER_NAME: omc_config.name. "" none */
  /* OMC_IDENTITY, checked against `profile`, with OMC_VOUCHER on its seat 0: omc_config.me. has_identity 0:
   * none or bad, so play as a guest (omc_identity_new). Its voucher points into this struct: don't copy it */
  omc_identity identity;
  int has_identity;
  uint8_t voucher[1024];
  size_t voucher_len;
  char peers[4][64]; /* OMC_PEERS, the go's direct entries: omc_udp_peers */
  int n_peers;
  char relay[OMC_TICKET_VALUE + 1]; /* OMC_RELAY, "" none; with ticket_id and relay_key: omc_udp_relay */
  uint8_t ticket_id[64], relay_key[64]; /* OMC_TICKET_ID, OMC_RELAY_KEY */
  size_t ticket_id_len, relay_key_len;
} omc_launch_ticket;

/* 0: read; out holds the match. 1: refused (a line it can't keep, or no OMC_SECRET of 10 to 64 bytes); out is
 * then cleared. Any other variable that doesn't parse reads as absent, as the driver takes it. `profile`: the
 * game's, for OMC_IDENTITY. */
int omc_launch_ticket_read(const void* bytes, size_t len, const char* profile, omc_launch_ticket* out);
/* Wipes it, the secret and keys included. Nothing in it is allocated. */
void omc_launch_ticket_clear(omc_launch_ticket*);

#ifdef __cplusplus
}
#endif
#endif
