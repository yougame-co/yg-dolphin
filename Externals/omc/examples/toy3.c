/* The toy game (toy.h) on the match driver: what a native game with its own rollback writes to play OMC
 * matches. Compare toy.c's join(), which drives omc_session itself.
 *   toy3 host [seed] [frames]   prints a join code, plays as port 0
 *   toy3 join <code>            plays as port 1
 * The launcher's environment (omc-client, the YouGame app) starts a matched game with no arguments.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include <stdio.h>
#include <stdlib.h>

#include "omc/driver.h"
#include "omc/udp.h" /* omc_now_us */
#include "toy.h"

static toy game, saved[64];
static uint8_t my_setup[8];
static uint32_t bot;

static size_t picks(void* ctx, uint8_t* out, size_t cap) {
  (void)ctx, (void)cap;
  memcpy(out, my_setup, 8); /* the toy has no select screen: the host's seed and length are its pick */
  return 8;
}
static int load(void* ctx, const uint8_t* setup, size_t len) {
  (void)ctx;
  if (len != 8) return 1;
  toy_start(&game, setup);
  return 0;
}
static uint64_t hash(void* ctx) { return (void)ctx, toy_l1(&game); }
static int over(void* ctx, uint32_t frame, omc_result* r) {
  (void)ctx;
  if (frame + 1 < game.end) return 0;
  r->n_ports = 2, r->ports[0].port = 0, r->ports[1].port = 1;
  r->ports[0].placement = game.hp[0] < game.hp[1] ? 2 : 1, r->ports[1].placement = game.hp[0] < game.hp[1] ? 1 : 2;
  return 1;
}
static void run(void* ctx, uint32_t frame, const uint8_t* in, int rb) { (void)ctx, (void)frame, (void)rb, toy_run(&game, in); }
static void save(void* ctx, uint32_t frame) { (void)ctx, saved[frame % 64] = game; }
static void restore(void* ctx, uint32_t frame) { (void)ctx, game = saved[frame % 64]; }
static void note(void* ctx, const char* what, const char* text) { (void)ctx, printf("%s: %s\n", what, text); }

int main(int argc, char** argv) {
  omc_drv_config c = {0};
  omc_drv_host h = {0};
  omc_drv_status st;
  char code[64];
  uint64_t next = omc_now_us();
  uint32_t seed = argc > 2 ? (uint32_t)atoi(argv[2]) : 1, frames = argc > 3 ? (uint32_t)atoi(argv[3]) : 1800, i;
  omc_drv* d;
  c.size = sizeof c, h.size = sizeof h, c.profile = TOY_PROFILE;
  c.input_schema = TOY_INPUT_SCHEMA, c.build = "toy3", c.pad_bytes = TOY_BYTES, c.first_frame = TOY_FIRST;
  c.hash_every = TOY_EVERY, c.max_prediction = 10, c.check = toy_check, c.pacing = 1;
  h.picks = picks, h.load = load, h.hash = hash, h.over = over, h.run = run, h.save = save, h.restore = restore, h.note = note;
  for (i = 0; i < 4; i++) my_setup[i] = (uint8_t)(seed >> (24 - i * 8)), my_setup[4 + i] = (uint8_t)(frames >> (24 - i * 8));
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (!(d = omc_drv_new(&c, &h, NULL))) return 2;
  if (argc > 1 && !strcmp(argv[1], "host") && !omc_drv_host_code(d, code)) printf("code: %s\n", code), fflush(stdout);
  if (argc > 2 && !strcmp(argv[1], "join") && omc_drv_join_code(d, argv[2])) return 2;
  bot = argc > 1 && !strcmp(argv[1], "host") ? 1 : 2;
  for (;;) { /* the game's loop: one frame every 16.7 ms */
    uint8_t pad[TOY_BYTES] = {0};
    while (omc_now_us() < next) omc_drv_poll(d);
    toy_bot(&bot, pad);
    if (!omc_drv_frame(d, pad)->active) break; /* runs this frame, and any it rolls back, through run() */
    next += 16683 + omc_drv_take_pacing_us(d);
  }
  omc_drv_get_status(d, &st);
  i = st.over && !strcmp(st.over, "Match over");
  omc_drv_free(d);
  return i ? 0 : 1;
}
