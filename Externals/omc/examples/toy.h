/* A tiny deterministic game, to test the session and the kit with. Not a fair fight.
 * Input: 4 bytes a port (x, y, buttons, unused). SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef TOY_H
#define TOY_H
#include <stdint.h>
#include <string.h>

#include "omc/hash.h"

#define TOY_PROFILE "toy@0"
#define TOY_INPUT_SCHEMA "toy-pad-v1"
#define TOY_BYTES 4
#define TOY_FIRST 120
#define TOY_EVERY 30

typedef struct {
  uint32_t rng, frame, end;
  int32_t x[2], y[2], hp[2];
} toy;

/* Setup record: seed u32, length u32, big-endian. */
static void toy_start(toy* t, const uint8_t* setup) {
  memset(t, 0, sizeof *t);
  t->rng = (uint32_t)setup[0] << 24 | setup[1] << 16 | setup[2] << 8 | setup[3];
  t->end = TOY_FIRST + ((uint32_t)setup[4] << 24 | setup[5] << 16 | setup[6] << 8 | setup[7]);
  t->frame = TOY_FIRST;
  t->x[1] = 1000, t->hp[0] = t->hp[1] = 1000000;
}

/* The toy's rules, for omc_config.check. Once loaded, a match may change byte 1 of its seed. */
static int toy_check(const char* mode, const void* record, size_t len, const void* setup, size_t setup_len,
                     uint8_t ports) {
  const uint8_t *r = (const uint8_t*)record, *s = (const uint8_t*)setup;
  if (strcmp(mode, "1v1") || len != 8 || ports != 3 || r[4] || r[5] > 15) return 1;
  return s && (setup_len != 8 || r[0] != s[0] || memcmp(r + 2, s + 2, 6));
}

static uint32_t toy_rand(toy* t) { return (t->rng = t->rng * 1103515245u + 12345u) >> 16; }

static void toy_run(toy* t, const uint8_t* in) {
  int p;
  for (p = 0; p < 2; p++, in += TOY_BYTES) {
    t->x[p] += (int8_t)in[0], t->y[p] += (int8_t)in[1];
    if (in[2] & 1) t->hp[!p] -= (int32_t)(toy_rand(t) % 50);
    if (in[2] & 2) t->x[p] ^= (int32_t)(toy_rand(t) & 15);
  }
  t->frame++;
}

static uint64_t toy_l1(const toy* t) {
  uint32_t v[8];
  uint8_t b[32];
  int i;
  v[0] = t->rng, v[1] = t->frame;
  for (i = 0; i < 2; i++)
    v[2 + i] = (uint32_t)t->x[i], v[4 + i] = (uint32_t)t->y[i], v[6 + i] = (uint32_t)t->hp[i];
  for (i = 0; i < 32; i++) b[i] = (uint8_t)(v[i / 4] >> (24 - i % 4 * 8));
  return omc_xxh3(b, 32);
}

/* Runs on every compiler the same way. */
static void toy_bot(uint32_t* rng, uint8_t* in) {
  *rng = *rng * 1664525u + 1013904223u;
  if (*rng >> 29) return; /* keep holding what was held: 1 frame in 8 changes */
  in[0] = (uint8_t)((int)(*rng >> 8 & 7) - 3), in[1] = (uint8_t)((int)(*rng >> 12 & 7) - 3);
  in[2] = (uint8_t)(*rng >> 16 & 3), in[3] = 0;
}
#endif
