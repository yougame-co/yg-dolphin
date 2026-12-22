/* meet: one toy match between two computers a matchmaker paired, over the go's direct entries and its
 * relay. Started by omc-client -matchmade, which passes the go in the environment:
 *   OMC_SECRET (hex), OMC_MACHINE (0 hosts), OMC_UDP_PORT (the probed port), OMC_PEERS (direct addresses,
 *   comma separated, may be empty), OMC_RELAY, OMC_RELAY_KEY (hex), OMC_TICKET_ID (hex), OMC_SECONDS.
 * Prints the path and round trip each second, then "meet: ok" when both agree on the result.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "omc/session.h"
#include "omc/udp.h"
#include "toy.h"

static size_t unhex(const char* s, uint8_t* out, size_t cap) {
  size_t n = 0;
  unsigned v;
  while (s && s[0] && s[1] && n < cap && sscanf(s, "%2x", &v) == 1) out[n++] = (uint8_t)v, s += 2;
  return n;
}

static const char* path_name(int p) {
  return p == 3 ? "direct+relay" : p == OMC_PATH_DIRECT ? "direct" : p == OMC_PATH_RELAY ? "relay" : "none";
}

int main(void) {
  static const uint8_t fp[32];
  static toy saved[64];
  const char *peers = getenv("OMC_PEERS"), *relay = getenv("OMC_RELAY");
  int machine = getenv("OMC_MACHINE") ? atoi(getenv("OMC_MACHINE")) : -1;
  int seconds = getenv("OMC_SECONDS") ? atoi(getenv("OMC_SECONDS")) : 60, n, done = 0, playing = 0;
  uint8_t secret[64], key[64], id[64], in[TOY_BYTES] = {0}, setup[8] = {0};
  size_t secret_len = unhex(getenv("OMC_SECRET"), secret, 64);
  size_t key_len = unhex(getenv("OMC_RELAY_KEY"), key, 64), id_len = unhex(getenv("OMC_TICKET_ID"), id, 64);
  char list[256], *addr[4], *tok;
  int n_addr = 0, paths = 0;
  uint32_t bot = 0x9e3779b9u * (uint32_t)(machine + 1);
  uint64_t next, report;
  omc_udp* u;
  omc_config c;
  omc_session* s;
  toy t;
  if (machine < 0 || machine > 1 || secret_len < 16 || !getenv("OMC_UDP_PORT")) {
    fprintf(stderr, "meet: run me from omc-client -matchmade\n");
    return 2;
  }
  u = omc_udp_open((uint16_t)atoi(getenv("OMC_UDP_PORT")));
  if (!u) return fprintf(stderr, "meet: can't open the UDP port\n"), 2;
  snprintf(list, sizeof list, "%s", peers ? peers : "");
  for (tok = strtok(list, ","); tok && n_addr < 4; tok = strtok(NULL, ",")) {
    const char* one[1] = {tok};
    if (omc_udp_peers(u, one, 1)) fprintf(stderr, "meet: skipping direct address %s\n", tok);
    else addr[n_addr++] = tok;
  }
  if (n_addr && omc_udp_peers(u, (const char* const*)addr, n_addr)) return fprintf(stderr, "meet: bad OMC_PEERS\n"), 2;
  if (relay && *relay && omc_udp_relay(u, relay, id, id_len, machine, key, key_len)) {
    fprintf(stderr, "meet: can't use the relay entry\n");
    if (!n_addr) return 2;
    relay = NULL;
  }
  if (seconds < 1) seconds = 1;
  if (seconds > 1000) seconds = 1000; /* the setup holds frames in 16 bits */
  printf("meet: machine %d, %d direct, relay %s\n", machine, n_addr, relay && *relay ? relay : "none");
  memset(&c, 0, sizeof c);
  c.struct_size = sizeof c;
  c.host = machine == 0, c.secret = secret, c.secret_len = secret_len, c.profile = TOY_PROFILE;
  c.input_schema = TOY_INPUT_SCHEMA, c.build = "meet";
  c.input_bytes = TOY_BYTES, c.first_frame = TOY_FIRST, c.hash_every = TOY_EVERY, c.frame_us = 16683;
  c.max_prediction = 10, c.send = omc_udp_send, c.ctx = u, c.meet_us = OMC_MEET_US, c.check = toy_check;
  s = omc_session_new(&c);
  if (!s) return fprintf(stderr, "meet: bad session settings\n"), 2;
  omc_offer_mode(s, "1v1", fp);
  if (getenv("MEET_BACK_OUT") && atoi(getenv("MEET_BACK_OUT")) == machine) { /* the player backs out */
    int r = omc_didnt_start(s, "backed out");
    printf("meet: backed out, didnt-start %s\n", r ? "not told" : "told");
    omc_leave(s, "quit");
    for (n = 0; n < 120; n++) omc_udp_poll(u, s, 16000); /* back at the menu a while, as a game stays open */
    omc_session_free(s), omc_udp_free(u);
    return 0;
  }
  next = report = omc_now_us();
  while (!done) {
    const omc_event* e;
    uint64_t now = omc_now_us();
    omc_udp_poll(u, s, next > now ? (uint32_t)(next - now) : 0);
    if (omc_now_us() + 500 < next) continue;
    next += 16683;
    if (playing) toy_bot(&bot, in), omc_add_input(s, machine, in);
    for (e = omc_update(s, omc_now_us(), &n); n--; e++) {
      if (getenv("MEET_DEBUG") && e->type >= 32) printf("meet: event %d %s\n", e->type, e->text ? e->text : "");
      switch (e->type) {
        case OMC_CONNECTED:
          printf("meet: connected\n");
          if (machine == 0) {
            omc_random(setup, 4), setup[4] = setup[5] = 0;
            setup[6] = (uint8_t)(seconds * 60 >> 8), setup[7] = (uint8_t)(seconds * 60);
            omc_setup(s, setup, 8, 1, 2);
          }
          break;
        case OMC_SETUP: /* both; the host loads it and says it is at the start */
          memcpy(setup, e->data, 8);
          if (machine == 1) break;
          omc_barrier(s, setup, 8);
          /* fall through */
        case OMC_BARRIER: /* guest: the host is at the start */
          if (machine == 1) memcpy(setup, e->data, 8);
          toy_start(&t, setup), omc_ready(s, toy_l1(&t));
          break;
        case OMC_START: playing = 1; break;
        case OMC_SAVE: saved[e->frame % 64] = t; break;
        case OMC_LOAD: t = saved[e->frame % 64]; break;
        case OMC_ADVANCE:
          toy_run(&t, e->inputs);
          if (e->frame % TOY_EVERY == 0) omc_add_hash(s, e->frame, toy_l1(&t));
          if (t.frame == t.end) {
            omc_result r = {0};
            r.final_frame = e->frame, r.final_l1 = toy_l1(&t), r.n_ports = 2, r.ports[1].port = 1;
            omc_finish(s, &r);
          }
          break;
        case OMC_LEFT:
          if (!playing) { /* the other backed out: back to the menu, as a game does; its launcher says didnt-start */
            printf("meet: the other left before the start (%s)\n", e->text ? e->text : "");
            for (n = 0; n < 120; n++) omc_udp_poll(u, s, 16000);
            omc_session_free(s), omc_udp_free(u);
            return 0;
          }
          /* fall through */
        case OMC_RESULT:
        case OMC_DESYNC:
        case OMC_REJECTED: done = e->type; break;
        default: break;
      }
    }
    if (omc_now_us() - report >= 1000000) {
      omc_stats st = {sizeof st};
      int p = omc_udp_path(u);
      omc_get_stats(s, &st), report = omc_now_us(), paths |= p << 2 * !!playing;
      printf("meet: frame %u, path %s, rtt %.1f ms, rollbacks %u, checks equal %u\n", st.frame, path_name(p),
             st.rtt_us / 1000.0, st.rollbacks, st.checks_equal);
      fflush(stdout);
    }
  }
  for (n = 0; n < 60; n++) {
    int ignored;
    omc_udp_poll(u, s, 16000);
    omc_update(s, omc_now_us(), &ignored);
  }
  printf("meet: %s; during the match: %s\n", done == OMC_RESULT ? "ok" : "FAILED",
         path_name(paths >> 2 & 3));
  omc_session_free(s), omc_udp_free(u);
  return done != OMC_RESULT;
}
