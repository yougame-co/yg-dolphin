/* OMC0 sampler and arrival regression, matching Orca's SuggestTest scenarios.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "omc/session.h"
#include "omc/hash.h"
#include "../src/bytes.h"
#include "../src/session_internal.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
enum { FIRST = 100, LAST = 400, EVERY = 10, CHANGE = 7, STEP = 16683 };

typedef struct {
  uint8_t bytes[1200];
  size_t len;
  int due;
} packet;

typedef struct seat {
  omc_session* session;
  struct seat* remote;
  int port, tick, count, finished, stood, timesync2, kit;
  uint64_t state, saved[64], hash;
  packet box[32];
  omc_suggest_ctx sampler;
  omc_suggest_stats hints;
  omc_stats stats;
  omc_slack slack;
  omc_sha256_ctx* trace;
} seat;

/* One frame of input delay, two ticks of transit. A change sent between
 * frames reaches the other player one tick before its input packet. */
static void enqueue(seat* src, const uint8_t* bytes, size_t len, int delay) {
  seat* dst = src->remote;
  int i = dst->count++;
  uint8_t prefix[2];
  CHECK(i < 32 && len <= 1200);
  put16(prefix, (uint32_t)len);
  omc_sha256_update(src->trace, prefix, 2);
  omc_sha256_update(src->trace, bytes, len);
  while (i && dst->box[i-1].due > src->tick + delay) {
    dst->box[i] = dst->box[i-1];
    --i;
  }
  dst->box[i].due = src->tick + delay;
  dst->box[i].len = len;
  memcpy(dst->box[i].bytes, bytes, len);
}

static void send_packet(void* ctx, const void* data, size_t len) {
  seat* s = (seat*)ctx;
  const uint8_t* b = (const uint8_t*)data;
  CHECK(len >= 32);
  if (b[5] == 36) {
    CHECK(s->kit);
    enqueue(s, b, len, 1);
    return;
  }
  if (s->timesync2 && b[5] == 1) {
    /* Orca 0.9.67+ offers time sync alone or alongside suggestions. This
     * fixture's single-piece HELLO ends with field 8 or 10, then the tag. */
    static const uint8_t offer[] = {10, 0,0,0,4, 0,0,0,1};
    uint8_t hello[1200], key[32], mac[32];
    size_t n = len - 8;
    CHECK(n >= 9 && n + 9 + 8 <= sizeof hello);
    memcpy(hello, b, n);
    if (memcmp(b + n - 9, offer, 9)) {
      memcpy(hello + n, offer, 9);
      n += 9;
      hello[n - 1] = 2;
    } else hello[n - 1] |= 2;
    omc_hmac_sha256("suggest test", 12, "omc key", 7, key);
    omc_hmac_sha256(key, sizeof key, hello, n, mac);
    memcpy(hello + n, mac, 8);
    enqueue(s, hello, n + 8, 2);
    return;
  }
  enqueue(s, b, len, 2);
}

static uint8_t value(const seat* s, int tick) {
  return (uint8_t)(1 + 10 * s->port + (tick / CHANGE) % 5);
}

static void suggest(seat* s, int lie) {
  uint8_t pad[4] = {(uint8_t)(value(s, s->tick + 1) + lie)}, b[1200];
  size_t n;
  if (s->finished || (!lie && value(s, s->tick) == pad[0])) return;
  if (s->kit) {
    int before = s->remote->count;
    omc_session_suggest_pads(s->session, pad, sizeof pad);
    omc_session_suggest_pads(s->session, pad, sizeof pad);
    CHECK(s->remote->count <= before + 1); /* two SI reads of one change */
    return;
  }
  if (!s->port) {
    omc_suggest_ctx* x = &s->sampler;
    CHECK(!omc_suggest_build(x, 1, pad, b, sizeof b) && !omc_suggest_build(x, 0, pad, b, 44));
    n = omc_suggest_build(x, 0, pad, b, sizeof b);
    if (n) CHECK(get32(b + 28) == x->sent && x->num == x->sent && get32(b + 24) == x->frame);
  } else n = omc_suggest_packet(s->session, 1, pad, b, sizeof b);
  if (!n) return;
  CHECK(n == 45 && !memcmp(b, "OMC0", 4) && !b[4] && b[5] == 36 && b[6] == s->port && b[7] == 1);
  CHECK(!get32(b + 16) && !get32(b + 20) && b[32] == s->port && !memcmp(b + 33, pad, 4));
  enqueue(s, b, n, 1);
}

static void frame(seat* s) {
  static const uint8_t setup[8] = {0,0,0,7,0,0,0,99};
  const uint8_t pad[4] = {value(s, s->tick)};
  omc_session* session = s->session;
  const omc_event* e;
  int n;
  uint64_t now = (uint64_t)s->tick * STEP;
  while (s->count && s->box[0].due <= s->tick) {
    packet* p = &s->box[0];
    uint64_t at = (uint64_t)p->due * STEP;
    if (p->bytes[5] == 36) {
      omc_suggest_stats before, after;
      omc_get_suggest(session, &before);
      p->bytes[p->len-1] ^= 1;
      CHECK(!omc_receive(session, p->bytes, p->len, at));
      p->bytes[p->len-1] ^= 1;
      omc_get_suggest(session, &after);
      CHECK(after.received == before.received);
      CHECK(!omc_receive(session, p->bytes, p->len, at));
      omc_get_suggest(session, &before);
      CHECK(!omc_receive(session, p->bytes, p->len, at));
      omc_get_suggest(session, &after);
      CHECK(after.received == before.received);
    } else omc_receive(session, p->bytes, p->len, at);
    --s->count;
    memmove(s->box, s->box + 1, (size_t)s->count * sizeof *p);
  }
  omc_add_input(session, s->port, pad);
  for (e = omc_update(session, now, &n); n--; ++e) {
    switch (e->type) {
    case OMC_CONNECTED:
      if (!s->port) CHECK(!omc_setup(session, setup, sizeof setup, 1, 2));
      break;
    case OMC_SETUP:
      if (s->port) break;
      CHECK(!omc_barrier(session, e->data, e->len));
      /* fall through */
    case OMC_BARRIER:
      s->state = 7;
      CHECK(!omc_ready(session, s->state));
      break;
    case OMC_SAVE: s->saved[e->frame % 64] = s->state; break;
    case OMC_LOAD: s->state = s->saved[e->frame % 64]; break;
    case OMC_ADVANCE:
      s->state = s->state * 31 + e->inputs[0] + 7 * e->inputs[4];
      if (!(e->frame % EVERY)) CHECK(!omc_add_hash(session, e->frame, s->state));
      if (e->frame == LAST) {
        omc_result r = {0};
        r.final_frame = LAST, r.final_l1 = s->state, r.n_ports = 2;
        r.ports[0].placement = 1, r.ports[1].port = 1, r.ports[1].placement = 2;
        CHECK(!omc_finish(session, &r));
      }
      break;
    case OMC_RESULT: s->finished = 1; break;
    case OMC_DESYNC: case OMC_LEFT: case OMC_REJECTED: CHECK(0); break;
    default: break;
    }
  }
  omc_suggest_prepare(session, &s->sampler);
  if (s->sampler.ok && !s->port && !s->sampler.sent) {
    /* A burst at 1 kHz can produce 17 changes before the next frame.
     * Build from a detached copy. Only the serial advances. */
    omc_suggest_ctx copy = s->sampler;
    uint8_t b[1200], changed[4] = {0};
    int us;
    for (us = 0; us < STEP; us += 1000) {
      ++changed[0];
      CHECK(omc_suggest_build(&copy, 0, changed, b, sizeof b) == 45);
      CHECK(get32(b + 24) == s->sampler.frame && get32(b + 28) == changed[0] && b[33] == changed[0]);
    }
    CHECK(copy.sent == 17 && !s->sampler.num);
  }
}

static void play(seat pair[2], int offers, int lie, const char* release) {
  static const uint8_t fp[32] = {1, 2, 3};
  omc_sha256_ctx trace;
  int i, t;
  omc_sha256_init(&trace);
  for (i = 0; i < 2; ++i) {
    seat* s = pair + i;
    omc_config_omc0_v4 cfg = {0};
    omc_config* c = &cfg.base;
    s->port = i, s->remote = pair + !i, s->trace = &trace;
    c->host = !i, c->profile = "test@0", c->build = "test", c->name = "Player", c->equiv = "";
    c->secret = "suggest test", c->secret_len = 12, c->input_bytes = 4, c->first_frame = FIRST;
    c->hash_every = EVERY, c->frame_us = STEP, c->delay = 1, c->max_prediction = 7;
    c->send = send_packet, c->ctx = s;
    c->struct_size = sizeof *c, c->engine_release = release;
    cfg.struct_size = sizeof cfg, cfg.suggest = (offers >> i) & 1, cfg.external_pacing = 1;
    CHECK(omc_sizeof_config_omc0_v4() == sizeof cfg);
    cfg.base.pacing = 1;
    CHECK(!omc_session_new_omc0_v4(&cfg));
    cfg.base.pacing = 0;
    --cfg.struct_size;
    CHECK(!omc_session_new_omc0_v4(&cfg));
    ++cfg.struct_size;
    s->session = offers == 1 && i && !s->kit ? omc_session_new(c) : omc_session_new_omc0_v4(&cfg);
    if (s->kit) omc_session_offer_suggestions(s->session);
    s->stats.struct_size = sizeof s->stats;
    CHECK(s->session && !omc_offer_mode(s->session, "1v1", fp));
    omc_suggest_prepare(s->session, &s->sampler);
    CHECK(!s->sampler.ok);
  }
  for (t = 0; t < 2000 && !(pair[0].finished && pair[1].finished); ++t) {
    for (i = 0; i < 2; ++i) {
      seat* s = pair + i;
      s->tick = t;
      omc_get_stats(s->session, &s->stats);
      s->stood = !s->stood && !s->finished && s->stats.frames_ahead > 0.75f;
      if (!s->stood) frame(s);
    }
    suggest(pair, 0);
    suggest(pair + 1, lie);
  }
  for (i = 0; i < 2; ++i) {
    seat* s = pair + i;
    CHECK(s->finished);
    omc_get_stats(s->session, &s->stats);
    omc_get_suggest(s->session, &s->hints);
    omc_get_slack(s->session, &s->slack);
    s->hash = omc_record_input_hash(omc_session_record(s->session), LAST);
    CHECK(s->stats.checks_equal == (LAST - FIRST) / EVERY + 1);
    omc_session_free(s->session);
    CHECK(s->slack.n == LAST - FIRST + 1);
    CHECK(s->hints.negotiated == ((offers == 3 && !*release) || (pair[0].kit && pair[1].kit)));
    if (!s->hints.negotiated) CHECK(!s->sampler.sent && !s->hints.sent && !s->hints.received && !s->hints.used);
  }
  CHECK(pair[0].state == pair[1].state && pair[0].hash == pair[1].hash);
  if (offers == 3 && !lie && !*release && !pair[0].timesync2) {
    /* Captured with Orca 211740c678 Externals/omc. SHA-256 over all 930
     * datagrams in send order, each prefixed by its big-endian u16 length.
     * Covers both HELLO feature words, 114 SUGGESTs and all tags. */
    static const uint8_t expected[32] = {
      0xb1,0xbf,0xb6,0xf5,0x94,0x51,0xec,0xe3,0xa4,0xfd,0x8d,0xfb,0xbd,0x6b,0x78,0x78,
      0x86,0x14,0x51,0x6b,0xab,0xe7,0x6e,0x7a,0x8a,0x0e,0xbd,0xc0,0xfa,0xbc,0x77,0x7f
    };
    uint8_t digest[32];
    omc_sha256_final(&trace, digest);
    CHECK(!memcmp(expected, digest, sizeof digest));
  }
}

#ifdef OMC_TEST_ORCA_OMC0
#include "orca_suggest.inc"
#endif

int main(void) {
  static seat off[2], one[2], on[2], wrong[2], named[2], sync[2], both[2], legacy[2];
  omc_slack h = {0};
  int i;
  CHECK(!omc_slack_pct(&h, 50));
  for (i = 0; i < 100; ++i) omc_slack_add(&h, i < 30 ? -2000 : 5000);
  CHECK(h.n == 100 && h.late == 30 && omc_slack_pct(&h, 10) == -1750 && omc_slack_pct(&h, 50) == 5250);
  omc_slack_add(&h, INT64_MIN), omc_slack_add(&h, INT64_MAX);
  CHECK(h.under == 1 && h.over == 1 && omc_slack_pct(&h, 0) == -100000 && omc_slack_pct(&h, 100) == 100000);
  play(off, 0, 0, "");
  play(one, 1, 0, "");
  play(on, 3, 0, "");
  play(wrong, 3, 3, "");
  sync[0].timesync2 = both[0].timesync2 = legacy[0].timesync2 = 1;
  play(sync, 2, 0, "");   /* 02 received by a suggestion peer: no suggestions */
  play(both, 3, 0, "");   /* 03 received by a suggestion peer: mutual */
  play(legacy, 1, 0, ""); /* 03 received by a baseline peer: no suggestions */
  play(named, 3, 0, "0001"); /* four visible bytes in field 10 still denote a release */
  {
    static seat kits[2], released[2], mixed[2][4][2];
    kits[0].kit = kits[1].kit = released[0].kit = released[1].kit = 1;
    play(kits, 0, 0, "");
    play(released, 0, 0, "0001");
    for (i = 0; i < 2; ++i) {
      int mask;
      CHECK(kits[i].hints.sent && kits[i].hints.used && kits[i].hints.helped);
      CHECK(released[i].hints.used && released[i].hints.helped);
      CHECK(kits[i].hash == off[i].hash && released[i].hash == off[i].hash);
      for (mask = 0; mask <= 3; ++mask) {
        seat* seats = mixed[i][mask];
        seats[i].kit = 1;
        seats[!i].timesync2 = mask & 2;
        play(seats, (mask & 1) << !i, 0, "");
        CHECK(seats[i].hash == off[i].hash && seats[i].state == off[i].state);
      }
    }
  }
  CHECK(on[0].sampler.sent && on[1].hints.sent && on[0].hints.received && on[1].hints.received);
  CHECK(wrong[0].hints.hurt && wrong[0].hints.judge_off);
#ifdef OMC_TEST_ORCA_OMC0
  for (i = 0; i < 2; ++i) {
    mixed_orca(i, 1);
#ifdef OMC0_TS2_SAMPLES
    mixed_orca(i, 2);
    mixed_orca(i, 3);
#endif
  }
#endif
  CHECK(off[0].stats.rollbacks + off[1].stats.rollbacks > 0);
  for (i = 0; i < 2; ++i) {
    CHECK(!on[i].hints.hurt && on[i].stats.rollbacks <= off[i].stats.rollbacks);
    if (off[i].stats.rollbacks) CHECK(on[i].hints.helped && on[i].stats.rollbacks < off[i].stats.rollbacks);
    CHECK(on[i].state == off[i].state && on[i].hash == off[i].hash);
    CHECK(wrong[i].state == off[i].state && wrong[i].hash == off[i].hash);
  }
  return 0;
}
