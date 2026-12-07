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
int omc_bpp0_add_value(omc_bpp0_value* list, uint32_t* n, const char* name, uint32_t value);

/* The rules of mode "1v1", the only one so far: two players, 4 stocks, 8 minutes, no items, no hazards, no
 * handicap, P+'s own Code Menu. omc_bpp0_rules writes them into a setup and leaves the picks alone.
 * omc_bpp0_check goes into omc_config.check, on both sides: 0 = fair, else the number of the setup field
 * that isn't (-1: unreadable, or a mode this version doesn't know). After the match is loaded the host may
 * only have added start values, held buttons and init_block +5. The characters, costumes, controls and stage are the players' picks, so
 * compare those with what your player agreed to. */
#define OMC_BPP0_1V1 "1v1" /* for omc_offer_mode */
void omc_bpp0_rules(omc_bpp0_setup*);
int omc_bpp0_check(const char* mode, const void* record, size_t len, const void* setup, size_t setup_len,
                   uint8_t ports);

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
void omc_bpp0_l1_encode(const omc_bpp0_l1*, uint8_t out[OMC_BPP0_L1_BYTES]);
uint64_t omc_bpp0_l1_hash(const omc_bpp0_l1*);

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
