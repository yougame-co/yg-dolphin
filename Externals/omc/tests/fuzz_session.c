/* SPDX-License-Identifier: MIT OR Apache-2.0
 * A match whose other side has the key, and sends what the fuzzer makes of its packets. With libFuzzer:
 * clang -g -fsanitize=fuzzer,address,undefined -Iinclude -Iexamples tests/fuzz_session.c src/[a-z]*.c */
#include <stdlib.h>
#include <string.h>

#include "omc/hash.h"
#include "omc/session.h"
#include "toy.h"

typedef struct {
  int to;
  size_t len;
  uint8_t b[1200];
} flying;

typedef struct {
  omc_session* s;
  toy game, saved[64];
  int me, ports, playing;
  uint32_t bot;
  uint8_t in[TOY_BYTES];
} side;

static flying air[512], now[512];
static int n_air;
static uint8_t key[32];
static volatile uint32_t sink;

static void fly(void* ctx, const void* p, size_t len) {
  flying* f = &air[n_air];
  if (n_air == 512) return;
  f->to = !((side*)ctx)->me, f->len = len, n_air++;
  memcpy(f->b, p, len);
}
static void sign(flying* f, size_t body) {
  uint8_t mac[32];
  omc_hmac_sha256(key, 32, f->b, 24 + body, mac);
  memcpy(f->b + 24 + body, mac, 8), f->len = 32 + body;
}
static void touch(const void* p, size_t n) {
  while (n--) sink += ((const uint8_t*)p)[n];
}
static void clean(uint8_t* in) { in[0] &= 0x7F; }

static void frame(side* d, uint64_t t) {
  static const uint8_t setup[8] = {1, 2, 3, 4, 0, 0, 0, 60};
  const omc_event* e;
  omc_peer_info p;
  omc_result r = {0};
  int n, i;
  if (d->playing) {
    toy_bot(&d->bot, d->in);
    for (i = 0; i < 2; i++)
      if (d->ports >> i & 1) omc_add_input(d->s, i, d->in);
  }
  for (e = omc_update(d->s, t, &n); n--; e++) {
    if (e->text) touch(e->text, strlen(e->text));
    if (e->data) touch(e->data, e->len);
    switch (e->type) {
      case OMC_CONNECTED:
        if (omc_peer(d->s, &p)) abort();
        touch(p.name, strlen(p.name)), touch(p.build, strlen(p.build)), touch(p.token, p.token_len);
        if (d->me) omc_propose(d->s, setup, 8);
        else omc_setup(d->s, setup, 8, 1, 2);
        break;
      case OMC_SETUP:
      case OMC_BARRIER:
        if (e->len < 8) abort(); /* toy_check let it through */
        if (e->type == OMC_SETUP) d->ports = e->ports;
        if (e->type == OMC_SETUP && d->me) break;
        toy_start(&d->game, e->data);
        if (!d->me) omc_barrier(d->s, e->data, e->len);
        omc_ready(d->s, toy_l1(&d->game));
        break;
      case OMC_START: d->playing = 1; break;
      case OMC_SAVE:
        if (d->game.frame != e->frame) abort();
        d->saved[e->frame % 64] = d->game;
        break;
      case OMC_LOAD:
        d->game = d->saved[e->frame % 64];
        if (d->game.frame != e->frame) abort();
        break;
      case OMC_ADVANCE:
        if ((e->inputs[0] | e->inputs[TOY_BYTES]) & 0x80) abort(); /* not cleaned */
        toy_run(&d->game, e->inputs);
        if (e->frame % TOY_EVERY == 0) omc_add_hash(d->s, e->frame, toy_l1(&d->game));
        r.final_frame = e->frame, r.final_l1 = toy_l1(&d->game);
        if (d->game.frame == d->game.end) omc_finish(d->s, &r);
        break;
      case OMC_RESULT:
      case OMC_DESYNC:
        d->playing = 0;
        if (!d->me) omc_setup(d->s, setup, 8, 1, 2);
        break;
      case OMC_LEFT: d->playing = 0; break;
      default: break;
    }
  }
}

int LLVMFuzzerTestOneInput(const uint8_t* in, size_t size) {
  static const uint8_t fp[32] = {0};
  static side d[2];
  const uint8_t* end = in + size;
  int i, k, n, victim, start;
  uint64_t t = 1000000;
  if (size < 2) return 0;
  victim = *in & 1, start = *in++ >> 1; /* who is attacked, and from which frame on */
  omc_hmac_sha256("0123456789", 10, "omc key", 7, key);
  memset(d, 0, sizeof d), n_air = 0;
  for (i = 0; i < 2; i++) {
    static omc_key player, session;
    omc_config c = {sizeof c};
    omc_identity me;
    if (!player.id[0]) omc_key_load(&player, (const uint8_t*)"the player's key, 32 bytes of it"), omc_key_load(&session, key);
    omc_identity_new(&me, &session);
    memset(me.nonce, i, 16), me.n_seats = 1;
    omc_seat_sign(me.seats, &player, TOY_PROFILE, session.id, 0, 2000000000);
    c.me = &me, c.unix_time = 2000000000;
    d[i].me = i, d[i].bot = 7 + (uint32_t)i;
    c.host = !i, c.secret = "0123456789", c.secret_len = 10, c.profile = TOY_PROFILE, c.build = "b";
    c.input_bytes = TOY_BYTES, c.first_frame = TOY_FIRST, c.hash_every = TOY_EVERY, c.frame_us = 16683;
    c.delay = 1, c.max_prediction = 8, c.send = fly, c.ctx = &d[i], c.clean = clean, c.check = toy_check;
    d[i].s = omc_session_new(&c);
    omc_offer_mode(d[i].s, "1v1", fp);
  }
  for (i = 0; i < 160 && (in < end || i < start + 4); i++) {
    t += 16683;
    frame(&d[0], t), frame(&d[1], t);
    n = n_air, n_air = 0;
    memcpy(now, air, sizeof *now * (size_t)n);
    for (k = 0; k < n; k++) {
      flying* f = &now[k];
      size_t body = f->len - 32;
      if (f->to == victim && i >= start && in < end) {
        int op = *in++;
        if (op >= 96) { /* a body of the fuzzer's own, maybe after the piece number */
          size_t keep = op & 1 && body > 4 ? 4 : 0, len = in < end ? *in++ : 0;
          if (op & 2 && in < end) f->b[5] = *in++;
          if (op & 4 && in < end) f->b[6] = (uint8_t)((f->b[6] & 1) | (*in++ & 0xFE));
          if (op & 8 && in < end) f->b[7] = *in++;
          if (len > (size_t)(end - in)) len = (size_t)(end - in);
          memcpy(f->b + 24 + keep, in, len), in += len;
          sign(f, keep + len);
        } else if (op >= 80 && body) {
          sign(f, body - 1 - (size_t)(op - 80) % body);
        } else if (op >= 40 && body && in < end) {
          f->b[24 + (size_t)(op - 40) % body] = *in++;
          sign(f, body);
        }
      }
      omc_receive(d[f->to].s, f->b, f->len, t);
    }
  }
  for (i = 0; i < 2; i++) {
    size_t len;
    omc_session_receipt(d[i].s, &len), omc_session_free(d[i].s);
  }
  return 0;
}
