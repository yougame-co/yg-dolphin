/* A toy game that speaks the contract, and the adapter the conformance kit runs it through. Read it
 * to see a whole integration in one file; a real build does the same with its own game.
 *   toy make <out.omr> [seed] [frames]          a match between two bots, as a record
 *   toy replay <in.omr> <out.omr> ...           tests C2 and C3
 *   toy join <code> <in.omr> <port> <out.omr>   test C4
 *   toy fp <folder> <out.txt>                   test C8
 * TOY_BUG=1 makes it wrong on purpose, TOY_CARELESS=1 makes it accept any match, to see the kit catch it.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#endif
#include "toy.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "omc/brawl_pplus0.h"
#include "omc/fingerprint.h"
#include "omc/udp.h"

static int bug;

static void run_frame(toy* t, const uint8_t* in) {
  toy_run(t, in);
  if (bug && t->frame == TOY_FIRST + 200) t->hp[1]++;
}

static void head(omc_record* r) {
  omc_record_set(r, "contract", "omc-0"), omc_record_set(r, "profile", TOY_PROFILE);
  omc_record_set(r, "mode", "1v1"), omc_record_set(r, "build", "toy");
  omc_record_set(r, "fingerprint",
                 "0000000000000000000000000000000000000000000000000000000000000000");
}

static int make(const char* path, uint32_t seed, uint32_t frames) {
  static const uint8_t ports[2] = {0, 1};
  uint8_t setup[8], in[8] = {0};
  uint32_t bots[2], f;
  toy t;
  omc_record* r = omc_record_new();
  for (f = 0; f < 4; f++)
    setup[f] = (uint8_t)(seed >> (24 - f * 8)), setup[4 + f] = (uint8_t)(frames >> (24 - f * 8));
  toy_start(&t, setup);
  bots[0] = seed * 3 + 1, bots[1] = seed * 5 + 2;
  head(r);
  omc_record_set_setup(r, setup, 8);
  omc_record_set_start_l1(r, toy_l1(&t));
  omc_record_input_format(r, TOY_FIRST, ports, 2, TOY_BYTES);
  for (f = TOY_FIRST; f < t.end; f++) {
    toy_bot(&bots[0], in), toy_bot(&bots[1], in + 4);
    omc_record_add_input(r, f, in);
    run_frame(&t, in);
    if (f % TOY_EVERY == 0) omc_record_add_hash(r, f, toy_l1(&t));
  }
  f = (uint32_t)omc_record_save_file(r, path);
  omc_record_free(r);
  return (int)f;
}

static int replay(const char* in, const char* out) {
  static const omc_proof_column cols[] = {{"hp", 8}, {"pos", 16}};
  omc_record *a = omc_record_load_file(in), *b = omc_record_new();
  const uint8_t *setup, *i;
  size_t len;
  uint32_t f;
  int bad, proof = getenv("OMC_PROOF") != NULL;
  toy t;
  if (!a || !(setup = omc_record_setup(a, &len)) || len != 8) return 1;
  toy_start(&t, setup);
  head(b);
  omc_record_set_start_l1(b, toy_l1(&t));
  if (proof) omc_record_proof_format(b, TOY_FIRST, cols, 2);
  for (f = TOY_FIRST; (i = omc_record_input(a, f)); f++) {
    run_frame(&t, i);
    if (f % TOY_EVERY == 0) omc_record_add_hash(b, f, toy_l1(&t));
    if (proof) {
      uint8_t row[24];
      memcpy(row, t.hp, 8), memcpy(row + 8, t.x, 8), memcpy(row + 16, t.y, 8);
      omc_record_add_proof(b, f, row);
    }
  }
  bad = omc_record_save_file(b, out);
  omc_record_free(a), omc_record_free(b);
  return bad;
}

static int join(const char* code, const char* in, int port, const char* out) {
  static const uint8_t fp[32];
  static toy saved[64];
  omc_udp* udp = omc_udp_join(code);
  omc_record* golden = omc_record_load_file(in);
  omc_config c = {sizeof c};
  omc_session* s;
  omc_key player;
  omc_identity me;
  uint64_t next = omc_now_us(), l1 = 0;
  uint32_t last = 0;
  int done = 0, n;
  toy t = {0};
  if (!udp || !golden) return 1;
  omc_record_hash_at(golden, omc_record_hash_count(golden) - 1, &last, &l1);
  c.secret = omc_udp_secret(udp), c.secret_len = OMC_SECRET, c.profile = TOY_PROFILE;
  c.input_schema = TOY_INPUT_SCHEMA;
  c.build = "toy", c.input_bytes = TOY_BYTES, c.first_frame = TOY_FIRST, c.hash_every = TOY_EVERY;
  c.frame_us = 16683, c.max_prediction = 10, c.send = omc_udp_send, c.ctx = udp;
  c.check = getenv("TOY_CARELESS") ? NULL : toy_check;
  /* For a signed result. A real game keeps its player's key: this one is gone after the match. */
  c.unix_time = (uint64_t)time(NULL);
  if (omc_key_new(&player) || omc_identity_new(&me, NULL) ||
      omc_seat_sign(&me.seats[0], &player, TOY_PROFILE, me.session.id, 0, c.unix_time + 3600))
    return 1;
  me.n_seats = 1, c.me = &me;
  s = omc_session_new(&c);
  omc_offer_mode(s, "1v1", fp);
  while (!done) {
    const omc_event* e;
    const uint8_t* row;
    omc_stats st = {sizeof st};
    uint64_t now = omc_now_us();
    omc_udp_poll(udp, s, next > now ? (uint32_t)(next - now) : 0);
    if (omc_now_us() + 500 < next) continue;
    next += 16683;
    omc_get_stats(s, &st); /* play the recorded hand */
    row = omc_record_input(golden, st.frame);
    if (row) omc_add_input(s, port, row + port * TOY_BYTES);
    for (e = omc_update(s, omc_now_us(), &n); n--; e++) switch (e->type) {
        case OMC_BARRIER: toy_start(&t, e->data), omc_ready(s, toy_l1(&t)); break;
        case OMC_SAVE: saved[e->frame % 64] = t; break;
        case OMC_LOAD: t = saved[e->frame % 64]; break;
        case OMC_ADVANCE:
          run_frame(&t, e->inputs);
          if (e->frame % TOY_EVERY == 0) omc_add_hash(s, e->frame, toy_l1(&t));
          if (e->frame == last) {
            omc_result r = {0};
            r.final_frame = last, r.final_l1 = toy_l1(&t);
            omc_finish(s, &r);
          }
          break;
        case OMC_RESULT:
        case OMC_DESYNC:
        case OMC_LEFT:
        case OMC_REJECTED: done = e->type; break;
        default: break;
      }
  }
  for (n = 0; n < 60; n++) { /* let the last messages out before closing */
    int ignored;
    omc_udp_poll(udp, s, 16000);
    omc_update(s, omc_now_us(), &ignored);
  }
  if (omc_session_record(s)) omc_record_save_file(omc_session_record(s), out);
  omc_session_free(s), omc_udp_free(udp), omc_record_free(golden);
  return done != OMC_RESULT;
}

/* Borrows the rules of a real game: it has no files of its own. */
static int fingerprint(const char* folder, const char* out) {
  uint8_t h[32];
  int i;
  FILE* f;
  if (omc_fp_folder(TOY_PROFILE, omc_bpp0_fp_rules, folder, NULL, NULL, h) || !(f = fopen(out, "wb"))) return 1;
  for (i = 0; i < 32; i++) fprintf(f, "%02x", h[i]);
  return fclose(f) != 0;
}

int main(int argc, char** argv) {
  int i, bad = 0;
  bug = getenv("TOY_BUG") != NULL;
  if (argc >= 3 && !strcmp(argv[1], "make"))
    return make(argv[2], argc > 3 ? (uint32_t)atoi(argv[3]) : 1,
                argc > 4 ? (uint32_t)atoi(argv[4]) : 1800);
  if (argc >= 4 && !strcmp(argv[1], "replay")) {
    for (i = 2; i + 1 < argc; i += 2) bad |= replay(argv[i], argv[i + 1]);
    return bad;
  }
  if (argc == 6 && !strcmp(argv[1], "join")) return join(argv[2], argv[3], atoi(argv[4]), argv[5]);
  if (argc == 4 && !strcmp(argv[1], "fp")) return fingerprint(argv[2], argv[3]);
  return 77;
}
