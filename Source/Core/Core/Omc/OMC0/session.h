/* One match at a time between two machines.
 *
 * Give it inputs, then do what its events say: SAVE, LOAD, ADVANCE. It never opens a socket, starts
 * a thread or reads a clock: you pass packets and the time in, so it works over any transport and
 * runs the same in a test. Byte layout of the packets: docs/WIRE.md.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC0_SESSION_H
#define OMC0_SESSION_H
#include <stddef.h>
#include <stdint.h>
#include "slack.h"

#include "omc/identity.h"
#include "omc/record.h"
#ifdef __cplusplus
extern "C" {
#endif

/* The meet window for a matchmade opponent: 60 s from this side's session start (docs/WIRE.md). */
#define OMC_MEET_US 60000000u

typedef struct omc0_session omc0_session;

typedef enum {
  /* ---- your game, in the order listed ---- */
  OMC0_SAVE = 1, /* keep the state as it is now, before `frame` runs */
  OMC0_LOAD,     /* go back to the state saved for `frame` */
  OMC0_ADVANCE,  /* run `frame` with `inputs`; rolling_back: no sound, no picture needed */

  /* ---- the session ---- */
  OMC0_CONNECTED = 32, /* text = mode; peer details: omc0_peer() */
  OMC0_REJECTED,       /* text = why: contract, profile, mode, fingerprint */
  OMC0_PROPOSAL,       /* data = the other player's picks, in the profile's format */
  OMC0_SETUP,          /* data = the match's setup record. Load it and hold it at its start.
                         ports = the ports this machine plays. Host: then omc0_barrier(), omc0_ready() */
  OMC0_BARRIER,        /* guest: the host is at the start. data = the setup record, now with the values
                         only a loaded match has. At the start too, apply them, then omc0_ready() */
  OMC0_START,          /* let the match go: ADVANCE events follow */
  OMC0_RESULT,         /* both sides finished, agree, and have each other's result.
                         omc0_session_record() is complete. Without this event there is no winner */
  OMC0_DESYNC,         /* the two games differ at `frame` (mine, theirs): this match is void */
  OMC0_SLOW,           /* nothing heard for 2 seconds */
  OMC0_LEFT            /* the match is over, without a result. text = why: quit, timeout (nothing heard, or
                         no new frame for too long), unreachable (see meet_us), error (they broke the contract, or say we did), load (the other
                         player's game didn't finish loading in 120 s), load-here (the other side gave up on
                         this game's load), start (host: at the start 90 s and the guest still hadn't
                         committed; the guest sees picks; docs/SELECT.md), lobby (a PROPOSAL went or came but no SETUP followed in 180 s;
                         docs/SELECT.md), refused (the host's setup was refused; the driver). See omc0_accept */,
  OMC0_SELECT          /* while choosing: data = the other player's newest pick, in the profile's picks format.
                         Show it; never act on it. Only PROPOSAL and SETUP count. docs/SELECT.md */
} omc0_event_type;

typedef struct {
  omc0_event_type type;
  uint32_t frame;
  const uint8_t* inputs; /* ADVANCE: every playing port's input, ports ascending */
  int rolling_back;      /* ADVANCE */
  uint8_t ports;         /* SETUP: bit n = port n is played here */
  const uint8_t* data;   /* PROPOSAL, SETUP */
  size_t len;
  const char* text;
  uint64_t mine, theirs; /* DESYNC */
  uint8_t their_ports;   /* SETUP: the ports the other side plays */
} omc0_event;

typedef struct {
  int host;               /* exactly one side is the host */
  const void* secret;     /* random, 10 bytes or more, shared by both sides, for this session only */
  size_t secret_len;
  const char* profile;    /* "brawl-pplus@0" */
  const char* build;      /* shown and logged, never compared */
  const char* name;       /* the player's, may be NULL: then $OMC_PLAYER_NAME (omc-client sets it), else "Player" */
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
   * given to a friend. OMC_MEET_US when a matchmaker found the opponent. Any other value counts as
   * OMC_MEET_US at least: the window is the library's, not the game's, so a peer that boots late still
   * meets. It runs from this side's omc0_session_new, not from the go, and the relay (omc0_udp_relay) is
   * tried alongside the direct entries from the first packet, not after them. */
  uint32_t meet_us;
  /* For signed results (omc/identity.h). NULL: play without. Match parts are dated by the host's clock, so
   * give it the time: Unix seconds, when the session is made. The profile's and modes' names must then be
   * printable ASCII. */
  const omc_identity* me;
  uint64_t unix_time;
  /* The matchmaker's equivalence group (docs/WIRE.md, HELLO field 9): "<64 hex>,<64 hex>,...", the fingerprints
   * proven to play each other, sorted ascending, 1 to 24. A mode then also meets a build whose fingerprint for it
   * is another one of the group, when that side holds the same group. NULL: $OMC_EQUIV. "" or a list that
   * doesn't parse: none, so only equal fingerprints meet (as before). */
  const char* equiv;
  /* 1: offer input suggestions (HELLO fields 19 and 10; see omc0_suggest_packet). Used only when the other side offers
   * them too, so an older build never sees one. 0: off. */
  int suggest;
  /* 1: offer time sync v2 (HELLO field 19, OMC0_FEAT_TIMESYNC2; omc0_get_timesync2). Used only when the other
   * side offers it there too: then each SYNC also carries this side's measured lead, and this side waits a
   * whole frame only as a backstop (the host paces instead). 0: off. */
  int timesync2;
  /* 1: offer to play a Project+ match from the shared queue without pausing (HELLO field 19,
   * OMC0_FEAT_NO_PAUSE; omc docs/INTEGRATE.md). Never in a private match. 0: off. */
  int no_pause;
  /* Optional test cutoff in game frames. Zero omits the field. The game requires identical offers. */
  uint32_t test_end_frame;
} omc0_config;

/* HELLO's feature bits. Field 10 carries OMC0_FEAT_SUGGEST alone, 4 bytes big-endian, and only when suggestions
 * are offered: byte for byte what Orca 0.9.66 sent, since the omc kits read field 10 as their engine release.
 * Field OMC0_HELLO_FEATURES (19, reserved for engine feature masks: omc docs/WIRE.md, OMC #151) carries the
 * whole mask, 4 bytes big-endian, after field 16, when any feature is offered. Older kits skip it. A peer's field
 * 10 is read as a mask only when it is exactly 4 bytes and the first is NUL; anything else there is a peer's text
 * engine release, which OMC0 doesn't enforce: it is ignored and never offers anything. */
#define OMC0_FEAT_SUGGEST 1u
#define OMC0_FEAT_TIMESYNC2 2u
#define OMC0_FEAT_NO_PAUSE 4u
#define OMC0_FEAT_STAGE_HAZARDS 16u
#define OMC0_FEAT_PAD_LAYOUTS 64u
#define OMC0_HELLO_FEATURES 19
#define OMC0_HELLO_TEST_END 20
/* What both sides offered: with their field 19 (`has19`), the two masks' intersection, and their field 10 is
 * never read as an offer. Without it (an older Orca, or a kit), their field 10's OMC0_FEAT_SUGGEST bit may still
 * turn suggestions on, as 0.9.66 read it, and nothing else is ever on. `field10`: their field 10 as a mask, 0 when
 * it was absent or a text release. */
uint32_t omc0_features_agreed(uint32_t mine, int has19, uint32_t field19, uint32_t field10);

omc0_session* omc0_session_new(const omc0_config*); /* copies everything. NULL: a setting is refused */
void omc0_session_free(omc0_session*);

/* Offer before the first update. After CONNECTED, true only for two offers in HELLO field 19. */
int omc0_offer_stage_hazards(omc0_session*);
int omc0_stage_hazards(const omc0_session*);
int omc0_offer_pad_layouts(omc0_session*);
int omc0_pad_layouts(const omc0_session*);
int omc0_offer_start_memory(omc0_session*);
int omc0_start_memory(const omc0_session*);

/* Say what you can play, before the first omc0_update. `fingerprint`: 32 bytes. */
int omc0_offer_mode(omc0_session*, const char* mode, const uint8_t* fingerprint);

/* Give it every packet that arrives. `now_us`: when it arrived, on omc0_update's clock (best stamped as it
 * came off the socket; the time you read it also works, but then the round trip and frames_ahead include
 * the time it waited). Returns 1 when the packet really came from the other side, so you know which
 * address is theirs. A SUGGEST returns 0 even when it is used: it has no replay window, so it must never
 * move the peer's address. */
int omc0_receive(omc0_session*, const void* packet, size_t len, uint64_t now_us);
/* Only immediately before leave: authenticate a queued HELLO without starting negotiation.
 * Consumes its sequence number, even if our own fingerprint is not ready yet. */
int omc0_peer_hello(omc0_session*, const void* packet, size_t len);

/* Call once per frame, all the time: in menus and loading screens too. Returns what to do, in
 * order; valid until the next call. A call without inputs since the last frame only rolls back, so a game
 * with time to spare can do that early. No ADVANCE while playing = show the last picture again and wait
 * a frame. */
const omc0_event* omc0_update(omc0_session*, uint64_t now_us, int* n_events);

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
  uint32_t test_end_frame;
  int no_pause; /* both sides offered it */
} omc0_peer_info;
int omc0_peer(const omc0_session*, omc0_peer_info*); /* 0 once connected */
/* While choosing (before a match, and between matches): your current pick, for the other side to show as it
 * changes. Call it whenever the pick changes; the same pick again sends nothing new. Optional, skippable by
 * the other build, never binding: PROPOSAL is the pick you commit to. 0 = taken. At most 256 bytes. */
int omc0_select(omc0_session*, const void* picks, size_t len);
int omc0_propose(omc0_session*, const void* picks, size_t len);
/* Host: the match to load. host_ports and guest_ports: bit n = port n. Starts match after match.
 * Refused (1) when it fails the check, as is omc0_barrier. */
int omc0_setup(omc0_session*, const void* record, size_t len, uint8_t host_ports, uint8_t guest_ports);
/* Host, held at the match's start: the same setup record with everything filled in. */
int omc0_barrier(omc0_session*, const void* record, size_t len);
/* Guest, after SETUP: this player is past picking (left the select screens), so the match is loading now.
 * From here, and from the host's SETUP, a load that doesn't finish in 120 s ends the match with OMC0_LEFT
 * "load" (the other player's game didn't finish loading) on the side that waited, "load-here" on the
 * slow one. Before both have committed there is no limit while packets come. omc0_ready counts as
 * accepting. A host at the start (its omc0_ready went) waits 90 s for this, then leaves unscored: OMC0_LEFT
 * "start" on the host, "picks" on the guest (SELECT.md, "The start wait"). */
int omc0_accept(omc0_session*);
/* Match held at its first frame: the L1 of that state. Refused (1) before the barrier. */
int omc0_ready(omc0_session*, uint64_t start_l1);

/* ---- during a match ---- */
/* Every frame, before omc0_update, for each port played here. No new frame runs without it, so a game
 * can play its own countdown after START and begin feeding inputs when that is over. */
int omc0_add_input(omc0_session*, int port, const void* input);
/* Withdraw this frame's unconsumed local input after a wait. Committed rows are unchanged. */
void omc0_cancel_input(omc0_session*);
/* Optional, for fewer rollbacks: before running the ADVANCE for `frame`, give omc0_receive what came since
 * omc0_update, then call this. That frame and those after it take the new inputs, in the events you have.
 * Call it before running that frame, never after. Copy the events first: omc0_receive may move them. */
void omc0_refresh(omc0_session*, uint32_t frame);
/* Recorded match only: a non-tie game set was just observed. Wait for real inputs beyond it,
 * even while the deciding frame can still be corrected. A rollback takes the observation back.
 * If nonzero, discard the rest of this update's SAVE/ADVANCE events: a replay found the set. */
int omc0_record_game_set(omc0_session*, uint32_t frame);
/* After running a checkpoint frame (frame % hash_every == 0), rolling back or not: its L1. It is
 * compared once no input can still change it. */
int omc0_add_hash(omc0_session*, uint32_t frame, uint64_t l1);
/* After running the frame that ends the match. Fill in final_frame, final_l1 and the ports. A
 * rollback past that frame cancels it: call again when the match ends again. */
int omc0_finish(omc0_session*, const omc_result*);

/* Change the local input delay, any time: 0 to 15 frames. omc0_stats.rtt_us is known soon after
 * connecting. During a match, raising it repeats an input for the extra frames and lowering it drops
 * as many. The other side isn't told. */
int omc0_set_delay(omc0_session*, uint8_t frames);

void omc0_leave(omc0_session*, const char* why); /* "quit", "error", "picks": WIRE.md, LEAVE reasons */

/* A matchmade match that never started here: the player backed out, or the game couldn't load it, before
 * the first checkpoint. Tells the launcher holding this computer's matchmaker socket (omc-client, the
 * YouGame app), which sends didnt-start: this computer leaves the queue and the others search again with
 * their waiting time. Call it on the computer that ended the match, not on the one that sees the other
 * leave: the matchmaker puts that one back in the queue ("cancelled", reason didnt-start, then "waiting").
 * It writes why (a few words) to the file OMC_DIDNT_START names; the launcher sets that variable and
 * watches the file. Call omc0_leave as well if a session is open. s may be NULL (no session yet).
 * 0: told. -1: a checkpoint has passed, so this is a real match: end it with omc0_leave. -2: no launcher
 * listens (OMC_DIDNT_START unset) or the file can't be written. Only for a match that never connected (no
 * HELLO, or the link gone before SETUP). A game that stops waiting for the other side's PROPOSAL leaves with
 * omc0_leave(s, "picks") instead, and scores nothing (SELECT.md, "Waiting for picks"). */
int omc0_didnt_start(const omc0_session* s, const char* why);

/* The plain line to show for the other side's LEAVE reason (OMC0_LEFT's text; WIRE.md, LEAVE reasons), with
 * "The other player" for their name: "picks" -> "The other player stopped waiting for your pick"; also this
 * side's own limits as OMC0_LEFT gives them (lobby, load-here, start). A reason this build doesn't know (NULL or
 * empty included) -> "The other player left", never an error. Static text. */
const char* omc0_left_text(const char* why);

typedef struct {
  uint32_t rtt_us;
  float frames_ahead;    /* this side's lead in frames, negative behind; hosts trim pace from it */
  uint32_t frame;        /* the next one to run */
  uint32_t confirmed;    /* every input before this frame is known */
  uint32_t rollbacks, longest_rollback, waits;
  uint32_t checks_equal; /* checkpoints equal on both sides so far; one that differs is a DESYNC */
  uint32_t wrong_frames; /* frames the next omc0_update rolls back, from what has arrived so far */
  /* rtt_us is a running average that starts at the first round trip, so one late first sample stays in it
   * for many more. These are the raw ones: the last rtt_count (at most OMC_RTT_KEPT), oldest first, and
   * their median (the lower middle; 0 before the first). Pick a delay from the median. */
  uint32_t rtt_median_us, rtt_count;
  uint32_t rtt_recent_us[8];
} omc0_stats;
#define OMC_RTT_KEPT 8
void omc0_get_stats(const omc0_session*, omc0_stats*);

/* Read-only snapshot for peer wait diagnostics. next_* and acked are exclusive. */
typedef struct {
  uint32_t frame, next_local, next_remote, acked, prediction;
} omc0_input_window;
omc0_input_window omc0_get_input_window(const omc0_session*);

/* The reason in their LEAVE, from when it is received; NULL without one. OMC0_LEFT brings it up to
 * half a second later. The text is valid as long as the session. */
const char* omc0_leave_reason(const omc0_session*);

/* This match's arrival slack (omc/slack.h): for each of their inputs, how long before this side started its
 * frame it arrived, measured from omc0_receive's time (pass the time a packet arrived, not when it was
 * read, for an honest number; the round trip and frames_ahead use that time too). */
void omc0_get_slack(const omc0_session*, omc0_slack*);

/* Time sync v2 (omc0_config.timesync2), for the host's pacing. Each frame this side runs, it notes how far its
 * simulation leads the newest input of theirs it has in full, plus its own input delay: frame - (confirmed - 1)
 * + delay. That is how many frames back a late input of theirs would roll it, so equal numbers on both sides
 * mean both sides roll back equally deep, whatever the link's two directions take. No round trip in it. */
#define OMC0_TS2_SAMPLES 32
typedef struct {
  int negotiated;  /* both sides offered it */
  int samples;     /* this side's samples so far, at most OMC0_TS2_SAMPLES in the mean */
  int has_peer;    /* a SYNC of theirs carried their mean */
  float local;     /* mean of this side's last OMC0_TS2_SAMPLES, in frames */
  float peer;      /* the same, theirs, as their newest SYNC said */
  uint32_t backstop_waits; /* whole frames this side waited this match: ahead by over 2.5 frames (a slow peer) */
} omc0_timesync2;
void omc0_get_timesync2(const omc0_session*, omc0_timesync2*);

/* ---- input suggestions (optional; both sides must offer them: omc0_config.suggest) ----
 * Between frames, the local pad changed: what the next omc0_add_input for a port will most likely get goes to the other
 * side at once, in a SUGGEST packet, and it guesses with it until our real input arrives. Real inputs, checkpoints and
 * results never change, so a match plays the same with or without them.
 *
 * From a pad sampler on another thread, without ever touching the session there: on the session's thread, after each
 * omc0_update, copy what a SUGGEST needs into a context (omc0_suggest_prepare); on the sampler's, build packets from that
 * copy alone (omc0_suggest_build). Guard the context with your own lock; send the packets on the session's transport,
 * one send at a time with the session's own sends. */
typedef struct {
  int ok;               /* a match is playing and both sides offered suggestions */
  uint32_t frame;       /* where the next omc0_add_input lands: the next frame to run + the delay */
  uint32_t num;         /* the newest suggestion number built (kept across prepares) */
  uint32_t sent;        /* packets built (kept across prepares) */
  uint8_t match, ports, host, ident;
  uint8_t id[8], key[32];
  uint16_t input_bytes;
  void (*clean)(uint8_t* input);
} omc0_suggest_ctx;
/* Session's thread. Keeps `num` and `sent`; zero the context once before the first call. */
void omc0_suggest_prepare(const omc0_session*, omc0_suggest_ctx*);
/* Any thread; reads and writes only the context. One packet into `out` (cap: at least 1200 bytes): its length, or 0
 * when there is nothing to send (no match playing, not offered by both, or not a port played here). */
size_t omc0_suggest_build(omc0_suggest_ctx*, int port, const void* input, uint8_t* out, size_t cap);
/* Both in one, for a game that suggests on the session's own thread. */
size_t omc0_suggest_packet(omc0_session*, int port, const void* input, uint8_t* out, size_t cap);
typedef struct {
  int negotiated;    /* both sides offered them, for this match */
  uint32_t sent;     /* built by omc0_suggest_packet (prepare/build users: omc0_suggest_ctx.sent) */
  uint32_t received; /* theirs that arrived */
  uint32_t used;     /* frames that first ran on a suggestion of theirs */
  uint32_t helped;   /* of those, right where repeating their last input would have been wrong */
  uint32_t hurt;     /* wrong where repeating would have been right */
  uint32_t judge_off; /* times their suggestions were set aside for doing more harm than good */
} omc0_suggest_stats;
void omc0_get_suggest(const omc0_session*, omc0_suggest_stats*);

/* The match so far, kept for you: setup, start L1, final inputs, checkpoints, result. Save it at the
 * end, a desync included. Add your own keys or proof rows. Replaced by the next match. */
omc_record* omc0_session_record(omc0_session*);

/* The last match's signed receipt, after OMC0_RESULT, OMC0_DESYNC or OMC0_LEFT. NULL when there is none: a
 * side without an identity, a wrong signature, or a match that ended before its first checkpoint. Valid
 * until the next call or match. A receipt never changes how a match ends. */
const void* omc0_session_receipt(omc0_session*, size_t* len);

#ifdef __cplusplus
}
#endif
#endif
