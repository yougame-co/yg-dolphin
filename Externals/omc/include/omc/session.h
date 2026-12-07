/* One match at a time between two machines.
 *
 * Give it inputs, then do what its events say: SAVE, LOAD, ADVANCE. It never opens a socket, starts
 * a thread or reads a clock: you pass packets and the time in, so it works over any transport and
 * runs the same in a test. Byte layout of the packets: docs/WIRE.md.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_SESSION_H
#define OMC_SESSION_H
#include <stddef.h>
#include <stdint.h>

#include "omc/identity.h"
#include "omc/record.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct omc_session omc_session;

typedef enum {
  /* ---- your game, in the order listed ---- */
  OMC_SAVE = 1, /* keep the state as it is now, before `frame` runs */
  OMC_LOAD,     /* go back to the state saved for `frame` */
  OMC_ADVANCE,  /* run `frame` with `inputs`; rolling_back: no sound, no picture needed */

  /* ---- the session ---- */
  OMC_CONNECTED = 32, /* text = mode; peer details: omc_peer() */
  OMC_REJECTED,       /* text = why: contract, profile, mode, fingerprint */
  OMC_PROPOSAL,       /* data = the other player's picks, in the profile's format */
  OMC_SETUP,          /* data = the match's setup record. Load it and hold it at its start.
                         ports = the ports this machine plays. Host: then omc_barrier(), omc_ready() */
  OMC_BARRIER,        /* guest: the host is at the start. data = the setup record, now with the values
                         only a loaded match has. At the start too, apply them, then omc_ready() */
  OMC_START,          /* let the match go: ADVANCE events follow */
  OMC_RESULT,         /* both sides finished, agree, and have each other's result.
                         omc_session_record() is complete. Without this event there is no winner */
  OMC_DESYNC,         /* the two games differ at `frame` (mine, theirs): this match is void */
  OMC_SLOW,           /* nothing heard for 2 seconds */
  OMC_LEFT            /* the match is over, without a result. text = why: quit, timeout (nothing heard, or
                         no new frame for too long), unreachable (see meet_us), error (they broke the contract, or say we did), load (the other
                         player's game didn't finish loading in 120 s), load-here (the other side gave up on
                         this game's load). See omc_accept */,
  OMC_SELECT          /* while choosing: data = the other player's newest pick, in the profile's picks format.
                         Show it; never act on it. Only PROPOSAL and SETUP count. docs/SELECT.md */
} omc_event_type;

typedef struct {
  omc_event_type type;
  uint32_t frame;
  const uint8_t* inputs; /* ADVANCE: every playing port's input, ports ascending */
  int rolling_back;      /* ADVANCE */
  uint8_t ports;         /* SETUP: bit n = port n is played here */
  const uint8_t* data;   /* PROPOSAL, SETUP */
  size_t len;
  const char* text;
  uint64_t mine, theirs; /* DESYNC */
  uint8_t their_ports;   /* SETUP: the ports the other side plays */
} omc_event;

typedef struct {
  int host;               /* exactly one side is the host */
  const void* secret;     /* random, 10 bytes or more, shared by both sides, for this session only */
  size_t secret_len;
  const char* profile;    /* "brawl-pplus@0" */
  const char* build;      /* shown and logged, never compared */
  const char* name;       /* the player's, may be NULL */
  const void* token;      /* opaque, handed to the other side as is. May be NULL */
  size_t token_len;
  uint16_t input_bytes;   /* per port, per frame */
  uint32_t first_frame;   /* the game's own number for the first frame */
  uint32_t hash_every;    /* frames between checkpoints */
  uint32_t frame_us;      /* length of a frame in microseconds: 16683 for 59.94 Hz */
  uint8_t delay;          /* local input delay in frames */
  uint8_t max_prediction; /* frames you can roll back, 0 to 32. The smaller of the two sides is used */
  void (*send)(void* ctx, const void* packet, size_t len); /* at most 1200 bytes */
  void* ctx;
  /* The rules of the agreed mode: not 0 = this match is refused. Asked on both sides for the setup record
   * (setup = NULL), then for the complete one (setup = the first). ports: every playing port. NULL
   * accepts anything a host sends. Brawl P+: omc_bpp0_check. */
  int (*check)(const char* mode, const void* record, size_t len, const void* setup, size_t setup_len,
               uint8_t ports);
  /* Makes one port's input for one frame safe to give to the game. Called on yours before it is sent, and
   * on theirs when it arrives: their build may have been changed. The same input must always come out the
   * same, and an input already cleaned unchanged. NULL: the game takes any bytes. Brawl P+: omc_bpp0_clean. */
  void (*clean)(uint8_t* input);
  /* How long to wait for the other side's first packet, in microseconds. 0 = for ever, right for a code
   * given to a friend. 30000000 when a matchmaker found the opponent, who is there now or never. */
  uint32_t meet_us;
  /* For signed results (omc/identity.h). NULL: play without. Match parts are dated by the host's clock, so
   * give it the time: Unix seconds, when the session is made. The profile's and modes' names must then be
   * printable ASCII. */
  const omc_identity* me;
  uint64_t unix_time;
} omc_config;

omc_session* omc_session_new(const omc_config*); /* copies everything. NULL: a setting is refused */
void omc_session_free(omc_session*);

/* Say what you can play, before the first omc_update. `fingerprint`: 32 bytes. */
int omc_offer_mode(omc_session*, const char* mode, const uint8_t* fingerprint);

/* Give it every packet that arrives. `now_us`: any clock that only goes forward. Returns 1 when the
 * packet really came from the other side, so you know which address is theirs. */
int omc_receive(omc_session*, const void* packet, size_t len, uint64_t now_us);

/* Call once per frame, all the time: in menus and loading screens too. Returns what to do, in
 * order; valid until the next call. A call without inputs since the last frame only rolls back, so a game
 * with time to spare can do that early. No ADVANCE while playing = show the last picture again and wait
 * a frame. */
const omc_event* omc_update(omc_session*, uint64_t now_us, int* n_events);

/* ---- before a match ---- */
/* build and name come from the other player: UTF-8, at most 64 and 32 bytes, no control characters. They
 * may say anything else. */
typedef struct {
  const char *build, *name, *mode;
  const uint8_t* token;
  size_t token_len;
  uint8_t delay, max_prediction;
  const uint8_t* identity; /* for omc_identity_read. NULL: they showed none, so nothing gets signed */
  size_t identity_len;
} omc_peer_info;
int omc_peer(const omc_session*, omc_peer_info*); /* 0 once connected */
/* While choosing (before a match, and between matches): your current pick, for the other side to show as it
 * changes. Call it whenever the pick changes; the same pick again sends nothing new. Optional, skippable by
 * the other build, never binding: PROPOSAL is the pick you commit to. 0 = taken. At most 256 bytes. */
int omc_select(omc_session*, const void* picks, size_t len);
int omc_propose(omc_session*, const void* picks, size_t len);
/* Host: the match to load. host_ports and guest_ports: bit n = port n. Starts match after match.
 * Refused (1) when it fails the check, as is omc_barrier. */
int omc_setup(omc_session*, const void* record, size_t len, uint8_t host_ports, uint8_t guest_ports);
/* Host, held at the match's start: the same setup record with everything filled in. */
int omc_barrier(omc_session*, const void* record, size_t len);
/* Guest, after SETUP: this player is past picking (left the select screens), so the match is loading now.
 * From here, and from the host's SETUP, a load that doesn't finish in 120 s ends the match with OMC_LEFT
 * "load" (the other player's game didn't finish loading) on the side that waited, "load-here" on the
 * slow one. Before both have committed there is no limit while packets come. omc_ready counts as
 * accepting. A game that never calls this still plays, but its host has no load limit before its READY:
 * a guest still choosing and a guest stuck loading look the same, and a live link is never cut. */
int omc_accept(omc_session*);
/* Match held at its first frame: the L1 of that state. Refused (1) before the barrier. */
int omc_ready(omc_session*, uint64_t start_l1);

/* ---- during a match ---- */
/* Every frame, before omc_update, for each port played here. No new frame runs without it, so a game
 * can play its own countdown after START and begin feeding inputs when that is over. */
int omc_add_input(omc_session*, int port, const void* input);
/* Optional, for fewer rollbacks: before running the ADVANCE for `frame`, give omc_receive what came since
 * omc_update, then call this. That frame and those after it take the new inputs, in the events you have.
 * Call it before running that frame, never after. Copy the events first: omc_receive may move them. */
void omc_refresh(omc_session*, uint32_t frame);
/* After running a checkpoint frame (frame % hash_every == 0), rolling back or not: its L1. It is
 * compared once no input can still change it. */
int omc_add_hash(omc_session*, uint32_t frame, uint64_t l1);
/* After running the frame that ends the match. Fill in final_frame, final_l1 and the ports. A
 * rollback past that frame cancels it: call again when the match ends again. */
int omc_finish(omc_session*, const omc_result*);

/* Change the local input delay, any time: 0 to 15 frames. omc_stats.rtt_us is known soon after
 * connecting. During a match, raising it repeats an input for the extra frames and lowering it drops
 * as many. The other side isn't told. */
int omc_set_delay(omc_session*, uint8_t frames);

void omc_leave(omc_session*, const char* why); /* "quit" or "error" */

/* A matchmade match that never started here: the player backed out, or the game couldn't load it, before
 * the first checkpoint. Tells the launcher holding this computer's matchmaker socket (omc-client, the
 * YouGame app), which sends didnt-start: this computer leaves the queue and the others search again with
 * their waiting time. Call it on the computer that ended the match, not on the one that sees the other
 * leave: the matchmaker puts that one back in the queue ("cancelled", reason didnt-start, then "waiting").
 * It writes why (a few words) to the file OMC_DIDNT_START names; the launcher sets that variable and
 * watches the file. Call omc_leave as well if a session is open. s may be NULL (no session yet).
 * 0: told. -1: a checkpoint has passed, so this is a real match: end it with omc_leave. -2: no launcher
 * listens (OMC_DIDNT_START unset) or the file can't be written. Never for slow picks: waiting for the other
 * side's SELECT/PROPOSAL has no time limit while its packets come; only once the link is gone (SELECT.md). */
int omc_didnt_start(const omc_session* s, const char* why);

typedef struct {
  uint32_t rtt_us;
  float frames_ahead;    /* of the other side */
  uint32_t frame;        /* the next one to run */
  uint32_t confirmed;    /* every input before this frame is known */
  uint32_t rollbacks, longest_rollback, waits;
  uint32_t checks_equal; /* checkpoints equal on both sides so far; one that differs is a DESYNC */
  uint32_t wrong_frames; /* frames the next omc_update rolls back, from what has arrived so far */
} omc_stats;
void omc_get_stats(const omc_session*, omc_stats*);

/* The match so far, kept for you: setup, start L1, final inputs, checkpoints, result. Save it at the
 * end, a desync included. Add your own keys or proof rows. Replaced by the next match. */
omc_record* omc_session_record(omc_session*);

/* The last match's signed receipt, after OMC_RESULT, OMC_DESYNC or OMC_LEFT. NULL when there is none: a
 * side without an identity, a wrong signature, or a match that ended before its first checkpoint. Valid
 * until the next call or match. A receipt never changes how a match ends. */
const void* omc_session_receipt(omc_session*, size_t* len);

#ifdef __cplusplus
}
#endif
#endif
