/* Test C1: the exact bytes of a short match between two toy games, packet by packet.
 *   test_wire vectors/toy.txt           compare
 *   test_wire --write vectors/toy.txt   after a deliberate change to the wire
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#endif
#include <stdio.h>
#include <stdlib.h>

#include "omc/session.h"
#include "toy.h"

#define LAST (TOY_FIRST + 60)

static char* text;
static size_t len;
static uint64_t now;

typedef struct side {
  omc_session* s;
  struct side* peer;
  const char* name;
  uint32_t bot;
  uint8_t in[TOY_BYTES];
  int port, playing, done;
  uint8_t box[64][1200]; /* what the other side sent, read at our next frame */
  size_t box_len[64];
  int n_box;
  toy t, saved[64];
} side;

static void send_to(void* ctx, const void* p, size_t n) {
  side *me = (side*)ctx, *to = me->peer;
  size_t i;
  memcpy(to->box[to->n_box], p, n), to->box_len[to->n_box++] = n;
  len += (size_t)sprintf(text + len, "%llu %s ", (unsigned long long)now, me->name);
  for (i = 0; i < n; i++) len += (size_t)sprintf(text + len, "%02x", ((const uint8_t*)p)[i]);
  len += (size_t)sprintf(text + len, "\n");
}

static void frame(side* d) {
  static const uint8_t setup[8] = {0, 0, 0, 7, 0, 0, 7, 8};
  const omc_event* e;
  int n, i;
  for (i = 0; i < d->n_box; i++) omc_receive(d->s, d->box[i], d->box_len[i], now);
  d->n_box = 0;
  if (d->playing) toy_bot(&d->bot, d->in), omc_add_input(d->s, d->port, d->in);
  for (e = omc_update(d->s, now, &n); n--; e++) switch (e->type) {
      case OMC_CONNECTED:
        if (!d->port) omc_setup(d->s, setup, 8, 1, 2);
        break;
      case OMC_SETUP:
        if (d->port) break;
        omc_barrier(d->s, e->data, e->len);
        /* fall through */
      case OMC_BARRIER: toy_start(&d->t, e->data), omc_ready(d->s, toy_l1(&d->t)); break;
      case OMC_START: d->playing = 1; break;
      case OMC_SAVE: d->saved[e->frame % 64] = d->t; break;
      case OMC_LOAD: d->t = d->saved[e->frame % 64]; break;
      case OMC_ADVANCE:
        toy_run(&d->t, e->inputs);
        if (e->frame % TOY_EVERY == 0) omc_add_hash(d->s, e->frame, toy_l1(&d->t));
        if (e->frame == LAST) {
          omc_result r = {0};
          r.final_frame = LAST, r.final_l1 = toy_l1(&d->t), r.n_ports = 1;
          r.ports[0].port = 1, r.ports[0].placement = 2, r.ports[0].stocks = 3;
          r.ports[0].damage_bits = 0x42280000u;
          omc_finish(d->s, &r);
        }
        break;
      case OMC_RESULT: d->done = 1, d->playing = 0; break;
      default: break;
    }
}

int main(int argc, char** argv) {
  static side h, g;
  static const uint8_t fp[32] = {1, 2, 3};
  int i, same, write = argc == 3 && !strcmp(argv[1], "--write");
  const char* path = argv[argc - 1];
  char* old = (char*)calloc(1, 1 << 20);
  FILE* f;
  text = (char*)calloc(1, 1 << 20);
  if (argc < 2 || !old || !text) return 2;
  h.name = "host", g.name = "guest", g.port = 1, h.bot = 11, g.bot = 12;
  h.peer = &g, g.peer = &h;
  for (i = 0; i < 2; i++) {
    side* d = i ? &g : &h;
    omc_config c = {sizeof c};
    c.host = !i, c.secret = "conformance", c.secret_len = 11, c.profile = TOY_PROFILE;
    c.build = i ? "guest build" : "host build", c.name = i ? "B" : "A";
    c.input_bytes = TOY_BYTES, c.first_frame = TOY_FIRST, c.hash_every = TOY_EVERY;
    c.frame_us = 16683, c.delay = 1, c.max_prediction = 7, c.send = send_to, c.ctx = d;
    d->s = omc_session_new(&c);
    omc_offer_mode(d->s, "1v1", fp);
  }
  for (i = 0; i < 100; i++, now += 16683) frame(&h), frame(&g);
  omc_leave(h.s, "quit");
  if (!h.done || !g.done) return puts("the match didn't end"), 1;
  f = fopen(path, write ? "wb" : "rb");
  if (!f) return printf("can't open %s\n", path), 1;
  if (write) return fwrite(text, 1, len, f) != len || fclose(f);
  same = fread(old, 1, (1 << 20) - 1, f) == len && !memcmp(old, text, len);
  fclose(f);
  puts(same ? "same bytes" : "the wire changed: run with --write if that is meant");
  omc_session_free(h.s), omc_session_free(g.s), free(old), free(text);
  return !same;
}
