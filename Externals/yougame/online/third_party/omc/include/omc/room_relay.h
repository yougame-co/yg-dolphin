/* Room relay: a match's packets through YouGame's room, for a pair whose direct link failed.
 *
 * Your build already talks to a YouGame room over its socket (Orca's Finder, the YouGame online library). When
 * the direct link between the two seats doesn't come up on one side or both, this carries the match through
 * that room instead of failing it: each packet goes out as {"t":"omc","to":<peer>,"d":<base64>} and arrives as
 * {"t":"omc","from":<peer>,"d":<base64>}. The room passes them on and keeps nothing; lost frames are lost, as
 * over UDP. docs/ROOM_RELAY.md.
 *
 * You keep the room socket, your phases and your own LINK answers ("does my direct link work"). This file owns
 * the rest: the "relay" capability message, whether the pair can relay (the room's welcome says room.omc, and the
 * other copy sent its capability), the switch and its why, the omc_link the match gets, the room's carrier
 * report, the other player leaving a relayed match, and the log lines. The wire is the same as Orca 0.3.36m's
 * own, so copies on either side relay to each other.
 *
 * Threads: every omc_rr_* call is the room thread's (the one that reads and writes the room socket). The omc_link
 * from omc_rr_start is the match thread's, as any link. The two meet only inside this file, under a short lock
 * that is never held while one of your callbacks runs: a slow room socket never stalls the match thread.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_ROOM_RELAY_H
#define OMC_ROOM_RELAY_H
#include <stddef.h>
#include <stdint.h>

#include "omc/udp.h" /* omc_link */
#ifdef __cplusplus
extern "C" {
#endif

typedef struct omc_room_relay omc_room_relay;

typedef struct {
  void* ctx;
  /* One text frame for the room socket, as is. Called only from inside the omc_rr_* calls (the room thread).
   * Must not block for long: the relay's queue keeps filling meanwhile and drops its oldest. 0 = sent. */
  int (*send_frame)(void* ctx, const char* frame, size_t len);
  /* Any thread (the match thread, mostly): the match queued packets, so call omc_rr_pump on the room thread soon.
   * One call per batch. NULL when you call omc_rr_pump every room tick anyway. */
  void (*wake)(void* ctx);
  /* One log line, no newline: "omc: match carrier room-relay (no_direct)". Room thread. NULL = stderr. */
  void (*log)(void* ctx, const char* line);
} omc_room_host;
/* ctx stays valid until omc_rr_free has returned AND the link handed out by omc_rr_start has had its done().
 * From inside a callback, omc_rr_end is the only omc_rr_* call allowed (never omc_rr_free). */

omc_room_relay* omc_rr_new(const omc_room_host*); /* copies it. NULL: no send_frame, or no memory */
void omc_rr_free(omc_room_relay*);                /* omc_rr_end first if a match is on. A link still out stays valid */

/* ---- what the room says ---- */
#define OMC_RR_HOST 0      /* yours: handle it as you would without this file (it may still have read it) */
#define OMC_RR_TAKEN 1     /* this file's (a relayed packet, the other copy's capability): drop it */
#define OMC_RR_PEER_LEFT 2 /* a players frame during a relayed match without the other player: they left */
/* Every frame from the room socket, before your own handling. The welcome's room.omc is read here (and the
 * welcome is still yours). While omc_rr_relaying(), the room's player list is this file's to judge: skip your own
 * seat logic on players frames then, and end the match on OMC_RR_PEER_LEFT (logged once). */
int omc_rr_frame(omc_room_relay*, const char* frame, size_t len);
/* The room socket closed (0), or opened again (1; its welcome says it too). While it is closed, packets the match
 * sends are dropped, as a link drops them, and the pair can't start relaying. */
void omc_rr_socket(omc_room_relay*, int up);
/* The match's other player, by room player id (at most 128 bytes), or NULL when there is none any more. A new peer
 * forgets the last one's capability. When the room relays, this sends this copy's capability to the room: call it
 * BEFORE you send your LINK answer, as the room keeps one socket's frames in order. */
void omc_rr_peer(omc_room_relay*, const char* peer_id);

/* ---- the decision ---- */
/* 1 when this pair can relay: the room's welcome said room.omc and the other copy sent its capability. Ask it before
 * you treat a failed direct link as final (Orca: LinkFailed's didnt-start, and peer_left before "a match is ready"):
 * a pair that can relay settles that in omc_rr_start instead. */
int omc_rr_can_relay(const omc_room_relay*);

#define OMC_RR_NO 0      /* this copy's LINK answer, or the other copy's: no direct link */
#define OMC_RR_YES 1     /* a working direct link */
#define OMC_RR_SILENT -1 /* the other copy's: it never answered */
/* Both LINK answers are in. link_close: how this copy's direct link last closed (the app's close code, e.g.
 * "peer_silent"), or NULL. Returns:
 *   0  both YES: the direct link carries it. The room gets carrier "direct"; hand the match your direct link.
 *   1  the pair relays: *out is the relay's link, for the match (omc_drv_link, or your own). The room gets carrier
 *      "relay" with its why, from link_close alone as Orca's own relay says it: peer_silent when the link
 *      closed peer_silent, else no_direct.
 *  -1  no direct link and no relay (an older copy, an older rooms Worker, the socket closed): fail the match as
 *      before; omc_rr_fail_reason() says why. */
int omc_rr_start(omc_room_relay*, int mine, int theirs, const char* link_close, omc_link* out);
/* Why the last omc_rr_start had no direct link, for the words a failed start shows, the same in every build:
 * "link_no" (this copy's link didn't work), "peer_no" (the other copy's didn't), "peer_silent" (the other copy
 * never answered, or its link went quiet), or NULL (both worked, or no omc_rr_start since omc_rr_end). */
const char* omc_rr_fail_reason(const omc_room_relay*);

/* Sends what the match queued, oldest first. Call it on wake (or every room tick). */
void omc_rr_pump(omc_room_relay*);
/* 1 while a relayed match is on: from omc_rr_start's 1 until omc_rr_end. */
int omc_rr_relaying(const omc_room_relay*);

typedef struct {
  uint64_t sent, sent_bytes, got, got_bytes; /* packets and their bytes (decoded), each way */
  uint64_t dropped;                          /* queue full either way, or sent while the socket was closed */
  uint64_t us;                               /* since omc_rr_start */
} omc_rr_stats;
int omc_rr_stats_get(const omc_room_relay*, omc_rr_stats*); /* 0 during a relayed match, else -1 */

/* The match is over, or the search starts again: a relayed match's link stops (its read returns 0, its send drops),
 * its totals are one log line, and the peer, its capability and the fail reason are forgotten. The room's
 * welcome flag stays with the socket. Safe when nothing is on. */
void omc_rr_end(omc_room_relay*);

#ifdef __cplusplus
}
#endif
#endif
