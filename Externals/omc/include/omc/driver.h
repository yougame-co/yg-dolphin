/* The match driver: everything a build used to write around omc_session, in one place.
 *
 * A build gives it a handful of callbacks (its controller, its frames, its own hash; a kit gives them for an emulated game) and calls
 * two functions a frame. The driver does the rest: join codes, the launcher's matchmade start (omc-client,
 * the YouGame app), the relay, picks and showing the other player's, the setup and the barrier, the start
 * check, inputs and rollback, checkpoints, the match's end and its winner, desyncs, leaves and load
 * timeouts, the .omr record, replays, the signed result and its receipt, and handing that receipt to the
 * launcher. omc/session.h stays as it is for builds that want to drive a session themselves.
 *
 * The driver knows no game. A profile's picks, setup, start, hash and match end reach it as the host
 * callbacks below, from one of:
 *  - the game itself (a native port: five small callbacks, examples/toy3.c);
 *  - a profile module in a kit, for a game the kit knows (the Dolphin kit's brawl-pplus@0 reads and
 *    writes Brawl P+'s memory: picks, stage, seeds, start values, game set, pause quit, its hooks);
 *  - a profile file the kit reads (docs/PROFILES.md) for a game with no module: pad format, first frame,
 *    hash regions, match-over test, picks and setup regions, start values, hook addresses and roles.
 *    A hook role is code in the kit, shared by every game that uses it ("pad-thread": write the plan's
 *    pads to an address in a format). A game whose hook must change registers in a new way (Brawl's
 *    pacing and stage-file hooks) adds a module to the kit by PR to the open repo. Most games need none.
 * Profile modules that port GPL code (Brawl's, from Orca and Brawl Online) live in the Dolphin kit, which
 * compiles into GPL forks; libomc and this driver stay MIT/Apache.
 *
 * Additive: until a match starts (plan.active == 0) the driver calls no callback but picks and note,
 * and drives nothing, so a build that never plays OMC runs exactly as it did before.
 *
 * ABI: every struct a build hands in starts with its size (set it to sizeof). Fields are only ever added
 * at the end, so a newer libomc works with a game built against an older driver.h, and the driver may
 * ship as a shared library (omc.dll, libomc.so, libomc.dylib) updated apart from the game.
 *
 * Driver calls are serialized by the host. Evidence has its own worker. Call omc_drv_poll as
 * often as you like (a network thread may), and the frame calls from the game's thread; the driver locks
 * nothing, so either call them from one thread or hold one lock around every omc_drv_* call.
 *
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_DRIVER_H
#define OMC_DRIVER_H
#include <stddef.h>
#include <stdint.h>

#include "omc/archive.h"
#include "omc/record.h"
#include "omc/session.h"
#include "omc/udp.h" /* omc_link */
#ifdef __cplusplus
extern "C" {
#endif

typedef struct omc_drv omc_drv;

/* ---- what the build gives the driver ---- */
typedef struct {
  uint32_t size; /* sizeof(omc_drv_host) */
  void* ctx;
  /* The profile's setup and state, as bytes it defines:
   *  picks: this player's final choice into out, its length; 0 while still choosing. Independent of
   *    their pick. Both players see the other's commitment (note "their-pick").
   *  setup: host only, both picks known: the match's setup record into out, its length. NULL: the host's
   *    picks are the setup.
   *  load: set the game up from the setup record and hold it before its first frame. 0 = ok. Called
   *    at the setup, and again at the barrier unless `start` is given.
   *  hash: the state as it is now, as 64 bits both builds compute the same way.
   *  over: after `frame` ran: 1 = the match ended on it, with the winner in out (final_frame and
   *    final_l1 are filled by the driver).
   * A kit's profile module fills these; a build may replace any one (a build whose picks come from its
   * own lock-in, not memory, gives picks). */
  size_t (*picks)(void* ctx, uint8_t* out, size_t cap);
  size_t (*setup)(void* ctx, const uint8_t* mine, size_t mine_len, const uint8_t* theirs, size_t theirs_len,
                  uint8_t* out, size_t cap);
  int (*load)(void* ctx, const uint8_t* setup, size_t len);
  uint64_t (*hash)(void* ctx);
  int (*over)(void* ctx, uint32_t frame, omc_result* out);
  /* A build that can run one frame on demand (a native game) gives run, and save/restore when it rolls
   * back by keeping whole states: omc_drv_frame then runs every frame itself, in order, and the plan it
   * returns is empty. A build whose engine runs frames on its own schedule (an emulator, a fork with its
   * own rollback) leaves them NULL and follows the plan: load, then run[] with run[].save. A build with no
   * rollback sets max_prediction 0 and never sees a load. */
  void (*run)(void* ctx, uint32_t frame, const uint8_t* inputs, int rolling_back);
  void (*save)(void* ctx, uint32_t frame);
  void (*restore)(void* ctx, uint32_t frame);
  /* Optional: show the player something (the other player's pick, "waiting for the other player",
   * why a match ended). `what` is a short code, `text` a line fit to show as is. A kit's module also
   * draw the other pick in the game's own select screen; this is for anything around it. */
  void (*note)(void* ctx, const char* what, const char* text);
  /* Evidence root. NULL or empty uses $OMC_DATA_DIR, then per-user storage. */
  const char* data_dir;
  /* Added fields go after this line, never before (see ABI above). */
  /* Optional: at the barrier, after the profile wrote the match's start values, the build writes its own
   * (values only a loaded match has). 0 = ok. Generic profiles without it get load again. */
  int (*start)(void* ctx, const uint8_t* setup, size_t len);
  /* Optional upload hook. Called after the local receipt attempt, even on failure.
   * Runs on a worker (inline if worker allocation fails). Must be thread-safe,
   * copy bytes before returning, and never call the driver. free drains callbacks.
   * Path and error notes arrive separately on poll, frame or free. */
  void (*receipt)(void* ctx, const uint8_t* bytes, size_t len);
  /* Optional: the game's own start, for a game whose start values exist only once its match has loaded
   * (an emulated game at its first frame). After load the driver asks every omc_drv_frame: 0 = not
   * there yet; 1 = there, and on the host `out` holds the barrier record (the setup with those values,
   * *len bytes, values its own game already holds; 0 keeps the setup; config.check must allow it). The guest then gets the host's record through start (else load).
   * Without it the match starts from the setup at once. */
  int (*barrier)(void* ctx, uint8_t* out, size_t cap, size_t* len);
  /* Optional: proof rows (OMR.md PROF), asked only while OMC_PROOF=1. After each frame runs, the frame's
   * wider values (whatever the build can read: positions, damage, fighter memory) into out, the same
   * length every frame, at most cap bytes; 0 = none for this frame. The driver writes them as columns
   * "proof+<offset>" of up to 4096 bytes, so two builds' records name the first part that differs. A
   * frame run again after a rollback writes its row again. NULL: no proof rows. */
  size_t (*proof)(void* ctx, uint32_t frame, uint8_t* out, size_t cap);
  /* Optional monotonic clock for frame costs, including plans run outside the driver. Default: omc_now_us. */
  uint64_t (*frame_clock_us)(void* ctx);
  /* Optional continuous clock for paced updates and packets. Unlike frame_clock_us this
   * advances between frames and is independent of the replay budget. Default: omc_now_us. */
  uint64_t (*session_clock_us)(void* ctx);
  /* Optional. Snapshot the current verified mode policy when opening a public session.
   * Keep this pointer and callback context alive until free drains the evidence worker. */
  const omc_archive* archive;
} omc_drv_host;

/* note() codes: "meeting", "connected", "their-pick", "loading", "playing", "slow", "over", "record",
 * "receipt", "journal", "evidence-error". New codes may come. Show `text` for one you don't know, or ignore it. */

typedef struct {
  uint32_t size;        /* sizeof(omc_drv_config) */
  const char* profile;  /* the profile's name, "brawl-pplus@0"; the callbacks implement it */
  const char* mode;     /* the game's mode; it wins over OMC_MODE. NULL: the launcher's OMC_MODE (its queue
                           name), else "1v1" when neither sets one */
  const char* build;    /* shown and logged, never compared */
  const char* game_dir; /* the game's files, for the gameplay fingerprint; NULL: none offered */
  /* Your engine's rollback depth: 0 = this build has none, so the match runs delay-based (no frame is
   * ever run twice). 1 to 32 = the plan may ask to load and run again. */
  uint8_t max_prediction;
  /* Input delay in frames. 0 = from the round trip: 1 until it is measured, then DelayForOneWay(rtt / 2),
   * ceil(one way / frame_us + 0.25), 1 to 6 (it only grows once the match plays), until
   * omc_drv_set_delay gives the player's setting */
  uint8_t delay;
  /* The profile's (a kit's module sets them): */
  uint16_t pad_bytes;   /* bytes per port per frame */
  uint32_t first_frame; /* the game's number for the match's first frame */
  uint32_t frame_us;    /* 16683 for 59.94 Hz */
  uint32_t hash_every;  /* frames between checkpoints, 0 = 30 */
  void (*clean)(uint8_t* pad); /* see omc_config.clean; NULL takes any bytes */
  /* The mode's rules on the setup (see omc_config.check). NULL accepts anything. */
  int (*check)(const char* mode, const void* record, size_t len, const void* setup, size_t setup_len,
               uint8_t ports);
  /* Added fields go after this line, never before (see ABI above). */
  const uint8_t* fingerprint; /* 32 bytes the build computed itself (files inside a disc image); wins over
                                 game_dir and $OMC_FINGERPRINT */
  /* Players on this computer (0 = 1). They take the lowest free ports on their side; the launcher's
   * ticket (OMC_SEATS) overrides it. omc_drv_frame takes one pad for each. */
  uint8_t local_players;
  /* Where the profile's picks say their own seat count: that byte's offset + 1 (brawl-pplus@0: n_ports, byte 2,
   * so 3). Picks then travel bare, exactly as the profile defines them (WIRE.md PROPOSAL, SELECT.md), and a
   * build on the session API reads them as its own. 0: picks travel as [seats u8][the game's picks]. */
  uint8_t picks_seats_at;
  /* A comma list of modes offered, in order, in a match that did not come from a queue: no ticket (a join
   * code, omc_drv_host_code and omc_drv_join_code), or a ticket whose OMC_MODE is "friend", "room", "invite"
   * (the YouGame library's find modes for a friend's room, a page room and an invite) or "private" (the
   * site's queue name for a room code): "1v1-friends,1v1". The session plays the host's first mode both sides offer
   * (omc_drv_get_status().peer.mode, and note "connected"), so an older build that offers only "1v1" plays
   * "1v1". NULL: such a match offers `mode` as a ticket's would. `mode` and OMC_MODE may be lists too. */
  const char* code_modes;
  /* Optional: a short name for a field number `check` returned (brawl-pplus@0: omc_bpp0_refusal), for the
   * over text "refused:setup (mode <m> refuses its <name>)". NULL: "refuses it". */
  const char* (*refusal)(int field);
  const char* engine_release; /* as in omc_config, independent of build and the gameplay fingerprint */
  const char* fingerprint_rules; /* for game_dir (omc/fingerprint.h), NULL hashes all files */
  uint32_t pacing; /* 1: consume omc_drv_take_pacing_us. 0: legacy whole-frame sync waits. */
  const char* input_schema; /* omc_config.input_schema, paired with pad_bytes */
  uint32_t migrate_udp; /* 1: follow authenticated address changes on built-in UDP */
  /* Read-only Watch. Borrow this immutable record until omc_drv_free. Ignores network and
   * harness launch variables, refuses incompatible recordings via why, never records or uploads.
   * get_status reports the current frame and checks_equal. After "over" use watch_complete. */
  const omc_record* watch;
  /* Export each completed live match once under <data_dir>/Replays, beside Matches. */
  uint32_t export_replays;
} omc_drv_config; /* zero it before filling it in (= {0}, memset): fields are appended, and unset ones read 0 */

/* NULL when the config is refused; `why` (may be NULL) says what. Reads the launcher's variables
 * (OMC_SECRET, OMC_MACHINE, OMC_TICKET_ID, OMC_RELAY_KEY, OMC_MODE, OMC_FINGERPRINT, OMC_EQUIV, OMC_PLAYER_NAME,
 * OMC_IDENTITY, OMC_VOUCHER, OMC_JOIN_CODE): a game the launcher started is in its match without another call.
 * OMC_REPLAY (with OMC_OUT, OMC_PROOF) starts a replay instead: see omc_drv_replay. */
omc_drv* omc_drv_new(const omc_drv_config*, const omc_drv_host*, const char** why);
/* Read these before queueing. The driver owns both strings and uses the same keys in HELLO.
 * The fingerprint is 64 lower-case hex digits, or "" if the game supplied no gameplay key.
 * An empty release means unknown. */
const char* omc_drv_fingerprint(const omc_drv*);
const char* omc_drv_engine_release(const omc_drv*);
void omc_drv_free(omc_drv*); /* leaves a match that is still on ("quit") and saves what it has */

/* An in-process launcher (the YouGame plugin, a player pressing Find inside a running game) hands over
 * a matched ticket: the same variables omc-client puts in the environment (OMC_SECRET, OMC_MACHINE,
 * OMC_PEERS, OMC_RELAY, OMC_TICKET_ID, OMC_RELAY_KEY, OMC_MODE, OMC_FINGERPRINT, OMC_EQUIV, OMC_SEATS, ...) as
 * "NAME=value\n" lines (a value up to 2048 characters; OMC_IDENTITY plus an optional OMC_VOUCHER, the
 * hex of the site's voucher for that player key). The driver keeps them to itself: the process environment
 * is never changed. A ticket with an OMC_ line it can't keep is refused whole.
 * 0 = the match is on. Evidence completion is asynchronous. */
int omc_drv_ticket(omc_drv*, const void* bytes, size_t len);

/* A connection the launcher owns (a YouGame direct link or relay), for the next match: call before
 * omc_drv_ticket or omc_drv_join_code. The driver opens no socket, sends and reads through it, and calls
 * link->done once when the match no longer uses it (also when it never starts, and from omc_drv_free).
 * The link lives until done. */
int omc_drv_link(omc_drv*, const omc_link*);
/* The supplied monotonic clock covers link arrivals, session updates and
 * timeouts even without pacing. Its context lives until link.done. */
int omc_drv_link_clock(omc_drv*, const omc_link*, omc_clock clock);

/* ---- starting a match by hand (a menu item); the launcher's start needs none of these ---- */
int omc_drv_host_code(omc_drv*, char code[64]); /* a join code for a friend (OMC_CODE bytes); 0 = ok */
int omc_drv_join_code(omc_drv*, const char* code);
/* Play a record back (HARNESS.md `replay`): no network, every port's input from the record. The driver
 * loads the record's setup through load, waits for barrier as a guest would, applies the recorded start
 * through start (else load), and hands out the recorded frames one per omc_drv_frame, never waiting
 * (state "loading", then "playing"). After each frame (omc_drv_after, or run) it takes the checkpoints the
 * record has, plus every hash_every; it ends on the record's last frame (state "over", note "record" with
 * the path) and writes what it played to $OMC_OUT, else <data_dir>/Replays/: this build's config
 * fingerprint, its own setup when barrier wrote one, the start L1, the inputs, the checkpoints, and proof
 * rows when OMC_PROOF=1. `port` is ignored: the record plays every port. 0 = started; 1 = no record of
 * this pad size, or a match is on. omc_drv_leave saves what was played so far. */
int omc_drv_replay(omc_drv*, const char* omr_path, int port);
/* 1 only after a Watch reached its last frame with all checks equal. */
int omc_drv_watch_complete(const omc_drv*);
/* The recording being played back, by omc_drv_replay or Watch. NULL in a live match. */
const omc_record* omc_drv_recording(const omc_drv*);
void omc_drv_leave(omc_drv*);

/* Network: read packets and service in-play retries and keepalives without advancing the game.
 * omc_drv_frame polls too. Call this between frames when the game can stop (e.g. during loading). */
void omc_drv_poll(omc_drv*);

/* ---- every frame, menus and loading screens included ---- */
/* Before the game reads its controllers. `pads`: this computer's controllers for the frame, one per
 * local player (local_players, or the ticket's OMC_SEATS), in port order, pad_bytes each, in the
 * profile's pad format; NULL when the build has none yet.
 * Returns what to run, never NULL. */
typedef struct {
  uint32_t frame;
  const uint8_t* inputs; /* every playing port, ports ascending, pad_bytes each */
  int rolling_back;      /* no sound, no picture needed */
  int save;              /* keep the state before this frame runs */
} omc_drv_run;

typedef struct {
  int active;      /* 0: no OMC match. Run the frame as the build always does, and ignore the rest */
  int32_t load;    /* >= 0: first go back to the state saved before this frame */
  int n;           /* frames to run now, in order. 0 = run nothing this time (waiting on the other side) */
  const omc_drv_run* run;
} omc_drv_plan;
const omc_drv_plan* omc_drv_frame(omc_drv*, const void* pads);

/* After each frame the plan ran (rolling back or not), for a build that follows the plan: the driver
 * takes the checkpoint hash and asks `over`. Builds with `run` never call it. */
void omc_drv_after(omc_drv*, uint32_t frame);

/* With config.pacing, OMC alone corrects drift. Disable other catch-up, TimeTrim and
 * adaptive speed controls. After the last omc_drv_after (or omc_drv_frame with host.run),
 * add this once to the normal frame interval in us. Positive holds, negative shortens
 * throttle sleep. Zero for normal speed, waits, replay-only plans and repeated reads. */
int32_t omc_drv_take_pacing_us(omc_drv*);

/* ---- what is going on ---- */
/* The original omc_stats fields. Status has no size argument, so growing this would move peer and
 * overrun older games' buffers. omc_drv_get_stats gives the full stats, including replay costs. */
typedef struct {
  uint32_t rtt_us;
  float frames_ahead;
  uint32_t frame, confirmed;
  uint32_t rollbacks, longest_rollback, waits;
  uint32_t checks_equal, wrong_frames;
} omc_drv_stats;

typedef struct {
  const char* state;  /* "idle", "meeting", "choosing", "loading", "playing", "over" */
  /* When over: the text that ended it, as note("over") gave it. "Match over" (a result both agreed), "This
   * match doesn't count: ..." (a desync), "You left the match", "left:<why>" (the other side left, or a
   * limit ran out: quit, timeout, lobby, load, load-here, start, picks, refused, ...), "refused:<why>" (the other side
   * refused the match: contract, profile, mode, fingerprint, OMC_ENGINE_MISMATCH or OMC_INPUT_MISMATCH; or "refused:setup (<reason>)" on a host whose
   * setup was refused for 3 s), "This match can't be loaded", "The match's start was refused". A replay:
   * "The record ended", "You left the replay". Show it as is. */
  const char* over;
  int host;
  uint8_t ports;      /* played here */
  omc_drv_stats stats;
  omc_peer_info peer;
} omc_drv_status;
void omc_drv_get_status(const omc_drv*, omc_drv_status*);
/* Same size check as omc_get_stats. Between sessions only struct_size is nonzero. */
int omc_drv_get_stats(const omc_drv*, omc_stats*);
int omc_drv_set_delay(omc_drv*, uint8_t frames); /* 0 to 15, the player's: the round trip moves it no more */
omc_session* omc_drv_session(omc_drv*); /* for anything the driver doesn't cover; NULL between matches */
/* The modes this side offers (offered, for the last match), a comma list in order; never NULL. The one the
 * match plays is omc_drv_get_status().peer.mode once connected. */
const char* omc_drv_modes(const omc_drv*);
/* Let go of the link after a match (skip the linger) or before a match uses it (a refused ticket keeps it for
 * the next match): its done runs now, and the driver holds no link. 0 = none held any more; 1 = a match is
 * using it (its end calls done). */
int omc_drv_unlink(omc_drv*);
/* Opt in once before the first frame. Check the negotiated screen after "connected".
 * In either mode return the local final pick from picks() without waiting for theirs. */
int omc_drv_offer_shared_picks(omc_drv*);
int omc_drv_shared_picks(const omc_drv*);
/* While choosing (SELECT.md): this player's pick as it changes, in the profile's picks format, for the other
 * side to show. Call it whenever it changes; the same pick again sends nothing. Never binding: `picks` (the
 * callback) is the pick this side commits to. 0 = sent or kept; 1 = not choosing now (no match connected, or
 * its setup came) or too long. Optional. */
int omc_drv_select(omc_drv*, const void* picks, size_t len);
/* While choosing: the other player's newest pick in the profile's picks format (their SELECT as they choose,
 * then the PROPOSAL they commit to) into out; its length, 0 = none yet or
 * it doesn't fit cap. *final (may be NULL) = 1 once it is the committed pick. Show it; never start, refuse
 * or score anything on it: the host's setup decides. Note "their-pick" says it changed. */
size_t omc_drv_their_pick(const omc_drv*, uint8_t* out, size_t cap, int* final);

#ifdef __cplusplus
}
#endif
#endif
