/* Who played, and a signed result anyone can check: player keys, vouchers, tickets, receipts.
 * All of it is optional, and nothing here is needed to play a match. Signatures are Ed25519. A key or
 * signature function that can fail returns 0 when all is well. Byte layouts: docs/IDENTITY.md.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_IDENTITY_H
#define OMC_IDENTITY_H
#include <stddef.h>
#include <stdint.h>

#include "omc/record.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint8_t secret[32]; /* keep this, and nothing else: omc_key_load makes the rest */
  uint8_t id[32];     /* the public key */
} omc_key;
int omc_key_new(omc_key*);
void omc_key_load(omc_key*, const uint8_t secret[32]);

/* Signs `purpose` followed by `data`. Give every kind of signature its own purpose. */
int omc_sign(const omc_key*, const char* purpose, const void* data, size_t len, uint8_t sig[64]);
int omc_verify(const uint8_t id[32], const char* purpose, const void* data, size_t len,
               const uint8_t sig[64]);

/* ---- a player ----
 * A player is a key they keep, a different one for each game. It signs one thing: "this session key plays
 * for me until then". The session key signs the match. So the player key can live in another program. */
#define OMC_MAX_VOUCHERS 4
#define OMC_DAY 86400u

typedef struct {
  uint8_t player[32];
  uint64_t not_after; /* Unix seconds */
  uint8_t delegation[64];
  const void* voucher[OMC_MAX_VOUCHERS]; /* filled in by you, if there are any */
  size_t voucher_len[OMC_MAX_VOUCHERS];
  int n_vouchers;
} omc_seat;

/* `seat`: 0 for the first player on this machine, the one with the lowest port. `not_after`: after the last
 * match you expect to play with this session key, and at most a day after the first. */
int omc_seat_sign(omc_seat*, const omc_key* player, const char* profile, const uint8_t session[32],
                  uint8_t seat, uint64_t not_after);
int omc_seat_check(const omc_seat*, const char* profile, const uint8_t session[32], uint8_t seat,
                   uint64_t now); /* now: Unix seconds, 0 = don't look at the date */

/* What a machine shows the other side: omc_config.me. */
typedef struct {
  omc_key session; /* the other side's has no secret */
  uint8_t nonce[16];
  omc_seat seats[OMC_MAX_PORTS];
  int n_seats;
  const void* ticket; /* from a matchmaker, or NULL */
  size_t ticket_len;
} omc_identity;

/* No seats yet. Call it for every session. `session`: a key to use again, or NULL for a new one. */
int omc_identity_new(omc_identity*, const omc_key* session);
/* The player's seat a launcher hands the game (omc-client -matchmade): OMC_IDENTITY, hex of the session key's
 * secret[32] ‖ player[32] ‖ not_after[8, big-endian] ‖ delegation[64], the player key's signed "this session
 * plays seat 0 for me". With it the game's receipts name the player its ticket names. Like omc_identity_new
 * plus that seat. Returns 0 handed, 1 none (play as a guest: omc_identity_new), -1 bad or for another profile. */
int omc_identity_handed(omc_identity*, const char* profile);
/* The same from the hex text itself (a ticket handed in process, omc/driver.h), NULL = none. */
int omc_identity_from_hex(omc_identity*, const char* hex, const char* profile);
/* The other side's, from omc_peer_info. Points into `bytes`. Before a match that counts, omc_seat_check its
 * seats: with a wrong one there is no receipt. */
int omc_identity_read(omc_identity*, const void* bytes, size_t len);

/* ---- a voucher: a server says a player key belongs to one of its accounts ----
 * Read it, find that server's key (issuer and key_id) among those you trust, then check it. */
typedef struct {
  char issuer[65]; /* a host name */
  uint8_t key_id[8];
  uint8_t player[32];
  char subject[65]; /* the account, as the issuer names it for this game */
  char profile[64];
  uint64_t not_before, not_after; /* at most 30 days apart */
} omc_voucher;
size_t omc_voucher_write(const omc_voucher*, const omc_key* issuer, void* out, size_t cap); /* 0: refused */
int omc_voucher_read(omc_voucher*, const void* bytes, size_t len);
int omc_voucher_check(const void* bytes, size_t len, const uint8_t issuer[32], uint64_t now);

/* ---- a ticket: a matchmaker put these players together ---- */
typedef struct {
  char matchmaker[65]; /* a host name */
  uint8_t key_id[8], id[16];
  char profile[64], mode[64];
  uint8_t fingerprint[32];
  struct {
    uint8_t machine, seat, team, player[32]; /* machine: 0 host, 1 guest */
  } seats[OMC_MAX_PORTS];
  int n_seats;
  uint64_t not_after;
} omc_ticket;
size_t omc_ticket_write(const omc_ticket*, const omc_key* matchmaker, void* out, size_t cap); /* 0: refused */
int omc_ticket_read(omc_ticket*, const void* bytes, size_t len);
int omc_ticket_check(const void* bytes, size_t len, const uint8_t matchmaker[32], uint64_t now);

/* ---- a receipt: what a match left behind, signed ----
 * omc_session_receipt makes one. Every kind has at least one signature from each machine. */
typedef enum {
  OMC_COMPLETE = 1, /* both signed this result */
  OMC_ONE_SIDED,    /* one signed this result; the other signed the match up to a checkpoint */
  OMC_VOID,         /* both signed the same frame and inputs, with different states: a desync. Either side
                       can make one afterwards, by signing a wrong state. A complete one outranks it */
  OMC_UNFINISHED    /* both signed the match up to a checkpoint, and there is no result */
} omc_receipt_kind;

typedef struct {
  omc_receipt_kind kind;
  uint8_t id[32], match[16]; /* this receipt, and the match: the same in all its receipts */
  char profile[64], mode[64];
  uint8_t fingerprint[32], setup[32]; /* setup: SHA-256 of the setup record */
  uint32_t count;                     /* the session's first match is 1 */
  uint64_t start;                     /* the host's clock, Unix seconds. 0: it gave none */
  int in_time;                        /* every session key was allowed to play at `start` */
  struct {
    uint8_t port, machine, player[32]; /* all zero: nobody's key. machine: 0 host, 1 guest */
  } ports[OMC_MAX_PORTS];
  int n_ports;
  omc_result result;  /* COMPLETE and ONE_SIDED, without input_hash */
  uint8_t inputs[32]; /* SHA-256 of every input up to the result */
  int signed_by;      /* the result: 1 host, 2 guest, 3 both */
  uint32_t last[2];   /* host, guest: the checkpoint they signed, if it is needed here */
  const void* ticket; /* the one both sides had, unchecked, or NULL. Points into the bytes */
  size_t ticket_len;
  /* A match through an equivalence group (docs/WIRE.md, HELLO field 9): `fingerprint` is then the host's,
   * guest_fingerprint the guest's, equiv_group the group's digest. 0: both played `fingerprint` */
  int equiv;
  uint8_t guest_fingerprint[32], equiv_group[32];
} omc_receipt;
/* 0: every signature in it is right. Vouchers are not part of that: read them with omc_receipt_voucher. */
int omc_receipt_read(omc_receipt*, const void* bytes, size_t len);
/* The n-th voucher, or NULL. It can be left out of a receipt without changing its id. */
const void* omc_receipt_voucher(const void* bytes, size_t len, int n, int* port, size_t* voucher_len);

#ifdef __cplusplus
}
#endif
#endif
