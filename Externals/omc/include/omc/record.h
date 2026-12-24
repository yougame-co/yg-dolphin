/* The match record (.omr): setup + inputs + checkpoints + result.
 * Byte layout: docs/OMR.md. Needs no session and no network.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_RECORD_H
#define OMC_RECORD_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define OMC_MAX_PORTS 8

typedef struct omc_record omc_record;

typedef struct {
  uint8_t port, placement, stocks;
  uint32_t damage_bits; /* raw IEEE-754 bits */
} omc_port_result;

typedef struct {
  uint32_t final_frame;
  uint64_t final_l1;
  uint64_t input_hash; /* omc_record_input_hash() up to final_frame */
  uint8_t n_ports;
  omc_port_result ports[OMC_MAX_PORTS];
} omc_result;

typedef struct {
  const char* name; /* at most 255 bytes */
  uint16_t bytes;
} omc_proof_column;

/* Every function that returns int: 0 = ok, anything else = refused (bad argument or no memory). */

omc_record* omc_record_new(void);
void omc_record_free(omc_record*);

/* HEAD: text keys and values, no newline in either. Use at least: contract, profile, mode,
 * fingerprint (hex), build. Setting a key again replaces it. */
int omc_record_set(omc_record*, const char* key, const char* value);
const char* omc_record_get(const omc_record*, const char* key); /* NULL when absent; good until the next set */

/* SETP: the profile's canonical setup record, as is. */
int omc_record_set_setup(omc_record*, const void* setup, size_t len);
const uint8_t* omc_record_setup(const omc_record*, size_t* len);

/* The L1 of the state before the first frame (conformance test C2). */
void omc_record_set_start_l1(omc_record*, uint64_t l1);
int omc_record_start_l1(const omc_record*, uint64_t* l1); /* 0 when present */

/* INPT: every port's input for every frame. `ports` are the game's port numbers, ascending.
 * Call format once, then add frames in order. Adding a frame already there replaces it and drops
 * everything after it, so a build may write predicted frames and correct them after a rollback. */
int omc_record_input_format(omc_record*, uint32_t first_frame, const uint8_t* ports, int n_ports,
                            uint16_t bytes_per_port);
int omc_record_add_input(omc_record*, uint32_t frame, const void* all_ports);
const uint8_t* omc_record_input(const omc_record*, uint32_t frame); /* all ports, or NULL */
int omc_record_inputs(const omc_record*, uint32_t* first_frame, uint32_t* n_frames, uint8_t* ports,
                      int* n_ports, uint16_t* bytes_per_port);
/* XXH3-64 over every input from the first frame to last_frame, frame by frame, ports ascending. */
uint64_t omc_record_input_hash(const omc_record*, uint32_t last_frame);

/* HASH: L1 checkpoints, ascending. Same replace rule as inputs. */
int omc_record_add_hash(omc_record*, uint32_t frame, uint64_t l1);
uint32_t omc_record_hash_count(const omc_record*);
int omc_record_hash_at(const omc_record*, uint32_t index, uint32_t* frame, uint64_t* l1);

/* PROF (optional): a wider set of named values for every frame, to find the first thing that
 * differs between two builds. Same replace rule as inputs. */
int omc_record_proof_format(omc_record*, uint32_t first_frame, const omc_proof_column* columns,
                            int n_columns);
int omc_record_add_proof(omc_record*, uint32_t frame, const void* row);
const uint8_t* omc_record_proof(const omc_record*, uint32_t frame);
int omc_record_proof_info(const omc_record*, uint32_t* first_frame, uint32_t* n_frames,
                          int* n_columns, uint32_t* row_bytes);
int omc_record_proof_column(const omc_record*, int index, omc_proof_column* out, uint32_t* offset);

/* RSLT */
int omc_record_set_result(omc_record*, const omc_result*);
int omc_record_result(const omc_record*, omc_result* out);

/* Save and load. omc_record_save allocates *out; free it with omc_free. */
int omc_record_save(const omc_record*, uint8_t** out, size_t* len);
omc_record* omc_record_load(const void* data, size_t len);
/* Atomic create. An existing path is left intact and returns nonzero. */
int omc_record_save_file(const omc_record*, const char* path);
omc_record* omc_record_load_file(const char* path);
void omc_free(void*);

/* Compares what two records have in common: start L1, checkpoints, proof rows. */
typedef struct {
  uint32_t compared_hashes, compared_proof_frames;
  int start_l1;              /* 0 equal, 1 different, -1 not in both */
  int hash_mismatch;         /* 1 when a checkpoint differs */
  uint32_t first_bad_hash;   /* its frame */
  int proof_mismatch;        /* 1 when a proof value differs */
  uint32_t first_bad_proof;  /* its frame */
  char first_bad_column[256];
} omc_compare;
/* 0 = at least one thing compared and all of it equal. */
int omc_record_compare(const omc_record* want, const omc_record* got, omc_compare* out);

#ifdef __cplusplus
}
#endif
#endif
