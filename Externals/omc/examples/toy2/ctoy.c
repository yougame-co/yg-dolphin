/* The C toy (../toy.h, unchanged) in a live match, hosting or joining, so it can play toy2 both ways.
 * `toy join` already joins; this adds hosting and keeps the signed receipt, so both sides of a match can be
 * compared. Same commands and output as toy2.py's host and join:
 *   ctoy host <in.omr> <out.omr> [--udp-port n] [--public a.b.c.d:port] [--code-file f]   plays port 0
 *   ctoy join <code> <in.omr> <port> <out.omr>      code "-": read from the host's output on stdin
 * Each side plays its port's inputs from in.omr, frame for frame, and the match ends on its last
 * checkpoint. Writes out.omr, out.omr.receipt (when signed), and one END line.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../toy.h"
#include "omc/udp.h"

static const char* kind_name(int k) {
  static const char* const names[] = {"none", "complete", "one-sided", "void", "unfinished"};
  return k >= 0 && k <= 4 ? names[k] : "?";
}

static int play(int host, const char* code, const char* in, int port, const char* out, uint16_t udp_port,
                const char* public_address, const char* code_file) {
  static const uint8_t fp[32];
  static toy saved[64];
  char own_code[OMC_CODE];
  omc_udp* udp = host ? omc_udp_host(udp_port, public_address, own_code) : omc_udp_join(code);
  omc_record* golden = omc_record_load_file(in);
  omc_config c = {sizeof c};
  omc_session* s;
  omc_key player;
  omc_identity me;
  omc_stats st = {sizeof st};
  uint64_t next, l1 = 0;
  uint32_t last = 0;
  int done = 0, n, k;
  const char* why = "";
  char why_text[64];
  uint32_t desync_frame = 0;
  size_t setup_len = 0;
  toy t = {0};
  if (!udp || !golden) {
    fprintf(stderr, "ctoy: %s\n", !udp ? "can't open the connection (bad join code?)" : "can't read the record");
    return 2;
  }
  if (host) {
    FILE* f = code_file ? fopen(code_file, "w") : NULL;
    printf("CODE %s\n", own_code), fflush(stdout);
    if (f) fprintf(f, "%s\n", own_code), fclose(f);
  }
  omc_record_hash_at(golden, omc_record_hash_count(golden) - 1, &last, &l1);
  c.host = host, c.secret = omc_udp_secret(udp), c.secret_len = OMC_SECRET, c.profile = TOY_PROFILE;
  c.input_schema = TOY_INPUT_SCHEMA;
  c.build = "toy (C)", c.input_bytes = TOY_BYTES, c.first_frame = TOY_FIRST, c.hash_every = TOY_EVERY;
  c.frame_us = 16683, c.max_prediction = 10, c.send = omc_udp_send, c.ctx = udp, c.check = toy_check;
  c.unix_time = (uint64_t)time(NULL);
  if (omc_key_new(&player) || omc_identity_new(&me, NULL) ||
      omc_seat_sign(&me.seats[0], &player, TOY_PROFILE, me.session.id, 0, c.unix_time + 3600))
    return 2;
  me.n_seats = 1, c.me = &me;
  s = omc_session_new(&c);
  omc_offer_mode(s, "1v1", fp);
  next = omc_now_us();
  while (!done) {
    const omc_event* e;
    const uint8_t* row;
    uint64_t now = omc_now_us();
    omc_udp_poll(udp, s, next > now ? (uint32_t)(next - now) : 0);
    if (omc_now_us() + 500 < next) continue;
    next += 16683;
    omc_get_stats(s, &st);
    row = omc_record_input(golden, st.frame);
    if (row) omc_add_input(s, port, row + port * TOY_BYTES);
    for (e = omc_update(s, omc_now_us(), &n); n--; e++) switch (e->type) {
        case OMC_CONNECTED:
          if (host) { /* setup_len is set by omc_record_setup: read it after, never in the same argument list */
            const uint8_t* setup = omc_record_setup(golden, &setup_len);
            if (omc_setup(s, setup, setup_len, (uint8_t)(1 << port), (uint8_t)(1 << !port)))
              fprintf(stderr, "ctoy: the record's setup is refused\n"), done = OMC_LEFT, why = "error";
          }
          break;
        case OMC_SETUP:
          if (host) toy_start(&t, e->data), omc_barrier(s, e->data, e->len), omc_ready(s, toy_l1(&t));
          break;
        case OMC_BARRIER: toy_start(&t, e->data), omc_ready(s, toy_l1(&t)); break;
        case OMC_SAVE: saved[e->frame % 64] = t; break;
        case OMC_LOAD: t = saved[e->frame % 64]; break;
        case OMC_ADVANCE:
          toy_run(&t, e->inputs);
          if (e->frame % TOY_EVERY == 0) omc_add_hash(s, e->frame, toy_l1(&t));
          if (e->frame == last) {
            omc_result r = {0};
            r.final_frame = last, r.final_l1 = toy_l1(&t);
            omc_finish(s, &r);
          }
          break;
        case OMC_DESYNC: desync_frame = e->frame; /* fall through */
        case OMC_RESULT:
        case OMC_LEFT:
        case OMC_REJECTED:
          /* e->text lasts only until the next omc_update: keep a copy */
          snprintf(why_text, sizeof why_text, "%s", e->text ? e->text : "");
          done = e->type, why = why_text;
          break;
        default: break;
      }
  }
  for (n = 0; n < 60; n++) { /* let the last messages out before closing */
    int ignored;
    omc_udp_poll(udp, s, 16000);
    omc_update(s, omc_now_us(), &ignored);
  }
  omc_get_stats(s, &st);
  if (omc_session_record(s)) omc_record_save_file(omc_session_record(s), out);
  {
    size_t len = 0;
    const void* p = omc_session_receipt(s, &len);
    omc_receipt r;
    char path[1100];
    printf("END %s", done == OMC_RESULT ? "result" : done == OMC_DESYNC ? "desync" : done == OMC_LEFT ? "left" : "rejected");
    if (done == OMC_DESYNC) printf(" at frame %u", desync_frame);
    if (*why) printf(" (%s)", why);
    printf(", %u checkpoints equal", st.checks_equal);
    if (p && !omc_receipt_read(&r, p, len)) {
      FILE* f;
      snprintf(path, sizeof path, "%s.receipt", out);
      if ((f = fopen(path, "wb"))) fwrite(p, 1, len, f), fclose(f);
      printf(", receipt %s ", kind_name(r.kind));
      for (k = 0; k < 32; k++) printf("%02x", r.id[k]);
    } else {
      printf(", no receipt");
    }
    printf("\n");
  }
  omc_session_free(s), omc_udp_free(udp), omc_record_free(golden);
  return done != OMC_RESULT;
}

int main(int argc, char** argv) {
  if (argc >= 4 && !strcmp(argv[1], "host")) {
    uint16_t port = 0;
    const char *pub = NULL, *code_file = NULL;
    int i;
    for (i = 4; i + 1 < argc; i += 2) {
      if (!strcmp(argv[i], "--udp-port")) port = (uint16_t)atoi(argv[i + 1]);
      else if (!strcmp(argv[i], "--public")) pub = argv[i + 1];
      else if (!strcmp(argv[i], "--code-file")) code_file = argv[i + 1];
    }
    return play(1, NULL, argv[2], 0, argv[3], port, pub, code_file);
  }
  if (argc == 6 && !strcmp(argv[1], "join")) {
    char line[256], code[OMC_CODE + 8] = "";
    int r;
    if (strcmp(argv[2], "-")) return play(0, argv[2], argv[3], atoi(argv[4]), argv[5], 0, NULL, NULL);
    /* "-": the code from the host's output (ctoy host ... | ctoy join - ...), whose other lines are passed
     * on, the rest after this side's match, so both END lines come out together */
    while (!*code && fgets(line, sizeof line, stdin))
      if (sscanf(line, "CODE %70s", code) != 1) *code = 0, fputs(line, stdout);
    fflush(stdout);
    r = play(0, code, argv[3], atoi(argv[4]), argv[5], 0, NULL, NULL);
    while (fgets(line, sizeof line, stdin)) fputs(line, stdout);
    return r;
  }
  fprintf(stderr, "ctoy host <in.omr> <out.omr> [--udp-port n] [--public a.b.c.d:port] [--code-file f]\n"
                  "ctoy join <code | - (read the host's CODE line)> <in.omr> <port> <out.omr>\n");
  return 2;
}
