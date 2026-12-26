/* One match at a time between two machines.
 *
 * Give it inputs, then do what its events say: SAVE, LOAD, ADVANCE. Networking never opens a socket
 * or picks a clock: you pass packets and the time in, so it works over any transport and
 * runs the same in a test. Byte layout of the packets: docs/WIRE.md.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_SESSION_H
#define OMC_SESSION_H
#include <stddef.h>
#include <stdint.h>

#include "omc/identity.h"
#include "omc/record.h"
#include "omc/slack.h"
#ifdef __cplusplus
extern "C" {
#endif

/* First contact with a matchmade opponent, including ticket links (docs/WIRE.md). */
#define OMC_MEET_US 60000000u
#define OMC_ENGINE_RELEASE_MAX 64
#define OMC_INPUT_SCHEMA_MAX 64
#define OMC_INPUT_MISMATCH "the other player uses a different controller input format"
#define OMC_RESIM_AUTO UINT32_MAX
#define OMC_ENGINE_MISMATCH "the other player is on a different engine release"

typedef struct omc_session omc_session;

typedef enum {
  /* ---- your game, in the order listed ---- */
  OMC_SAVE = 1, /* keep the state as it is now, before `frame` runs */
  OMC_LOAD,     /* go back to the state saved for `frame` */
  OMC_ADVANCE,  /* run `frame` with `inputs`; rolling_back: no sound, no picture needed */

  /* ---- the session ---- */
  OMC_CONNECTED = 32, /* text = mode; peer details: omc_peer() */
  OMC_REJECTED,       /* text = why: contract, profile, mode, fingerprint, OMC_ENGINE_MISMATCH or OMC_INPUT_MISMATCH */
  OMC_PROPOSAL,       /* data = the other player's picks, in the profile's format */
  OMC_SETUP,          /* data = the match's setup record. Load it and hold it at its start.
                         ports = the ports this machine plays. Host: then omc_barrier(), omc_ready() */
  OMC_BARRIER,        /* guest: the host is at the start. data = the setup record, now with the values
                         only a loaded match has. At the start too, apply them, then omc_ready() */
  OMC_START,          /* let the match go: ADVANCE events follow */
  OMC_RESULT,         /* both sides finished, agree, and have each other's result.
                         omc_session_record() is complete. Without this event there is no winner */
  OMC_DESYNC,         /* the two games differ at `frame` (mine, theirs): this match is void */
  OMC_SLOW,           /* nothing heard for 2 seconds; text "load": they are heard but haven't played their first frame for 2 s */
  OMC_LEFT            /* the match is over, without a result. text = why: quit, timeout (nothing heard, or
                         no new frame for too long), unreachable (see meet_us), error (they broke the contract, or say we did), load (the other
                         player's game didn't finish loading in 120 s), load-here (the other side gave up on
                         this game's load), start (host: at the start 90 s and the guest still hadn't
                         committed; the guest sees picks; docs/SELECT.md), pick-timeout (we picked, they didn't in 60 s),
                         picks (they stopped waiting for us), lobby (both picked but no SETUP in 180 s;
                         docs/SELECT.md), refused (the host's setup was refused; the driver). See omc_accept */,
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
  uint32_t struct_size;   /* set to sizeof(omc_config) before omc_session_new */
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
   * given to a friend. Nonzero values below OMC_MEET_US (60 s) are raised to that minimum
   * so the other game has time to boot. The window starts at the first omc_update. The relay
   * (omc_udp_relay) is tried alongside the direct entries from the first packet. */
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
  /* HELLO field 10: the netcode release, 1..64 visible ASCII bytes, case sensitive. NULL reads
   * OMC_ENGINE_RELEASE. Empty or unset means unknown, compatible only with another unknown. */
  const char* engine_release;
  /* Replay time per update in us. 0 keeps the original schedule. OMC_RESIM_AUTO reserves
   * the measured normal frame and 5% of frame_us. The driver selects AUTO by default. */
  uint32_t resim_budget_us;
  uint64_t (*frame_clock_us)(void*); /* monotonic, sampled at plan handoff and omc_frame_done */
  void* frame_clock_ctx;
  uint32_t pacing; /* 1: consume omc_take_pacing_us_at. 0: legacy whole-frame sync waits. */
  /* HELLO field 12: profile's wire format id, 1..64 visible ASCII bytes. NULL omits it
   * for legacy peers. When declared, input_bytes travels with it. */
  const char* input_schema;
} omc_config;

/* Existing binaries query the v2 size and pass only the prefix through pacing.
 * New source uses the v3 layout including input_schema. Stats are unchanged. */
size_t omc_sizeof_config(void); /* original binary symbol for v2 */
size_t omc_sizeof_config_v2(void);
omc_session* omc_session_new_v2(const omc_config*);
size_t omc_sizeof_config_v3(void);
#define omc_sizeof_config omc_sizeof_config_v3
size_t omc_sizeof_stats(void);

/* Unsized binaries must fail to link instead of mistaking a host flag or an old
 * RTT value in an output buffer for a valid size. Keep the C source names. */
#define omc_session_new omc_session_new_v3
#define omc_get_stats omc_get_stats_v2
omc_session* omc_session_new(const omc_config*); /* copies everything. NULL: a setting is refused */
void omc_session_free(omc_session*);

/* Sized opt-in for OMC0. Set both struct_size fields to sizeof their own
 * struct. A configured engine release takes precedence over the legacy
 * binary offer (both use HELLO field 10). See docs/SUGGEST.md. */
typedef struct {
  uint32_t struct_size;
  omc_config base;
  uint32_t suggest; /* 0 or 1 */
  /* 1 for a host already trimming its frame rate from frames_ahead.
   * Keep Orca's two-frame emergency wait. Mutually exclusive with base.pacing. */
  uint32_t external_pacing;
} omc_config_omc0_v4;
size_t omc_sizeof_config_omc0_v4(void);
omc_session* omc_session_new_omc0_v4(const omc_config_omc0_v4*);

/* Say what you can play, before the first omc_update. `fingerprint`: 32 bytes. */
int omc_offer_mode(omc_session*, const char* mode, const uint8_t* fingerprint);

/* Give it every packet that arrives. `now_us`: any clock that only goes forward. Returns 1 when the
 * packet authenticated for routing. SUGGEST always returns 0. For queued packets
 * pass their arrival stamp on the update clock. Use omc_udp_poll for address changes. */
int omc_receive(omc_session*, const void* packet, size_t len, uint64_t now_us);

/* Call once per frame, all the time: in menus and loading screens too. Returns what to do, in
 * order; valid until the next call. A call without inputs since the last frame only rolls back, so a game
 * with time to spare can do that early. No ADVANCE while playing = show the last picture again and wait
 * a frame. */
const omc_event* omc_update(omc_session*, uint64_t now_us, int* n_events);
/* With frame_clock_us, call after each ADVANCE, in order, including replays. The driver does this. */
void omc_frame_done(omc_session*, uint32_t frame);
/* Between updates, including on omc_drv_session(). Takes the same values as resim_budget_us. */
void omc_set_resim_budget(omc_session*, uint32_t us);

/* Set config.pacing or enable before play to replace whole-frame sync waits (default off).
 * After the last ADVANCE and frame_done, add this signed adjustment to the normal frame
 * interval once. Positive holds, negative shortens sleep. Never run another catch-up loop.
 * No new frame, a second take or pacing off returns zero. */
void omc_set_pacing(omc_session*, int enabled);
/* Sample the omc_update clock again at consumption for the rolling rate limit. */
int32_t omc_take_pacing_us_at(omc_session*, uint64_t now_us);
/* For synchronous simulations where no time elapses since the latest update/receive. */
int32_t omc_take_pacing_us(omc_session*);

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
/* Before the first update, opt into a shared pick screen (returns 0 on success).
 * After CONNECTED, shared is true only if both offered it. In either mode propose
 * your own final pick independently. The second pick has 60 s from the first. */
int omc_offer_shared_picks(omc_session*);
int omc_shared_picks(const omc_session*);

/* OMC0 HELLO field 19, bit 2. Offer before the first update only if the game
 * implements the P+ shared-queue singles rule. Never offer in a private match.
 * After CONNECTED, true only for a mutual offer. */
int omc_offer_no_pause(omc_session*);
int omc_no_pause(const omc_session*);

/* OMC0 HELLO field 19, bit 16: P+ mode "1v1" plays stage 31 with its hazards. Offer before the first update,
 * in a queue or not, if the game loads the setup's hazards_off. After CONNECTED, true only for a mutual offer:
 * then the host calls omc_bpp0_stage_hazards after omc_bpp0_rules. Else hazards stay off on every stage. */
int omc_offer_stage_hazards(omc_session*);
int omc_stage_hazards(const omc_session*);

/* HELLO field 19. Offer before the first update. After CONNECTED, both peers must
 * have opted in before either uses the profile's new memory and task ID rules. */
#define OMC_FEAT_START_MEMORY 128u
int omc_offer_start_memory(omc_session*);
int omc_start_memory(const omc_session*);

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
 * accepting. A host at the start (its omc_ready went) waits 90 s for this, then leaves unscored: OMC_LEFT
 * "start" on the host, "picks" on the guest (SELECT.md, "The start wait"). */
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

void omc_leave(omc_session*, const char* why); /* "quit", "error", "picks": WIRE.md, LEAVE reasons */

/* A matchmade match that never started here: the player backed out, or the game couldn't load it, before
 * the first checkpoint. Tells the launcher holding this computer's matchmaker socket (omc-client, the
 * YouGame app), which sends didnt-start: this computer leaves the queue and the others search again with
 * their waiting time. Call it on the computer that ended the match, not on the one that sees the other
 * leave: the matchmaker puts that one back in the queue ("cancelled", reason didnt-start, then "waiting").
 * It writes why (a few words) to the file OMC_DIDNT_START names; the launcher sets that variable and
 * watches the file. Call omc_leave as well if a session is open. s may be NULL (no session yet).
 * 0: told. -1: a checkpoint has passed, so this is a real match: end it with omc_leave. -2: no launcher
 * listens (OMC_DIDNT_START unset) or the file can't be written. Only for a match that never connected (no
 * HELLO, or the link gone before SETUP). A game that stops waiting for the other side's PROPOSAL leaves with
 * omc_leave(s, "picks") instead, and scores nothing (SELECT.md, "Waiting for picks"). */
int omc_didnt_start(const omc_session* s, const char* why);

/* The plain line to show for the other side's LEAVE reason (OMC_LEFT's text; WIRE.md, LEAVE reasons), with
 * "The other player" for their name: "picks" -> "The other player stopped waiting for your pick"; also this
 * side's own limits as OMC_LEFT gives them (lobby, load-here, start). A reason this build doesn't know (NULL or
 * empty included) -> "The other player left", never an error. Static text. */
const char* omc_left_text(const char* why);

typedef struct {
  uint32_t struct_size;  /* set to sizeof(omc_stats) before the first read */
  uint32_t rtt_us;
  float frames_ahead;    /* of the other side */
  uint32_t frame;        /* next new frame, unchanged during a split rollback */
  uint32_t confirmed;    /* every input before this frame is known */
  uint32_t rollbacks, longest_rollback, waits;
  uint32_t checks_equal; /* checkpoints equal on both sides so far; one that differs is a DESYNC */
  uint32_t wrong_frames; /* frames awaiting correction, including unfinished replays */
  /* rtt_us is a running average that starts at the first round trip, so one late first sample stays in it
   * for many more. These are the raw ones: the last rtt_count (at most OMC_RTT_KEPT), oldest first, and
   * their median (the lower middle; 0 before the first). Pick a delay from the median. */
  uint32_t rtt_median_us, rtt_count;
  uint32_t rtt_recent_us[8];
  uint32_t resim_frames, resim_ewma_us, resim_p95_us; /* last 32 replays within two seconds */
  uint32_t budget_overruns, delay_raises; /* updates over budget, temporary one-frame increases */
  uint32_t effective_delay; /* configured delay plus the temporary increase, at most 15 */
  uint32_t pacing_corrections; /* nonzero instructions taken */
  uint64_t pacing_held_us; /* sum of positive instructions */
  uint32_t pacing_samples, pacing_deadband; /* eligible advances, those in the dead band */
  uint32_t pacing_flips, pacing_flips_per_minute; /* direction changes, those in the last 60 s */
} omc_stats;
#define OMC_RTT_KEPT 8
/* Returns -1 for an unknown size without touching the output, otherwise 0. */
int omc_get_stats(const omc_session*, omc_stats*);

/* This match's arrival slack (omc/slack.h): for each of their inputs, how long before this side started its
 * frame it arrived, measured from omc_receive's time (pass the time a packet arrived, not when it was
 * read, for an honest number; the round trip and frames_ahead use that time too). */
void omc_get_slack(const omc_session*, omc_slack*);

/* ---- input suggestions (optional; both sides must offer them: omc_config_omc0_v4.suggest) ----
 * Between frames, the local pad changed: what the next omc_add_input for a port will most likely get goes to the other
 * side at once, in a SUGGEST packet, and it guesses with it until our real input arrives. Real inputs, checkpoints and
 * results never change, so a match plays the same with or without them.
 *
 * From a pad sampler on another thread, without ever touching the session there: on the session's thread, after each
 * omc_update, copy what a SUGGEST needs into a context (omc_suggest_prepare); on the sampler's, build packets from that
 * copy alone (omc_suggest_build). Guard the context with your own lock; send the packets on the session's transport,
 * one send at a time with the session's own sends. Use one context for the match or the single-thread API, never
 * both. The context contains session key material. Clear it when done. clean must be safe on the sampler thread. */
typedef struct {
  int ok;               /* a match is playing and both sides offered suggestions */
  uint32_t frame;       /* where the next omc_add_input lands: the next frame to run + the delay */
  uint32_t num;         /* the newest suggestion number built (kept across prepares) */
  uint32_t sent;        /* packets built (kept across prepares) */
  uint8_t match, ports, host, ident;
  uint8_t id[8], key[32];
  uint16_t input_bytes;
  void (*clean)(uint8_t* input);
} omc_suggest_ctx;
/* Session's thread. Keeps `num` and `sent`; zero the context once before the first call. */
void omc_suggest_prepare(const omc_session*, omc_suggest_ctx*);
/* Any thread; reads and writes only the context. One packet into `out` (cap: at least 1200 bytes): its length, or 0
 * when there is nothing to send (no match playing, not offered by both, or not a port played here). */
size_t omc_suggest_build(omc_suggest_ctx*, int port, const void* input, uint8_t* out, size_t cap);
/* Both in one, for a game that suggests on the session's own thread. */
size_t omc_suggest_packet(omc_session*, int port, const void* input, uint8_t* out, size_t cap);
typedef struct {
  int negotiated;    /* both sides offered them, for this match */
  uint32_t sent;     /* built by omc_suggest_packet (prepare/build users: omc_suggest_ctx.sent) */
  uint32_t received; /* theirs that arrived */
  uint32_t used;     /* frames that first ran on a suggestion of theirs */
  uint32_t helped;   /* of those, right where repeating their last input would have been wrong */
  uint32_t hurt;     /* wrong where repeating would have been right */
  uint32_t judge_off; /* times their suggestions were set aside for doing more harm than good */
} omc_suggest_stats;
void omc_get_suggest(const omc_session*, omc_suggest_stats*);

/* A worker saves live evidence under $OMC_DATA_DIR/Matches (default per-user data).
 * omc_session_free drains outstanding writes.
 * See docs/INTEGRATE.md for the journal, record and signed receipt. */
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
