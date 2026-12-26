/* Profile brawl-pplus@0: one shared encoder for the setup record and the L1 state hash, so every
 * build produces the same bytes. Addresses are the profile's reference addresses for RSBE01 rev 2
 * with P+ 3.2.1b. SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_BRAWL_PPLUS0_H
#define OMC_BRAWL_PPLUS0_H
#include <stddef.h>
#include <stdint.h>

#include "omc/record.h"
#ifdef __cplusplus
extern "C" {
#endif

#define OMC_BPP0_PROFILE "brawl-pplus@0"
#define OMC_BPP0_INPUT_SCHEMA "brawl-gfpad-v1"
#define OMC_BPP0_PAD_BYTES 64 /* brawl-gfpad-v1: the gfPadStatus the game reads */
#define OMC_BPP0_START_FRAME 120
#define OMC_BPP0_EVERY 30
#define OMC_BPP0_L1_BYTES 69
#define OMC_BPP0_MAX_VALUES 512
#define OMC_BPP0_MAX_SETUP 40000 /* a buffer this big always fits an encoded setup */

/* Copies `len` bytes of guest memory at effective address `addr` to out, in guest (big-endian)
 * order. Return 0, or anything else when the range is not valid memory. */
typedef int (*omc_read_fn)(void* ctx, uint32_t addr, void* out, uint32_t len);

typedef struct {
  char name[64];
  uint32_t value;
} omc_bpp0_value;

typedef struct {
  uint8_t character, state, stocks, costume, team; /* state: 0 human, 1 CPU, 3 none */
} omc_bpp0_port;

typedef struct {
  uint32_t session_seed, match_index, start_frame;
  uint8_t init_block[0x20];
  omc_bpp0_port ports[4];
  uint16_t handicap[4];
  uint8_t pad_layout[4][12];
  uint8_t player_pad[4];
  uint8_t set_rule[0x10];
  uint8_t hazards_off;
  uint8_t item_switch[0x10];
  uint32_t n_code_menu; /* sorted by name in the encoding; the caller's order does not matter */
  omc_bpp0_value code_menu[OMC_BPP0_MAX_VALUES];
  uint8_t countdown_pad[4][OMC_BPP0_PAD_BYTES];
  uint8_t delay[2];
  /* Start values every build writes at the barrier (serial counter, frame counters, start
   * points...), by name, so a record alone can be replayed and a new one changes no layout. */
  uint32_t n_start;
  omc_bpp0_value start[OMC_BPP0_MAX_VALUES];
} omc_bpp0_setup; /* about 70 kB: keep it off small stacks */

/* Setup record <-> bytes. Encode returns the size, 0 when refused or too small a buffer.
 * Decode accepts only the canonical encoding; 0 = ok. */
size_t omc_bpp0_setup_encode(const omc_bpp0_setup*, uint8_t* out, size_t cap);
int omc_bpp0_setup_decode(omc_bpp0_setup*, const uint8_t* in, size_t len);
uint64_t omc_bpp0_setup_hash(const uint8_t* encoded, size_t len); /* XXH3-64 */

/* The *_from_ram and start_to_ram readers below are in the separate omc-bpp0-ram library
 * (src/gpl/, GPL-2.0-or-later: ported from Brawl Online's core). Link it only from a GPL program. */

/* Reads fields 5-13 of the setup from a game sitting at the match's setup. The caller fills
 * session_seed, match_index, countdown_pad, delay and start. 0 = ok. */
int omc_bpp0_setup_from_ram(omc_bpp0_setup*, omc_read_fn read, void* ctx);
/* Field 16: reads the start values at the barrier into s->start, replacing what was there.
 * Any extra value is added with omc_bpp0_add_value. */
int omc_bpp0_start_from_ram(omc_bpp0_setup*, omc_read_fn read, void* ctx);
/* The start normalizer's plain memory writes: random numbers (the match's seeds when none
 * were recorded), serial, frame counters, start points.
 * Start points are refused (return 1) unless they are a permutation of the game's own. Applying
 * the setup before the stage is built, the substage and the task order stay with the build. */
typedef int (*omc_write_fn)(void* ctx, uint32_t addr, const void* data, uint32_t len);
int omc_bpp0_start_to_ram(const omc_bpp0_setup*, omc_read_fn read, omc_write_fn write, void* ctx);

/* Pass the SAME rule to all three calls. Live: omc_start_memory(session) after CONNECTED.
 * Replay: omc_bpp0_start_memory(decoded barrier) before loading. Absent = 0, unknown = -1.
 * The host records the rule in field 16 so archives and live spectators get it too.
 * The original from/to calls select 0. All writers return 0 on success.
 * Seed once at loop start if reached first, then STAGE_RESEED at stage creation.
 * Otherwise call STAGE_START at stage creation. Never reseed the object counter. */
#define OMC_BPP0_START_MEMORY "start_memory"
typedef enum {
  OMC_BPP0_LOOP_START, OMC_BPP0_STAGE_START, OMC_BPP0_STAGE_RESEED
} omc_bpp0_seed_phase;
int omc_bpp0_start_memory(const omc_bpp0_setup*);
int omc_bpp0_seed_to_ram(const omc_bpp0_setup*, int rule, omc_bpp0_seed_phase,
                         omc_read_fn, omc_write_fn, void*);
int omc_bpp0_start_from_ram_ex(omc_bpp0_setup*, int rule, omc_read_fn, void*);
int omc_bpp0_start_to_ram_ex(const omc_bpp0_setup*, int rule, omc_read_fn, omc_write_fn, void*);

int omc_bpp0_add_value(omc_bpp0_value* list, uint32_t* n, const char* name, uint32_t value);

/* The rules of mode "1v1" (the pool's; "1v1-friends" below): two players, 4 stocks, 8 minutes, no items, no hazards, no
 * handicap, P+'s own Code Menu. omc_bpp0_rules writes them into a setup and leaves the picks alone.
 * omc_bpp0_check goes into omc_config.check, on both sides: 0 = fair, else the number of the setup field
 * that isn't (-1: unreadable, or a mode this version doesn't know). After the match is loaded the host may
 * only have added start values, held buttons and init_block +5. The characters, costumes, controls and stage are the players' picks, so
 * compare those with what your player agreed to. Two players on one character in one costume is refused (6):
 * the game itself gives the second another costume, so a host's setup does too. */
#define OMC_BPP0_1V1 "1v1" /* for omc_offer_mode */
void omc_bpp0_rules(omc_bpp0_setup*);
/* Mode "1v1" when both sides offered it (omc_stage_hazards): stage 31 has its hazards on, as between two
 * Brawl Online players. Call it after omc_bpp0_rules, at the setup and again at the barrier. Any other stage
 * keeps them off. omc_bpp0_check takes both values on stage 31, so replays of both kinds stay valid, but
 * builds without this function refuse "on": never call it without the mutual offer. */
void omc_bpp0_stage_hazards(omc_bpp0_setup*);
int omc_bpp0_check(const char* mode, const void* record, size_t len, const void* setup, size_t setup_len,
                   uint8_t ports);

/* Mode "1v1-friends": 1v1 with the host's own Rules menu, for a match by code or a friend's invite (a queue
 * plays "1v1"). Same profile, fingerprint, seats and ditto rule as 1v1. The host's setup carries its rules in
 * fields the setup already has, and omc_bpp0_check takes only these values, else refuses before the start:
 *   stock match: set_rule[0x02] low 3 bits 1 (stock), as 1v1. A time match is refused.
 *   stocks: set_rule[0x04] 1..99, and every playing port's ports[].stocks the same.
 *   time limit: set_rule[0x08] 1..99 minutes, and init_block[0x18..0x1B] = minutes * 3600 frames, big-endian.
 *     No time limit (0) is refused for now.
 *   damage ratio: set_rule[0x06] 5..20 (0.5x..2.0x).
 *   item frequency: set_rule[0x0C] 0..5 (0 none); a kit writes it to the game's record menu.
 *   hazards_off: 0 (on) or 0x20 (off).
 * Everything else (handicap, item switch, Code Menu, the rest of init_block and set_rule) as in 1v1.
 *
 * The host's fill: writes 1v1's rules (omc_bpp0_rules), then takes each value above from the game's own
 * rule block (gmSetRule, 16 bytes), item frequency and hazards_off. NULL when it took everything; else what
 * it left at 1v1's value, for the host's screen: "time match", "no time limit", "stocks", "time limit",
 * "damage ratio", "items", "hazards" (an out-of-range value), or "handicap" (the game's rule block has it on;
 * the match plays without). The first one found; the setup is always playable. Call it at the setup and
 * again at the barrier, with the values the setup took. game_rule must not point into the setup itself. */
#define OMC_BPP0_FRIENDS "1v1-friends"
const char* omc_bpp0_friends_rules(omc_bpp0_setup*, const uint8_t game_rule[0x10], uint8_t item_frequency,
                                   uint8_t hazards_off);
/* A short name for a field number omc_bpp0_check returned ("rules", "hazards", "seats"...), for the host's
 * screen; omc_drv_config.refusal takes it. Never NULL. */
const char* omc_bpp0_refusal(int field);

/* For omc_config.clean: in one pad (gfPadStatus), the controller type, the six floats and an unknown error
 * byte become 0. */
void omc_bpp0_clean(uint8_t pad[OMC_BPP0_PAD_BYTES]);

/* out[0] -> g_mtRand, out[1] -> g_mtRandOther, out[2] -> libc rand. */
void omc_bpp0_match_seeds(uint32_t session_seed, uint32_t match_index, uint32_t out[3]);

typedef struct {
  uint8_t found, instance;
  uint32_t damage, stocks, x, y, status_kind; /* floats as raw bits */
} omc_bpp0_fighter;

typedef struct {
  uint32_t game_frame, rng[3], timer;
  uint8_t game_set;
  omc_bpp0_fighter fighter[2];
} omc_bpp0_l1;

/* A native port fills the struct itself; an emulator build reads it from guest memory, at
 * FRAME_END (0x80017504), on a frame where every input is known. `setup` says which ports play. */
int omc_bpp0_l1_from_ram(omc_bpp0_l1*, const omc_bpp0_setup* setup, omc_read_fn read, void* ctx);
/* All active game ports, including ports absent from the frozen two-fighter L1.
 * Indexed by game port. Returns nonzero on a missing fighter or read error. */
int omc_bpp0_results_from_ram(omc_result*, const omc_bpp0_setup*, omc_read_fn read, void* ctx);
void omc_bpp0_l1_encode(const omc_bpp0_l1*, uint8_t out[OMC_BPP0_L1_BYTES]);
uint64_t omc_bpp0_l1_hash(const omc_bpp0_l1*);

/* Orca OMC1 checkpoints. Preserve the original two-fighter layout and hash
 * for singles. Additional fighters follow in occupied port order. */
typedef struct {
  omc_bpp0_l1 base;
  omc_bpp0_fighter extra[2];
  uint8_t count;
} omc_bpp0_group_l1;
int omc_bpp0_group_from_ram(omc_bpp0_group_l1*, const omc_bpp0_setup*, omc_read_fn, void*);
uint64_t omc_bpp0_group_hash(const omc_bpp0_group_l1*);

/* Project+'s overtime: a game level when the clock runs out gets 10 s more, again each time it is still
 * level, so two seats that never touch each other play for ever. Every build ends that match on the same
 * frame: feed each frame's L1 here, live, in frame order (a rollback feeds again from the frame it loads;
 * it reaches back less than one overtime). 1 = this frame ends the match (OMC_BPP0_OVERTIME_LIMIT
 * overtimes in a row with both fighters' stocks and damage unchanged). Place both players first,
 * whatever their damage. Not for a replay: a record ends where it ends. Zero the struct at each match's start. */
#define OMC_BPP0_OVERTIME_LIMIT 18
typedef struct {
  struct {
    uint32_t frame, run, state[4]; /* run: overtimes in a row with this state, this one included */
  } last[2];                       /* [1] newest */
  uint32_t n;
  struct {
    uint32_t frame, timer, read;
  } clock[16];
} omc_bpp0_overtime;
int omc_bpp0_overtime_step(omc_bpp0_overtime*, const omc_bpp0_l1*, uint32_t frame);
/* Each port's placement in a result whose ports have their stocks and damage: more stocks, then less
 * damage, and level players share a place. drawn (an overtime end): every port first. Every build places
 * with this, so a match's two results agree. */
void omc_bpp0_place(omc_result*, int drawn);
/* Teams share one placement. Compare summed stocks, then summed damage. */
void omc_bpp0_place_teams(omc_result*, const omc_bpp0_setup*, int drawn);

/* Proof mode: the same fields as separate named columns for omc_record_proof_format, one row per
 * frame. Append your own columns after these to look wider. */
#define OMC_BPP0_PROOF_COLUMNS 20
extern const omc_proof_column omc_bpp0_proof_columns[OMC_BPP0_PROOF_COLUMNS];
#define OMC_BPP0_PROOF_BYTES 65 /* the L1 block without its version byte and padding */
void omc_bpp0_proof_row(const omc_bpp0_l1*, uint8_t out[OMC_BPP0_PROOF_BYTES]);

/* Fingerprint rules for omc_fp_* (profile section 6a), paths relative to the card's Project+/ . */
extern const char omc_bpp0_fp_rules[];

#ifdef __cplusplus
}
#endif
#endif
