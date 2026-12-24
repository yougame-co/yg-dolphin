/* The match driver (omc/driver.h): additive when idle, a ticket and a launcher's link in process, and
 * the ABI size rule. Two drivers play the toy game to its end through an in-memory link, and a driver
 * plays their records back as `omc kit` judges a replay.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#endif
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <time.h>

#include "omc/driver.h"
#include "omc/identity.h"
#include "omc/ticket.h"
#include "omc/udp.h"
#include "toy.h"
#include "../src/evidence.h"
#include "../src/bytes.h"
#include "../src/driver_internal.h"
#include "../src/session_internal.h"

static int failed;
#define CHECK(c)                                              \
  do {                                                        \
    if (!(c)) printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c), failed = 1; \
  } while (0)

/* ---- one player: the toy game, its saved states, what the driver told it ---- */
typedef struct {
  toy game, saved[64];
  uint64_t clock_us;
  uint64_t sample_at;
  uint8_t sampled[TOY_BYTES];
  unsigned fresh_sends;
  uint32_t last_rerun;
  uint32_t bot, cost_calls, frame_cost_us;
  int calls_besides_picks, receipts, done, barrier_wait, started_from, choosing;
  size_t receipt_len;
  int evidence_error, at_callback;
  char expected[1024];
  uint8_t receipt_bytes[8192];
  char over[64], record[1024], journal[1024], local_receipt[1024], state[16], connected[96];
  int states; /* how often the status changed */
} player;

static const uint8_t SETUP[8] = {0, 0, 0, 7, 0, 0, 1, 44}; /* seed 7, 300 frames */

static size_t picks(void* ctx, uint8_t* out, size_t cap) {
  (void)cap;
  if (((player*)ctx)->choosing) return 0;
  memcpy(out, SETUP, 8);
  return 8;
}
static int load(void* ctx, const uint8_t* setup, size_t len) {
  player* p = (player*)ctx;
  p->calls_besides_picks++;
  if (len != 8) return 1;
  toy_start(&p->game, setup);
  return 0;
}
static uint64_t hash(void* ctx) { return ((player*)ctx)->calls_besides_picks++, toy_l1(&((player*)ctx)->game); }
static int over(void* ctx, uint32_t frame, omc_result* r) {
  player* p = (player*)ctx;
  p->calls_besides_picks++;
  if (frame + 1 < p->game.end) return 0;
  r->n_ports = 2, r->ports[0].port = 0, r->ports[1].port = 1;
  r->ports[0].placement = p->game.hp[0] < p->game.hp[1] ? 2 : 1;
  r->ports[1].placement = 3 - r->ports[0].placement;
  return 1;
}
static void run(void* ctx, uint32_t frame, const uint8_t* in, int rb) {
  player* p = (player*)ctx;
  if (rb) p->last_rerun = frame;
  p->clock_us += rb ? 5500 : p->frame_cost_us ? p->frame_cost_us : 6000;
  p->calls_besides_picks++, toy_run(&p->game, in);
}
static void save(void* ctx, uint32_t f) { player* p = (player*)ctx; p->calls_besides_picks++, p->saved[f % 64] = p->game; }
static void restore(void* ctx, uint32_t f) { player* p = (player*)ctx; p->calls_besides_picks++, p->game = p->saved[f % 64]; }
static void note(void* ctx, const char* what, const char* text) {
  if (!strcmp(what, "evidence-error")) ((player*)ctx)->evidence_error++;
  if (!strcmp(what, "over")) snprintf(((player*)ctx)->over, sizeof ((player*)ctx)->over, "%s", text);
  if (!strcmp(what, "record")) snprintf(((player*)ctx)->record, sizeof ((player*)ctx)->record, "%s", text);
  if (!strcmp(what, "journal")) snprintf(((player*)ctx)->journal, sizeof ((player*)ctx)->journal, "%s", text);
  if (!strcmp(what, "receipt")) snprintf(((player*)ctx)->local_receipt, sizeof ((player*)ctx)->local_receipt, "%s", text);
  if (!strcmp(what, "connected")) snprintf(((player*)ctx)->connected, sizeof ((player*)ctx)->connected, "%s", text);
}
/* 4100 bytes a frame (two columns): the toy's values, then bytes that follow from them. */
#define PROOF_BYTES 4100
static size_t proof(void* ctx, uint32_t frame, uint8_t* out, size_t cap) {
  const toy* t = &((player*)ctx)->game;
  uint64_t l1 = toy_l1(t);
  size_t i;
  (void)frame;
  if (cap < PROOF_BYTES) return 0;
  memcpy(out, t->hp, sizeof t->hp), memcpy(out + 8, t->x, sizeof t->x);
  for (i = 16; i < PROOF_BYTES; i++) out[i] = (uint8_t)(l1 >> (i % 8 * 8)) ^ (uint8_t)i;
  return PROOF_BYTES;
}
static int export_replays;
static const char* data_dir = ""; /* default evidence root */
/* An emulated game's start: there after barrier_wait frames; the host's start values change the seed. */
static int barrier(void* ctx, uint8_t* out, size_t cap, size_t* len) {
  player* p = (player*)ctx;
  if (p->barrier_wait-- > 0) return 0;
  if (out && cap >= 8) { /* the host's game is at its start with these values (toy_check: only byte 1 may change) */
    memcpy(out, SETUP, 8), out[1] = 9, *len = 8;
    toy_start(&p->game, out);
  }
  return 1;
}
static int start(void* ctx, const uint8_t* setup, size_t len) {
  player* p = (player*)ctx;
  if (len != 8) return 1;
  p->started_from = setup[1];
  toy_start(&p->game, setup);
  return 0;
}
static void receipt(void* ctx, const uint8_t* bytes, size_t len) {
  player* p = (player*)ctx;
  if (*p->expected) {
    uint8_t local[sizeof p->receipt_bytes];
    FILE* f = fopen(p->expected, "rb");
    if (f) {
      p->at_callback = fread(local, 1, sizeof local, f) == len && !memcmp(local, bytes, len);
      fclose(f);
    }
  }
  p->receipts++, p->receipt_len = len;
  if (len <= sizeof p->receipt_bytes) memcpy(p->receipt_bytes, bytes, len);
}

static void check_receipt(player* p) {
  uint8_t local[sizeof p->receipt_bytes];
  FILE* f = fopen(p->local_receipt, "rb");
  CHECK(f && p->receipt_len <= sizeof local);
  if (f) {
    size_t n = fread(local, 1, sizeof local, f);
    CHECK(n == p->receipt_len && !memcmp(local, p->receipt_bytes, n));
    fclose(f);
  }
}

static const char* game_release;
static const uint8_t* game_fp;
static const char* game_mode;       /* make2's config.mode: NULL, as most builds */
static const char* game_code_modes; /* and config.code_modes */
static const char* (*game_refusal)(int field); /* and config.refusal */
static const char* toy_refusal(int field) { return field ? "rules" : "?"; }
static omc_drv* make2(player* p, uint32_t config_size, int paced) {
  omc_drv_config c;
  omc_drv_host h;
  memset(&c, 0, sizeof c), memset(&h, 0, sizeof h);
  c.size = config_size, h.size = sizeof h;
  c.input_schema = TOY_INPUT_SCHEMA, c.migrate_udp = 1;
  c.profile = TOY_PROFILE, c.build = "test", c.pad_bytes = TOY_BYTES, c.first_frame = TOY_FIRST;
  c.hash_every = TOY_EVERY, c.max_prediction = 8, c.check = toy_check, c.mode = game_mode;
  c.code_modes = game_code_modes, c.refusal = game_refusal;
  c.engine_release = game_release, c.fingerprint = game_fp;
  h.ctx = p, h.picks = picks, h.load = load, h.hash = hash, h.over = over, h.run = run, h.save = save;
  h.restore = restore, h.note = note, h.receipt = receipt, h.data_dir = data_dir, h.proof = proof;
  if (paced) h.barrier = barrier, h.start = start;
  return omc_drv_new(&c, &h, NULL);
}
static omc_drv* make(player* p, uint32_t config_size) { return make2(p, config_size, 0); }

/* ---- an in-memory link: each side's packets wait in the other side's ring ---- */
#define SLOTS 256
typedef struct {
  uint8_t data[SLOTS][OMC_PACKET];
  size_t len[SLOTS];
  uint64_t arrival[SLOTS];
  unsigned head, tail;
  int blocked;
} ring;
typedef struct {
  ring* in;
  ring* out;
  player* p;
} end;
static void link_send(void* ctx, const void* packet, size_t len) {
  ring* r = ((end*)ctx)->out;
  player* p = ((end*)ctx)->p;
  const uint8_t* b = (const uint8_t*)packet;
  if (r->head - r->tail == SLOTS || len > OMC_PACKET) return; /* full: lost, like any link may */
  if (p->sample_at && len >= 45 && b[5] == 32) {
    CHECK(p->sample_at == p->clock_us); /* no intervening receive, simulation or wait */
    /* The unacked range may span a ring wrap and take two datagrams. */
    if (get32(b + 24) == p->game.frame + 1 && get32(b + 32) + b[36] == p->game.frame + 3) {
      ++p->fresh_sends;
      p->sample_at = 0;
    }
  }
  r->arrival[r->head % SLOTS] = p->clock_us + 50000;
  memcpy(r->data[r->head % SLOTS], packet, len), r->len[r->head % SLOTS] = len, r->head++;
}
static size_t link_read(void* ctx, uint8_t packet[OMC_PACKET], uint32_t wait_us) {
  ring* r = ((end*)ctx)->in;
  CHECK(!((end*)ctx)->p->sample_at);
  size_t n;
  (void)wait_us;
  if (r->blocked || r->head == r->tail) return 0;
  n = r->len[r->tail % SLOTS];
  memcpy(packet, r->data[r->tail % SLOTS], n), r->tail++;
  return n;
}
static void link_done(void* ctx) { ((end*)ctx)->p->done++; }

static uint64_t link_time(const void* ctx) { return ((const player*)ctx)->clock_us; }
static uint64_t session_clock(void* ctx) { return ((player*)ctx)->clock_us; }
static uint64_t frame_clock(void* ctx) {
  ((player*)ctx)->cost_calls++;
  return session_clock(ctx);
}

enum { HOST_CLOCK = 1, LINK_CLOCK = 2 };
static int start_driver(int i, omc_drv** d, player* p, ring* inbox, int clock_mode, int both_native, int offers) {
  char ticket[160];
  omc_link link;
  static end ends[2];
  omc_drv_config c = {0};
  omc_drv_host h = {0};
  c.size = sizeof c, c.profile = TOY_PROFILE, c.build = "test", c.pad_bytes = TOY_BYTES;
  c.first_frame = TOY_FIRST, c.max_prediction = 8, c.delay = 1, c.check = toy_check;
  c.pacing = clock_mode == HOST_CLOCK;
  c.export_replays = export_replays;
#ifdef OMC_WATCH_FIXTURE
  static const uint8_t fp[32] = {42};
  c.engine_release = "toy-1", c.fingerprint = fp, c.export_replays = 1;
  h.barrier = barrier, h.start = start;
#if OMC_KIT_YG_CLIENT
  extern const omc_archive* watch_archive(void);
  h.archive = watch_archive();
#endif
#endif
  if (c.pacing) h.session_clock_us = session_clock;
  h.size = sizeof h, h.picks = picks, h.load = load, h.hash = hash, h.over = over, h.note = note;
  h.save = save, h.restore = restore, h.frame_clock_us = frame_clock, h.data_dir = data_dir;
  h.receipt = receipt;
  snprintf(ticket, sizeof ticket, "OMC_SECRET=000102030405060708090a0b0c0d0e0f1011121314151617\n"
           "OMC_TICKET_ID=6d61746368\nOMC_MACHINE=%d\n", i);
  ends[i].in = &inbox[i], ends[i].out = &inbox[!i], ends[i].p = &p[i];
  link.ctx = &ends[i], link.send = link_send, link.read = link_read, link.done = link_done;
  h.ctx = &p[i], h.run = i && !both_native ? NULL : run;
  d[i] = omc_drv_new(&c, &h, NULL);
  /* Dolphin offers before a ticket opens the session. */
  if (offers & (1 << i)) CHECK(!omc_drv_offer_shared_picks(d[i]));
  if (offers & (4 << i)) omc_drv_offer_suggestions(d[i]);
  if (clock_mode == LINK_CLOCK) {
    omc_clock clock = {link_time, &p[i]};
    CHECK(d[i] && !omc_drv_link_clock(d[i], &link, clock));
  } else CHECK(d[i] && !omc_drv_link(d[i], &link));
  CHECK(!omc_drv_ticket(d[i], ticket, strlen(ticket)));
  if (!d[i] || !omc_drv_session(d[i])) return 0;
  if (clock_mode) omc_set_resim_budget(omc_drv_session(d[i]), 0);
  return 1;
}

static int start_drivers(omc_drv** d, player* p, ring* inbox, int pacing, int both_native, int offers) {
  return start_driver(0, d, p, inbox, pacing, both_native, offers) &&
         start_driver(1, d, p, inbox, pacing, both_native, offers);
}

#ifdef OMC_WATCH_FIXTURE
/* Produce two actual live exports for the standalone Dolphin suite, with the
 * same virtual clock, signed results and in-memory links as the driver suite. */
int record_watch(const char* root) {
  static player p[2];
  static ring inbox[2];
  omc_drv* d[2];
  int frame, i;
  data_dir = root;
  if (!start_drivers(d, p, inbox, 1, 1, 0)) return 1;
  for (frame = 0; frame < 800 && (!p[0].over[0] || !p[1].over[0]); frame++)
    for (i = 0; i < 2; i++) {
      uint8_t pad[TOY_BYTES] = {(uint8_t)frame, (uint8_t)i, (uint8_t)(frame % 3), 0};
      p[i].clock_us = 1000000 + frame * 16683;
      omc_drv_frame(d[i], pad);
    }
  for (i = 0; i < 2; i++) {
    omc_drv_free(d[i]);
    CHECK(!strcmp(p[i].over, "Match over") && p[i].receipts == 1 && !p[i].evidence_error);
  }
#if OMC_KIT_YG_CLIENT
  extern void watch_receipt(const uint8_t*, size_t);
  watch_receipt(p[0].receipt_bytes, p[0].receipt_len);
#endif
  return failed;
}
#else
/* Find drains the link while the other game boots. Open its session only at handover.
 * A zero delay here means the peer never starts. */
static void first_contact(uint32_t delay_us, int link_clock) {
  static ring inbox[2];
  static player p[2];
  omc_drv* d[2];
  uint8_t pad[TOY_BYTES] = {0};
  uint32_t elapsed, wait = delay_us ? delay_us : 60000000;
  int i, frame;
  memset(inbox, 0, sizeof inbox), memset(p, 0, sizeof p);
  if (!start_driver(0, d, p, inbox, link_clock ? LINK_CLOCK : HOST_CLOCK, 1, 0)) return;
  for (elapsed = 0; elapsed < wait && !p[0].over[0]; elapsed += 100000) {
    p[0].clock_us = 1000000 + elapsed;
    omc_drv_frame(d[0], NULL);
    inbox[1].tail = inbox[1].head; /* discard HELLO until the peer has a session */
  }
  CHECK(!p[0].over[0] && !p[0].done);
  p[0].clock_us = p[1].clock_us = 1000000 + wait;
  if (!delay_us) {
    omc_drv_frame(d[0], NULL);
    CHECK(!strcmp(p[0].over, "left:unreachable"));
  } else if (start_driver(1, d, p, inbox, link_clock ? LINK_CLOCK : HOST_CLOCK, 1, 0)) {
    for (frame = 0; frame < 60; frame++)
      for (i = 0; i < 2; i++) {
        p[i].clock_us = 1000000 + wait + frame * 16683;
        omc_drv_frame(d[i], pad);
      }
    for (i = 0; i < 2; i++) CHECK(p[i].connected[0] && p[i].game.end && !p[i].over[0]);
    omc_drv_free(d[1]);
    CHECK(p[1].done == 1);
  }
  omc_drv_free(d[0]);
  CHECK(p[0].done == 1);
}

/* Stop immediately, without another poll on the departing side. Hold both
 * picks until the pre-lock exit, and exercise the flushed barrier after lock. */
static void orderly_exit(const char* phase, int leaving) {
  static ring inbox[2];
  static player p[2];
  omc_drv* d[2];
  omc_drv_status st[2];
  uint8_t pad[TOY_BYTES] = {0};
  int i, frame, peer = !leaving;
  uint64_t quit_at;
  memset(inbox, 0, sizeof inbox), memset(p, 0, sizeof p);
  if (!start_drivers(d, p, inbox, HOST_CLOCK, 1, 0)) return;
  p[0].choosing = p[1].choosing = !strcmp(phase, "choosing");
  for (frame = 0; frame < 100; ++frame) {
    for (i = 0; i < 2; ++i) {
      p[i].clock_us = 1000000 + frame * 16683;
      if (frame) omc_drv_frame(d[i], pad);
      omc_drv_get_status(d[i], &st[i]);
    }
    if (!strcmp(st[peer].state, phase) && !strcmp(st[leaving].state, phase) &&
        (strcmp(phase, "playing") || p[peer].game.frame > TOY_FIRST + 10)) break;
  }
  CHECK(frame < 100);
  quit_at = p[peer].clock_us;
  omc_drv_leave(d[leaving]);
  omc_drv_free(d[leaving]);
  CHECK(p[leaving].done == 1);
  if (!frame) {
    /* No HELLO yet. A damaged first copy must still fail authentication,
     * and the two remaining copies must suffice without another send. */
    ring* r = &inbox[peer];
    CHECK(r->head == 3 && r->len[0] > 0);
    if (r->len[0]) {
      r->data[0][r->len[0] - 1] ^= 1;
      CHECK(!omc_receive(omc_drv_session(d[peer]), r->data[0], r->len[0], quit_at));
      ++r->tail;
    }
  }
  while (!p[peer].over[0] && p[peer].clock_us - quit_at < 1000000) {
    p[peer].clock_us += 16683;
    omc_drv_frame(d[peer], pad);
  }
  CHECK(p[peer].clock_us - quit_at < 1000000);
  CHECK(!strcmp(p[peer].over, "left:quit"));
  CHECK(!strcmp(omc_left_text(p[peer].over + 5), "The other player left"));
  printf("%s exit by seat %d: %s after %u us\n", phase, leaving, p[peer].over,
         (unsigned)(p[peer].clock_us - quit_at));
  omc_drv_free(d[peer]);
}

/* Exercise both negotiation results on the injected clock. A new link can take
 * over the instant the opponent leaves, even during the receipt linger. */
static void pick_modes(int offers) {
  static ring inbox[2];
  static player p[2];
  omc_drv* d[2];
  uint8_t pad[TOY_BYTES] = {0};
  end e = {&inbox[0], &inbox[1], &p[0]};
  omc_link link = {&e, link_send, link_read, link_done};
  int i, frame;
  memset(inbox, 0, sizeof inbox), memset(p, 0, sizeof p);
  if (!start_drivers(d, p, inbox, 1, 1, offers & 1)) return;
  if (offers & 2) CHECK(!omc_drv_offer_shared_picks(d[1])); /* also after ticket, before HELLO */
  omc_session_search_log(omc_drv_session(d[0]), "search retry=1 delay_ms=950\n");
  for (frame = 0; frame < 50; frame++)
    for (i = 0; i < 2; i++) {
      p[i].clock_us = 1000000 + frame * 16683;
      omc_drv_frame(d[i], pad);
    }
  for (i = 0; i < 2; i++) {
    CHECK(omc_drv_shared_picks(d[i]) == (offers == 3));
    CHECK(p[i].game.end && !p[i].over[0]);
  }
  CHECK(omc_drv_unlink(d[0]) && omc_drv_link(d[0], &link) && !p[0].done);
  omc_drv_leave(d[1]);
  for (; frame < 90 && !p[0].over[0]; frame++) {
    p[0].clock_us = 1000000 + frame * 16683;
    omc_drv_frame(d[0], pad);
  }
  CHECK(!strcmp(p[0].over, "left:quit") && !p[0].done);
  for (i = 0; i < 2; i++) {
    uint64_t until = omc_now_us() + 5000000;
    while (!p[i].journal[0] && omc_now_us() < until) omc_drv_poll(d[i]);
    FILE* f = fopen(p[i].journal, "rb");
    char log[2048] = {0}, want[80];
    CHECK(f && fread(log, 1, sizeof log - 1, f));
    if (f) fclose(f);
    snprintf(want, sizeof want, "picks mode=%s offered=%d\n",
             offers == 3 ? "shared" : "independent", (offers >> i) & 1);
    CHECK(strstr(log, want));
    CHECK(strstr(log, "peer path=link peer_addr=unknown\n"));
    CHECK((strstr(log, "search retry=1 delay_ms=950\n") != NULL) == (i == 0));
  }
  if (offers & 1) CHECK(!omc_drv_unlink(d[0]) && p[0].done == 1);
  CHECK(!omc_drv_link(d[0], &link) && p[0].done == 1);
  CHECK(!omc_drv_unlink(d[0]) && p[0].done == 2);
  omc_drv_free(d[0]), omc_drv_free(d[1]);
}

static const void* sample_local(void* ctx) {
  player* p = (player*)ctx;
  if (p->game.frame < p->game.end) p->sample_at = p->clock_us;
  return p->sampled;
}

/* Two drivers on a 100 ms loopback, two frames of delay, virtual time.
 * Deliver at the actual due stamp even if the next frame reads it later. */
static uint64_t input_timing(int deferred, uint32_t last) {
  static ring inbox[2];
  player p[2] = {0};
  omc_drv* d[2];
  uint64_t now = 1000000, digest = 0;
  int i, t;
  memset(inbox, 0, sizeof inbox);
  if (!start_drivers(d, p, inbox, HOST_CLOCK, 1, 12)) return 0;
  for (i = 0; i < 2; ++i) CHECK(!omc_drv_set_delay(d[i], 2));
  for (t = 0; t < 100; ++t) {
    int ready = 0;
    for (i = 0; i < 2; ++i) {
      omc_drv_status st;
      p[i].clock_us = now;
      omc_drv_frame(d[i], NULL);
      omc_drv_get_status(d[i], &st);
      ready += !strcmp(st.state, "playing");
    }
    now += 16683;
    if (ready == 2) break;
  }
  CHECK(t < 100);
  for (i = 0; i < 2; ++i) {
    omc_drv_poll(d[i]);
    p[i].frame_cost_us = 25;
    inbox[i].blocked = 1; /* deliver explicitly below */
  }
  for (t = 0; t < 500 && (!p[0].over[0] || !p[1].over[0]); ++t, now += 16683) {
    for (i = 0; i < 2; ++i) {
      ring* r = &inbox[i];
      omc_session* s = omc_drv_session(d[i]);
      player* a = &p[i];
      if (a->over[0]) continue;
      while (r->head != r->tail && r->arrival[r->tail % SLOTS] <= now) {
        unsigned j = r->tail++ % SLOTS;
        omc_receive(s, r->data[j], r->len[j], r->arrival[j]);
      }
      a->clock_us = now;
      a->sampled[0] = (uint8_t)(t / 7 + i);
      /* Force a correction on the cutoff itself. No hint predicts this byte. */
      if (last < TOY_FIRST + 299 && a->game.frame + 2 == last) a->sampled[1] = 42;
      if (deferred) omc_drv_sample_frame(d[i], sample_local, a);
      else omc_drv_frame(d[i], a->sampled);
      CHECK(!a->sample_at);
      /* A pad change at the very start of the next interval. */
      if ((t + 1) % 7 == 0 && !a->over[0]) {
        uint8_t pad[TOY_BYTES] = {(uint8_t)(a->sampled[0] + 1)};
        omc_session_suggest_pads(s, pad, sizeof pad);
      }
    }
  }
  CHECK(toy_l1(&p[0].game) == toy_l1(&p[1].game));
  for (i = 0; i < 2; ++i) {
    omc_session* s = omc_drv_session(d[i]);
    omc_slack slack;
    omc_suggest_stats hints;
    omc_stats st = {sizeof st};
    omc_result result;
    uint64_t h = omc_record_input_hash(omc_session_record(s), last);
    CHECK(!omc_record_result(omc_session_record(s), &result) && result.final_frame == last);
    CHECK(omc_drv_test_end_confirmed(d[i]) == (last != TOY_FIRST + 299));
    if (last < TOY_FIRST + 299) CHECK(p[i].last_rerun == last);
    if (!i) digest = h;
    CHECK(h == digest && !strcmp(p[i].over, "Match over"));
    CHECK(!omc_get_stats(s, &st) && st.checks_equal == (last - TOY_FIRST) / 30 + 1);
    CHECK(st.confirmed > last && st.frame == last + 1 && !st.wrong_frames);
    omc_get_suggest(s, &hints);
    CHECK(hints.negotiated && hints.helped);
    omc_get_slack(s, &slack);
    CHECK(slack.n == last - TOY_FIRST + 1 && omc_slack_pct(&slack, 50) == -16750);
    if (deferred) CHECK(p[i].fresh_sends == last - TOY_FIRST + 1);
    printf("seat %d: %u fresh sends, p50 slack %d us, %u helpful suggestions\n",
           i, p[i].fresh_sends, omc_slack_pct(&slack, 50), hints.helped);
    if (last < TOY_FIRST + 299) {
      ring* out = &inbox[!i];
      unsigned before;
      p[i].clock_us += 999999;
      CHECK(omc_drv_unlink(d[i]) && omc_drv_frame(d[i], NULL)->active && !p[i].done);
      before = out->head;
      ++p[i].clock_us;
      CHECK(!omc_drv_frame(d[i], NULL)->active && p[i].done == 1);
      CHECK(out->head == before + 3 && out->data[before % SLOTS][5] == 34); /* LEAVE */
    }
    omc_drv_free(d[i]);
    if (last < TOY_FIRST + 299) CHECK(!p[i].receipts && p[i].local_receipt[0]);
  }
  return digest;
}

/* Hold the guest back so the host keeps correcting. A 16 ms first corrected
 * frame followed by 1 ms frames used to deliver six holds in 995980 us. */
static void pacing_rate(void) {
  static ring inbox[2];
  static player p[2];
  omc_drv* d[2];
  uint8_t pad[TOY_BYTES] = {0};
  uint64_t now = 1000000, steps[5] = {0};
  int i, n = 0, held = 0;
  if (!start_drivers(d, p, inbox, 1, 1, 0)) return;
  for (i = 0; i < 180; i++) {
    int32_t step;
    p[0].clock_us = p[1].clock_us = now;
    p[0].frame_cost_us = n ? 1000 : 16000;
    omc_drv_frame(d[0], pad);
    step = omc_drv_take_pacing_us(d[0]);
    if (step) {
      CHECK(step == 2000);
      if (n) CHECK(p[0].clock_us - steps[(n - 1) % 5] >= 200000);
      if (n >= 5) CHECK(p[0].clock_us - steps[n % 5] >= 1000000);
      steps[n++ % 5] = p[0].clock_us;
    }
    if (p[0].game.frame > TOY_FIRST + 5 && held < 4) held++;
    else {
      omc_drv_frame(d[1], pad);
      omc_drv_take_pacing_us(d[1]);
    }
    now += 16683 + step;
  }
  CHECK(n >= 6);
  omc_drv_free(d[0]), omc_drv_free(d[1]);
}

/* One native game and one plan consumer. Hold both links for six frames to force
 * a deep rollback, then check the default driver budget and its completion timing. */
static void budget_drivers(int pacing) {
  static ring inbox[2];
  static player p[2];
  omc_drv* d[2];
  uint64_t deadline = omc_now_us() + 10000000;
  int i, held = 0;
  uint32_t peak_p95[2] = {0};
  int timing_off[2] = {pacing, pacing};
  if (!start_drivers(d, p, inbox, pacing, 0, 0)) return;
  while ((!p[0].over[0] || !p[1].over[0]) && omc_now_us() < deadline) {
    if (p[0].game.frame > TOY_FIRST + 20 && held < 7) held++;
    inbox[0].blocked = inbox[1].blocked = held && held <= 6;
    for (i = 0; i < 2; i++) {
      uint8_t pad[TOY_BYTES] = {(uint8_t)held};
      uint64_t before;
      if (pacing) p[i].clock_us += 10683;
      before = p[i].clock_us;
      const omc_drv_plan* plan = omc_drv_frame(d[i], pad);
      int j;
      if (i && plan->load >= 0) restore(&p[i], (uint32_t)plan->load);
      for (j = 0; j < plan->n; j++) {
        const omc_drv_run* r = &plan->run[j];
        CHECK(i && r->frame == p[i].game.frame);
        if (r->save) save(&p[i], r->frame);
        run(&p[i], r->frame, r->inputs, r->rolling_back);
        omc_drv_after(d[i], r->frame);
      }
      CHECK(p[i].clock_us - before <= 16683);
      if (pacing) {
        omc_stats st = {sizeof st};
        int32_t correction = omc_drv_take_pacing_us(d[i]);
        CHECK(!omc_drv_get_stats(d[i], &st));
        /* Run both consumers with cost timing off, then restore AUTO before the burst. */
        if (timing_off[i]) {
          CHECK(!p[i].cost_calls);
          if (st.frame >= TOY_FIRST + 8) {
            omc_set_resim_budget(omc_drv_session(d[i]), OMC_RESIM_AUTO);
            timing_off[i] = 0;
          }
        }
        if (st.resim_p95_us > peak_p95[i]) peak_p95[i] = st.resim_p95_us;
        CHECK(!omc_drv_take_pacing_us(d[i]));
        if (st.effective_delay > 1 || st.wrong_frames) CHECK(!correction);
        p[i].clock_us += correction;
      }
    }
  }
  for (i = 0; i < 2; i++) {
    omc_stats st = {sizeof st};
    CHECK(!omc_drv_get_stats(d[i], &st));
    CHECK(!strcmp(p[i].over, "Match over") && st.checks_equal == 10);
    CHECK(st.longest_rollback >= 3 && st.resim_frames >= 3);
    CHECK(!st.budget_overruns && st.delay_raises == 1);
    if (pacing) {
      /* The simulated frame clock crosses the three-second recovery threshold. */
      CHECK(!timing_off[i] && p[i].cost_calls && peak_p95[i] == 5500 && !st.resim_p95_us);
      CHECK(st.effective_delay == 1 && st.pacing_samples > 80 && st.pacing_samples <= 120);
    } else {
      /* The unpaced in-memory match ends before recovery on the wall clock. */
      CHECK(st.resim_p95_us == 5500 && st.effective_delay == 2 && !st.pacing_samples);
    }
    omc_drv_free(d[i]);
  }
}

static void additive(void) {
  player p;
  omc_drv* d;
  int i;
  uint8_t pad[TOY_BYTES] = {1, 2, 3, 4};
  memset(&p, 0, sizeof p);
  CHECK((d = make(&p, sizeof(omc_drv_config))) != NULL);
  if (!d) return;
  for (i = 0; i < 100; i++) CHECK(!omc_drv_frame(d, pad)->active);
  CHECK(p.calls_besides_picks == 0);
  omc_drv_free(d);
  CHECK(p.calls_besides_picks == 0 && p.receipts == 0);
}

static void abi(void) {
  player p;
  omc_drv* d;
  memset(&p, 0, sizeof p);
  /* The session gained raw round trips. Status must still fit a caller built with the old header. */
  CHECK(sizeof(((omc_drv_status*)0)->stats) ==
        offsetof(omc_stats, rtt_median_us) - offsetof(omc_stats, rtt_us));
  CHECK(make(&p, 0) == NULL);                                        /* no size: refused */
  d = make(&p, (uint32_t)offsetof(omc_drv_config, fingerprint));    /* an older, shorter config */
  CHECK(d != NULL);
  if (d) {
    omc_stats st = {0};
    st.frame = 123;
    CHECK(omc_drv_get_stats(d, &st) == -1 && st.frame == 123);
    st.struct_size = sizeof st;
    CHECK(!omc_drv_get_stats(d, &st) && !st.frame && st.struct_size == sizeof st);
    omc_drv_free(d);
  }
}

/* What the YouGame library hands a game: OMC_IDENTITY (a session key with the player's seat 0 signed for
 * it, 272 hex digits) and the site's voucher for that player key. */
static void handed(char* out, size_t cap, const uint8_t* voucher, size_t voucher_len) {
  omc_key player, session;
  omc_seat seat;
  uint8_t b[136];
  size_t i, n;
  CHECK(!omc_key_new(&player) && !omc_key_new(&session));
  CHECK(!omc_seat_sign(&seat, &player, TOY_PROFILE, session.id, 0, (uint64_t)time(NULL) + 3600));
  memcpy(b, session.secret, 32), memcpy(b + 32, seat.player, 32);
  for (i = 0; i < 8; i++) b[64 + i] = (uint8_t)(seat.not_after >> (56 - 8 * i));
  memcpy(b + 72, seat.delegation, 64);
  n = (size_t)snprintf(out, cap, "OMC_IDENTITY=");
  for (i = 0; i < sizeof b; i++) n += (size_t)snprintf(out + n, cap - n, "%02x", b[i]);
  n += (size_t)snprintf(out + n, cap - n, "\nOMC_VOUCHER=");
  for (i = 0; i < voucher_len; i++) n += (size_t)snprintf(out + n, cap - n, "%02X", voucher[i]);
  snprintf(out + n, cap - n, "\n");
}

#define FP_A "aa00000000000000000000000000000000000000000000000000000000000000"
#define FP_B "bb00000000000000000000000000000000000000000000000000000000000000"

static char last_host[1024], last_guest[1024]; /* the last match's records, from note("record") */

/* equiv: the two builds' fingerprints differ, and the matchmaker's equivalence group holds both */
static void ticket_and_link(int paced, int equiv) {
  static ring a_to_b, b_to_a;
  static player pa, pb;
  end ea = {&b_to_a, &a_to_b, &pa}, eb = {&a_to_b, &b_to_a, &pb};
  omc_link la = {&ea, link_send, link_read, link_done}, lb = {&eb, link_send, link_read, link_done};
  /* a 32-byte secret, the way the YouGame library makes one; the copies differ only in OMC_MACHINE */
  const char* common = "OMC_SECRET=000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n"
                       "OMC_TICKET_ID=6d61746368\nOMC_PLAYER_NAME=Ada\nOMC_MODE=1v1\n";
  char ta[4096], tb[4096], seat[2048];
  uint8_t signed_ticket[512];
  size_t signed_len = 0;
  const char* group = equiv ? "OMC_EQUIV=" FP_A "," FP_B "\n" : "";
  uint8_t voucher[300];
  size_t i;
  omc_drv *a, *b;
  uint64_t next = omc_now_us(), deadline = next + 30000000u;
  int on_a = 1, on_b = 1;
  memset(&pa, 0, sizeof pa), memset(&pb, 0, sizeof pb);
  memset(&a_to_b, 0, sizeof a_to_b), memset(&b_to_a, 0, sizeof b_to_a);
  pa.bot = 1, pb.bot = 2;
  pa.barrier_wait = paced ? 30 : 0, pb.barrier_wait = paced ? 90 : 0; /* the guest's game loads slower */
  for (i = 0; i < sizeof voucher; i++) voucher[i] = (uint8_t)(i * 7 + 1);
  seat[0] = 0;
  if (paced) handed(seat, sizeof seat, voucher, sizeof voucher); /* the host plays as a YouGame account */
  snprintf(ta, sizeof ta, "%s%s%s%sOMC_MACHINE=0\n", seat, common, group, equiv ? "OMC_FINGERPRINT=" FP_A "\n" : "");
  snprintf(tb, sizeof tb, "OMC_MACHINE=1\r\n%s%s%s", common, group, /* any order, CRLF too */
           equiv ? "OMC_FINGERPRINT=" FP_B "\n" : "");
  if (paced) {
    /* A joint pool go carries both local delegations and the same issuer ticket. */
    omc_ticket t = {0};
    omc_key issuer;
    omc_launch_ticket launch;
    char* tickets[] = {ta, tb};
    handed(tb + strlen(tb), sizeof tb - strlen(tb), NULL, 0);
    strcpy(t.matchmaker, "fixture"), strcpy(t.profile, TOY_PROFILE), strcpy(t.mode, "1v1");
    t.n_seats = 2, t.not_after = (uint64_t)time(NULL) + 3600;
    for (i = 0; i < 2; i++) {
      CHECK(!omc_launch_ticket_read(tickets[i], strlen(tickets[i]), TOY_PROFILE, &launch) && launch.has_identity);
      t.seats[i].machine = (uint8_t)i;
      memcpy(t.seats[i].player, launch.identity.seats[0].player, 32);
      omc_launch_ticket_clear(&launch);
    }
    CHECK(!omc_key_new(&issuer));
    signed_len = omc_ticket_write(&t, &issuer, signed_ticket, sizeof signed_ticket);
    CHECK(signed_len > 0);
    for (i = 0; i < 2; i++) {
      size_t j, n = strlen(tickets[i]);
      n += (size_t)snprintf(tickets[i] + n, sizeof ta - n, "OMC_SIGNED_TICKET=");
      for (j = 0; j < signed_len; j++)
        n += (size_t)snprintf(tickets[i] + n, sizeof ta - n, "%02x", signed_ticket[j]);
    }
  }
  a = make2(&pa, sizeof(omc_drv_config), paced), b = make2(&pb, sizeof(omc_drv_config), paced);
  CHECK(a && b);
  if (!a || !b) return;
  CHECK(!omc_drv_link(a, &la) && !omc_drv_link(b, &lb));
  CHECK(!omc_drv_ticket(a, ta, strlen(ta)) && !omc_drv_ticket(b, tb, strlen(tb)));
  CHECK(getenv("OMC_SECRET") == NULL); /* the process environment is untouched */
  while ((on_a || on_b) && omc_now_us() < deadline) {
    uint8_t pad_a[TOY_BYTES], pad_b[TOY_BYTES];
    while (omc_now_us() < next) omc_drv_poll(a), omc_drv_poll(b);
    next += 16683;
    toy_bot(&pa.bot, pad_a), toy_bot(&pb.bot, pad_b);
    if (on_a) on_a = omc_drv_frame(a, pad_a)->active;
    if (on_b) on_b = omc_drv_frame(b, pad_b)->active;
  }
  CHECK(!on_a && !on_b);
  CHECK(!strcmp(pa.over, "Match over") && !strcmp(pb.over, "Match over"));
  CHECK(toy_l1(&pa.game) == toy_l1(&pb.game));
  CHECK(pa.done == 1 && pb.done == 1); /* once, when the match let the link go */
  omc_drv_free(a), omc_drv_free(b);
  CHECK(pa.done == 1 && pb.done == 1); /* and not again */
  CHECK(pa.receipts == 1 && pb.receipts == 1 && pa.receipt_len > 0);
  check_receipt(&pa), check_receipt(&pb);
  CHECK(strstr(pa.record, "Matches/6d61746368/host") && strstr(pb.record, "Matches/6d61746368/guest"));
  CHECK(strstr(pa.journal, "/match.log") && strstr(pb.journal, "/match.log"));
  if (last_host[0]) { /* Reused ticket and seat. */
    omc_record* old = omc_record_load_file(last_host);
    CHECK(strcmp(last_host, pa.record) && strcmp(last_guest, pb.record));
    CHECK(old && omc_record_save_file(old, last_host)); /* an existing final name always wins */
    omc_record_free(old);
  }
  snprintf(last_host, sizeof last_host, "%s", pa.record), snprintf(last_guest, sizeof last_guest, "%s", pb.record);
  if (paced) CHECK(pb.started_from == 9 && pb.barrier_wait < 0); /* the guest took the host's start values */
  if (paced) { /* the receipt carries the host's voucher, as handed */
    int n, port, found = 0;
    size_t len;
    const void* v;
    for (n = 0; (v = omc_receipt_voucher(pb.receipt_bytes, pb.receipt_len, n, &port, &len)); n++)
      found |= len == sizeof voucher && !memcmp(v, voucher, len) && port == 0;
    CHECK(found);
  }
  { /* the receipts read, and say whether the match met through a group */
    omc_receipt r;
    CHECK(!omc_receipt_read(&r, pa.receipt_bytes, pa.receipt_len) && r.kind == OMC_COMPLETE);
    CHECK(r.ticket_len == signed_len && (!signed_len || !memcmp(r.ticket, signed_ticket, signed_len)));
    CHECK(r.equiv == equiv);
    if (equiv) CHECK(r.fingerprint[0] == 0xaa && r.guest_fingerprint[0] == 0xbb);
  }
  if (failed) printf("a over '%s' b over '%s'\n", pa.over, pb.over);
}

/* A mode whose rules refuse every setup ("duo": toy_check plays only 1v1). The host's setup is refused for
 * 3 s, then the match ends on both sides with a reason, and each launcher's link is let go exactly once.
 * The mode is the game's when it set one (the ticket's OMC_MODE, YouGame's queue name, doesn't override
 * it), else the ticket's. The input delay starts at 1. */
uint8_t omc_drv_delay_for_one_way(uint32_t one_way_us, uint32_t frame_us); /* driver.c */
static void refused_mode(const char* mode_of_game, const char* ticket_mode) {
  static ring a_to_b, b_to_a;
  static player pa, pb;
  end ea = {&b_to_a, &a_to_b, &pa}, eb = {&a_to_b, &b_to_a, &pb};
  omc_link la = {&ea, link_send, link_read, link_done}, lb = {&eb, link_send, link_read, link_done};
  char ta[512], tb[512], mode_met[32] = "";
  omc_drv *a, *b;
  omc_drv_status st;
  uint64_t start = omc_now_us(), next = start, deadline = start + 20000000u, ended = 0;
  int on_a = 1, on_b = 1, delay_met = -1, named = game_refusal != NULL;
  memset(&pa, 0, sizeof pa), memset(&pb, 0, sizeof pb);
  memset(&a_to_b, 0, sizeof a_to_b), memset(&b_to_a, 0, sizeof b_to_a);
  pa.bot = 1, pb.bot = 2;
  snprintf(ta, sizeof ta, "OMC_SECRET=000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n"
           "OMC_TICKET_ID=6d61746368\nOMC_MODE=%s\nOMC_MACHINE=0\n", ticket_mode);
  snprintf(tb, sizeof tb, "OMC_SECRET=000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n"
           "OMC_TICKET_ID=6d61746368\nOMC_MODE=%s\nOMC_MACHINE=1\n", ticket_mode);
  game_mode = mode_of_game;
  a = make(&pa, sizeof(omc_drv_config)), b = make(&pb, sizeof(omc_drv_config));
  game_mode = NULL, game_refusal = NULL;
  CHECK(a && b);
  if (!a || !b) return;
  CHECK(!omc_drv_link(a, &la) && !omc_drv_link(b, &lb));
  CHECK(!omc_drv_ticket(a, ta, strlen(ta)) && !omc_drv_ticket(b, tb, strlen(tb)));
  while ((on_a || on_b) && omc_now_us() < deadline) {
    uint8_t pad_a[TOY_BYTES], pad_b[TOY_BYTES];
    while (omc_now_us() < next) omc_drv_poll(a), omc_drv_poll(b);
    next += 16683;
    toy_bot(&pa.bot, pad_a), toy_bot(&pb.bot, pad_b);
    if (on_a) on_a = omc_drv_frame(a, pad_a)->active;
    if (on_b) on_b = omc_drv_frame(b, pad_b)->active;
    omc_drv_get_status(a, &st);
    if (!mode_met[0] && st.peer.mode) snprintf(mode_met, sizeof mode_met, "%s", st.peer.mode), delay_met = st.peer.delay;
    if (!ended && pa.over[0] && pb.over[0]) ended = omc_now_us();
  }
  CHECK(!on_a && !on_b);
  CHECK(!strcmp(mode_met, "duo"));
  CHECK(delay_met == 1); /* the guest's HELLO: config.delay 0 starts at 1 */
  CHECK(ended && ended - start >= 2900000u && ended - start < 6000000u); /* 3 s of refusals, then over */
  CHECK(!strcmp(pa.over, named ? "refused:setup (mode duo refuses its rules)" : "refused:setup (mode duo refuses it)"));
  CHECK(!strcmp(pb.over, "left:refused"));
  {
    FILE* f = fopen(pb.journal, "rb");
    char log[2048] = {0};
    CHECK(f && fread(log, 1, sizeof log - 1, f));
    if (f) fclose(f);
    CHECK(strstr(log, "end reason=refused peer_reported=1 peer_reason=refused"));
    CHECK(strstr(log, "signed_result=none") && !strstr(log, "0001020304050607"));
  }
  CHECK(pa.calls_besides_picks == 0 && pb.calls_besides_picks == 0); /* nothing was loaded */
  CHECK(pa.done == 1 && pb.done == 1); /* the launcher sees the end, once */
  omc_drv_get_status(a, &st);
  CHECK(!strcmp(st.state, "idle") && st.over && !strcmp(st.over, pa.over));
  omc_drv_free(a), omc_drv_free(b);
  CHECK(pa.done == 1 && pb.done == 1);
  if (failed) printf("refused: a over '%s' b over '%s' mode '%s' after %.1f s\n", pa.over, pb.over, mode_met,
                     (double)(ended - start) / 1e6);
}

/* A match by code offers config.code_modes in order (else config.mode, which may be a list too), and plays
 * the host's first mode both offer: a new build ("1v1-friends,1v1") meets an old one ("1v1") on "1v1" either
 * way round, and two new ones on "1v1-friends". A config too short to hold code_modes never reads it. */
static void code_modes_meet(const char* host_modes, uint32_t host_size, const char* host_mode, const char* guest_modes,
                            const char* want) {
  static player pa, pb;
  char code[64], met[2][32] = {"", ""};
  omc_drv *a, *b;
  uint64_t deadline = omc_now_us() + 10000000u;
  memset(&pa, 0, sizeof pa), memset(&pb, 0, sizeof pb);
  game_code_modes = host_modes, game_mode = host_mode;
  a = make(&pa, host_size);
  game_code_modes = guest_modes, game_mode = NULL;
  b = make(&pb, sizeof(omc_drv_config));
  game_code_modes = NULL;
  CHECK(a && b);
  if (!a || !b) return;
  CHECK(!omc_drv_host_code(a, code) && !omc_drv_join_code(b, code));
  while ((!met[0][0] || !met[1][0]) && omc_now_us() < deadline) {
    omc_drv_status st;
    int i;
    for (i = 0; i < 2; i++) {
      omc_drv* d = i ? b : a;
      omc_drv_poll(d), omc_drv_frame(d, NULL), omc_drv_get_status(d, &st);
      if (!met[i][0] && st.peer.mode) snprintf(met[i], sizeof met[i], "%s", st.peer.mode);
    }
  }
  CHECK(!strcmp(met[0], want) && !strcmp(met[1], want));
  CHECK(!strcmp(omc_drv_modes(b), guest_modes ? guest_modes : "1v1"));
  if (failed) printf("code modes: host '%s' guest '%s' met '%s' / '%s', want '%s'\n", omc_drv_modes(a),
                     omc_drv_modes(b), met[0], met[1], want);
  omc_drv_free(a), omc_drv_free(b);
}

/* A queue and a friend ticket take the same gate as a direct code. The launcher's stale
 * fingerprint and a later change in the game's buffers must never change what Find advertised. */
static void admission(const char* mode, const char* other, int match) {
  static ring ab, ba;
  static player pa, pb;
  end ea = {&ba, &ab, &pa}, eb = {&ab, &ba, &pb};
  omc_link la = {&ea, link_send, link_read, link_done}, lb = {&eb, link_send, link_read, link_done};
  uint8_t fp[32] = {0xaa};
  char release[] = "r1", code[64], ticket[512];
  omc_drv *a, *b;
  uint64_t deadline = omc_now_us() + 5000000u;
  memset(&pa, 0, sizeof pa), memset(&pb, 0, sizeof pb);
  memset(&ab, 0, sizeof ab), memset(&ba, 0, sizeof ba);
  game_code_modes = "1v1-friends,1v1", game_mode = "1v1";
  game_release = release, game_fp = fp;
  a = make(&pa, sizeof(omc_drv_config));
  game_release = other, game_fp = mode ? NULL : fp;
  b = make(&pb, sizeof(omc_drv_config));
  game_code_modes = game_mode = game_release = NULL;
  game_fp = NULL;
  CHECK(a && b);
  if (!a || !b) return;
  fp[0] = 0xbb, release[1] = '2';
  CHECK(!strcmp(omc_drv_fingerprint(a), FP_A) && !strcmp(omc_drv_engine_release(a), "r1"));
  if (mode) {
    CHECK(!omc_drv_link(a, &la) && !omc_drv_link(b, &lb));
    snprintf(ticket, sizeof ticket, "OMC_SECRET=00010203040506070809\nOMC_MACHINE=0\nOMC_MODE=%s\n"
             "OMC_FINGERPRINT=" FP_B "\n", mode);
    CHECK(!omc_drv_ticket(a, ticket, strlen(ticket)));
    snprintf(ticket, sizeof ticket, "OMC_SECRET=00010203040506070809\nOMC_MACHINE=1\nOMC_MODE=%s\n"
             "OMC_FINGERPRINT=" FP_A "\n", mode);
    CHECK(!omc_drv_ticket(b, ticket, strlen(ticket)));
  } else CHECK(!omc_drv_host_code(a, code) && !omc_drv_join_code(b, code));
  while (omc_now_us() < deadline && ((!pa.connected[0] && !pa.over[0]) || (!pb.connected[0] && !pb.over[0]))) {
    omc_drv_poll(a), omc_drv_frame(a, NULL);
    omc_drv_poll(b), omc_drv_frame(b, NULL);
  }
  if (match) {
    CHECK(pa.connected[0] && pb.connected[0] && !pa.over[0] && !pb.over[0]);
  } else {
    CHECK(!pa.connected[0] && !pb.connected[0] && !pa.calls_besides_picks && !pb.calls_besides_picks);
    CHECK(!strcmp(pa.over, OMC_ENGINE_MISMATCH) && !strcmp(pb.over, OMC_ENGINE_MISMATCH));
  }
  omc_drv_free(a), omc_drv_free(b);
}

/* A ticket that did not come from a queue (OMC_MODE "friend", "room", "invite" or "private") offers
 * config.code_modes too; a queue's ticket ("casual", "ranked", ...) offers config.mode alone. */
static void ticket_modes_pair(const char* ticket_mode, const char* guest_mode, const char* want) {
  static ring a_to_b, b_to_a;
  static player pa, pb;
  end ea = {&b_to_a, &a_to_b, &pa}, eb = {&a_to_b, &b_to_a, &pb};
  omc_link la = {&ea, link_send, link_read, link_done}, lb = {&eb, link_send, link_read, link_done};
  char ta[512], tb[512], met[2][32] = {"", ""};
  omc_drv *a, *b;
  uint64_t deadline = omc_now_us() + 10000000u;
  memset(&pa, 0, sizeof pa), memset(&pb, 0, sizeof pb);
  memset(&a_to_b, 0, sizeof a_to_b), memset(&b_to_a, 0, sizeof b_to_a);
  snprintf(ta, sizeof ta, "OMC_SECRET=000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n"
           "OMC_TICKET_ID=6d61746368\nOMC_MODE=%s\nOMC_MACHINE=0\n", ticket_mode);
  snprintf(tb, sizeof tb, "OMC_SECRET=000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n"
           "OMC_TICKET_ID=6d61746368\nOMC_MODE=%s\nOMC_MACHINE=1\n", guest_mode);
  game_code_modes = *ticket_mode ? "1v1-friends,1v1" : "arena,pairs";
  game_mode = *ticket_mode ? "1v1" : NULL;
  a = make(&pa, sizeof(omc_drv_config)), b = make(&pb, sizeof(omc_drv_config));
  game_code_modes = NULL, game_mode = NULL;
  CHECK(a && b);
  if (!a || !b) return;
  CHECK(!omc_drv_link(a, &la) && !omc_drv_link(b, &lb));
  CHECK(!omc_drv_ticket(a, ta, strlen(ta)) && !omc_drv_ticket(b, tb, strlen(tb)));
  while ((!met[0][0] || !met[1][0]) && omc_now_us() < deadline) {
    omc_drv_status st;
    int i;
    for (i = 0; i < 2; i++) {
      omc_drv* d = i ? b : a;
      omc_drv_poll(d), omc_drv_frame(d, NULL), omc_drv_get_status(d, &st);
      if (!met[i][0] && st.peer.mode) snprintf(met[i], sizeof met[i], "%s", st.peer.mode);
    }
  }
  CHECK(!strcmp(met[0], want) && !strcmp(met[1], want));
  if (failed) printf("ticket modes: OMC_MODE '%s' offered '%s' met '%s' / '%s', want '%s'\n", ticket_mode,
                     omc_drv_modes(a), met[0], met[1], want);
  omc_drv_free(a), omc_drv_free(b);
}

static void ticket_modes_meet(const char* mode, const char* want) { ticket_modes_pair(mode, mode, want); }

/* Picks that say their own seat count travel bare (config.picks_seats_at), as a session-API build sends them;
 * SELECTs show the other player's pick as it changes and never replace the PROPOSAL. */
static int bare_ready;
static uint8_t bare_theirs[64];
static size_t bare_theirs_len;
static size_t bare_picks(void* ctx, uint8_t* out, size_t cap) { return bare_ready ? picks(ctx, out, cap) : 0; }
static size_t bare_setup(void* ctx, const uint8_t* mine, size_t mine_len, const uint8_t* theirs, size_t theirs_len,
                         uint8_t* out, size_t cap) {
  (void)ctx;
  if (theirs_len <= sizeof bare_theirs) memcpy(bare_theirs, theirs, theirs_len), bare_theirs_len = theirs_len;
  if (mine_len > cap) return 0;
  memcpy(out, mine, mine_len);
  return mine_len;
}
static void bare_picks_and_select(void) {
  static ring a_to_b, b_to_a;
  static player pa, pb;
  static const uint8_t HOVER[8] = {0, 0, 0, 9, 0, 0, 1, 44}, LATE[8] = {0, 0, 0, 5, 0, 0, 1, 44};
  end ea = {&b_to_a, &a_to_b, &pa}, eb = {&a_to_b, &b_to_a, &pb};
  omc_link la = {&ea, link_send, link_read, link_done}, lb = {&eb, link_send, link_read, link_done};
  const char* ta = "OMC_SECRET=000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n"
                   "OMC_TICKET_ID=6d61746368\nOMC_MACHINE=0\n";
  const char* tb = "OMC_SECRET=000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n"
                   "OMC_TICKET_ID=6d61746368\nOMC_MACHINE=1\n";
  omc_drv_config c;
  omc_drv_host h;
  omc_drv *a, *b;
  omc_drv_status st;
  uint8_t got[64];
  uint64_t next = omc_now_us(), deadline = next + 20000000u;
  int on_a = 1, on_b = 1, saw_hover = 0, final = -1, steps = 0;
  memset(&pa, 0, sizeof pa), memset(&pb, 0, sizeof pb);
  memset(&a_to_b, 0, sizeof a_to_b), memset(&b_to_a, 0, sizeof b_to_a);
  pa.bot = 1, pb.bot = 2, bare_ready = 0, bare_theirs_len = 0;
  memset(&c, 0, sizeof c), memset(&h, 0, sizeof h);
  c.size = sizeof c, h.size = sizeof h;
  c.profile = TOY_PROFILE, c.build = "test", c.pad_bytes = TOY_BYTES, c.first_frame = TOY_FIRST;
  c.hash_every = TOY_EVERY, c.max_prediction = 8, c.check = toy_check, c.picks_seats_at = 1; /* byte 0: 0 → 1 */
  h.picks = bare_picks, h.setup = bare_setup, h.load = load, h.hash = hash, h.over = over, h.run = run;
  h.save = save, h.restore = restore, h.note = note, h.data_dir = data_dir;
  h.ctx = &pa, a = omc_drv_new(&c, &h, NULL);
  h.ctx = &pb, b = omc_drv_new(&c, &h, NULL);
  CHECK(a && b);
  if (!a || !b) return;
  CHECK(omc_drv_select(b, HOVER, 8) == 1); /* not connected yet */
  CHECK(omc_drv_their_pick(a, got, sizeof got, &final) == 0 && final == 0);
  CHECK(!omc_drv_link(a, &la) && !omc_drv_link(b, &lb));
  CHECK(!omc_drv_ticket(a, ta, strlen(ta)) && !omc_drv_ticket(b, tb, strlen(tb)));
  while ((on_a || on_b) && omc_now_us() < deadline) {
    uint8_t pad_a[TOY_BYTES], pad_b[TOY_BYTES];
    size_t n;
    while (omc_now_us() < next) omc_drv_poll(a), omc_drv_poll(b);
    next += 16683, steps++;
    toy_bot(&pa.bot, pad_a), toy_bot(&pb.bot, pad_b);
    omc_drv_select(b, saw_hover ? LATE : HOVER, 8); /* the guest hovers, and keeps sending after it commits */
    if (on_a) on_a = omc_drv_frame(a, pad_a)->active;
    if (on_b) on_b = omc_drv_frame(b, pad_b)->active;
    n = omc_drv_their_pick(a, got, sizeof got, &final);
    if (!saw_hover && n == 8 && !memcmp(got, HOVER, 8) && !final) saw_hover = 1, bare_ready = 1;
    if (saw_hover && final == 1) CHECK(n == 8 && !memcmp(got, SETUP, 8)); /* the PROPOSAL stays */
  }
  CHECK(!on_a && !on_b);
  CHECK(saw_hover);
  CHECK(bare_theirs_len == 8 && !memcmp(bare_theirs, SETUP, 8)); /* bare, exactly as the guest's build gave it */
  CHECK(!strcmp(pa.connected, "Connected to test") && !strcmp(pb.connected, "Connected to test")); /* their build */
  CHECK(!strcmp(pa.over, "Match over") && !strcmp(pb.over, "Match over"));
  omc_drv_get_status(a, &st);
  CHECK(!strcmp(st.state, "idle"));
  CHECK(omc_drv_their_pick(a, got, sizeof got, &final) == 0); /* gone with the match */
  omc_drv_free(a), omc_drv_free(b);
  if (failed) printf("bare: hover %d theirs %zu over '%s' / '%s' after %d frames\n", saw_hover, bare_theirs_len,
                     pa.over, pb.over, steps);
}

/* Both sides send their committed pick as their player locks in, the host too: a guest's stage screen waits
 * for the host's (Orca's HoldForPicks), and it hears it in an earlier update than the host's SETUP, whichever
 * player locks in first. Both picks formats: bare (picks_seats_at) and [seats][picks]. */
static int lock_at[2]; /* the frame each side's player locks in */
static int lock_frame;
static player *lock_pa, *lock_pb;
static size_t lock_picks(void* ctx, uint8_t* out, size_t cap) {
  return lock_frame >= lock_at[ctx == lock_pa ? 0 : 1] ? picks(ctx, out, cap) : 0;
}
static void host_proposes(int host_first, uint8_t seats_at) {
  static ring a_to_b, b_to_a;
  static player pa, pb;
  end ea = {&b_to_a, &a_to_b, &pa}, eb = {&a_to_b, &b_to_a, &pb};
  omc_link la = {&ea, link_send, link_read, link_done}, lb = {&eb, link_send, link_read, link_done};
  const char* ta = "OMC_SECRET=000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n"
                   "OMC_TICKET_ID=6d61746368\nOMC_MACHINE=0\n";
  const char* tb = "OMC_SECRET=000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\n"
                   "OMC_TICKET_ID=6d61746368\nOMC_MACHINE=1\n";
  omc_drv_config c;
  omc_drv_host h;
  omc_drv *a, *b;
  uint8_t got[64];
  uint64_t next = omc_now_us(), deadline = next + 20000000u;
  int on_a = 1, on_b = 1, final = 0, heard = -1, loaded = -1;
  memset(&pa, 0, sizeof pa), memset(&pb, 0, sizeof pb);
  memset(&a_to_b, 0, sizeof a_to_b), memset(&b_to_a, 0, sizeof b_to_a);
  pa.bot = 1, pb.bot = 2, lock_pa = &pa, lock_pb = &pb, lock_frame = 0;
  lock_at[0] = host_first ? 10 : 70, lock_at[1] = host_first ? 70 : 10;
  memset(&c, 0, sizeof c), memset(&h, 0, sizeof h);
  c.size = sizeof c, h.size = sizeof h;
  c.profile = TOY_PROFILE, c.build = "test", c.pad_bytes = TOY_BYTES, c.first_frame = TOY_FIRST;
  c.hash_every = TOY_EVERY, c.max_prediction = 8, c.check = toy_check, c.picks_seats_at = seats_at;
  h.picks = lock_picks, h.load = load, h.hash = hash, h.over = over, h.run = run;
  h.save = save, h.restore = restore, h.note = note, h.data_dir = data_dir;
  h.ctx = &pa, a = omc_drv_new(&c, &h, NULL);
  h.ctx = &pb, b = omc_drv_new(&c, &h, NULL);
  CHECK(a && b);
  if (!a || !b) return;
  CHECK(!omc_drv_link(a, &la) && !omc_drv_link(b, &lb));
  CHECK(!omc_drv_ticket(a, ta, strlen(ta)) && !omc_drv_ticket(b, tb, strlen(tb)));
  while ((on_a || on_b) && omc_now_us() < deadline) {
    uint8_t pad_a[TOY_BYTES], pad_b[TOY_BYTES];
    size_t n;
    while (omc_now_us() < next) omc_drv_poll(a), omc_drv_poll(b);
    next += 16683, lock_frame++;
    toy_bot(&pa.bot, pad_a), toy_bot(&pb.bot, pad_b);
    if (on_a) on_a = omc_drv_frame(a, pad_a)->active;
    if (on_b) on_b = omc_drv_frame(b, pad_b)->active;
    n = omc_drv_their_pick(b, got, sizeof got, &final); /* the guest: the host's committed pick */
    if (heard < 0 && final == 1 && n == 8 && !memcmp(got, SETUP, 8)) heard = lock_frame;
    if (loaded < 0 && pb.game.end) loaded = lock_frame; /* the host's SETUP, loaded */
  }
  CHECK(!on_a && !on_b);
  CHECK(!strcmp(pa.over, "Match over") && !strcmp(pb.over, "Match over"));
  CHECK(heard >= 0 && loaded > heard); /* in an earlier update than the SETUP */
  if (host_first) CHECK(heard >= 0 && heard < lock_at[1]); /* before the guest's player locked in */
  if (failed) printf("host proposes (%s first, seats_at %u): heard %d loaded %d over '%s' / '%s'\n",
                     host_first ? "host" : "guest", seats_at, heard, loaded, pa.over, pb.over);
  omc_drv_free(a), omc_drv_free(b);
}

/* Orca's DelayForOneWay: frames one way, rounded up, 1 to 8. */
static void delay_for_one_way(void) {
  CHECK(omc_drv_delay_for_one_way(0, 16683) == 1);
  CHECK(omc_drv_delay_for_one_way(12512, 16683) == 1); /* 0.75 frame + 0.25: exactly 1 */
  CHECK(omc_drv_delay_for_one_way(12513, 16683) == 2);
  CHECK(omc_drv_delay_for_one_way(16683, 16683) == 2);
  CHECK(omc_drv_delay_for_one_way(30000, 16667) == 3); /* 60 Hz */
  CHECK(omc_drv_delay_for_one_way(60000, 16667) == 4);
  CHECK(omc_drv_delay_for_one_way(50000, 16683) == 4);
  CHECK(omc_drv_delay_for_one_way(40000, 0) == 3); /* no frame time: 59.94 Hz */
  CHECK(omc_drv_delay_for_one_way(1000000, 16683) == 6); /* capped */
  CHECK(omc_drv_delay_for_one_way(0xffffffffu, 16683) == 6);
}

static void long_line(void) {
  player p;
  omc_drv* d;
  static char t[8192];
  memset(&p, 0, sizeof p);
  d = make(&p, sizeof(omc_drv_config));
  memset(t, 'a', sizeof t), memcpy(t, "OMC_VOUCHER=", 12), t[sizeof t - 1] = 0;
  CHECK(d && omc_drv_ticket(d, t, strlen(t)) != 0); /* refused whole, not half read */
  CHECK(p.calls_besides_picks == 0);
  omc_drv_free(d);
}

/* omc_launch_ticket_read: the same ticket text, for a game on its own session. */
static void launch_ticket(void) {
  static char t[8192], seat[4096], many[4096];
  static omc_launch_ticket k;
  uint8_t voucher[100];
  size_t i, n = 0;
  int zero = 1;
  for (i = 0; i < sizeof voucher; i++) voucher[i] = (uint8_t)(i * 3 + 5);
  handed(seat, sizeof seat, voucher, sizeof voucher);
  snprintf(t, sizeof t,
           "OMC_SECRET=000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\r\n"
           "NOT_OURS=whatever\nOMC_MACHINE=0\nOMC_SEATS=2\nOMC_MODE=1v1\nOMC_FINGERPRINT=" FP_A "\n"
           "OMC_EQUIV=" FP_A "," FP_B "\nOMC_PLAYER_NAME=Ada\nOMC_PEERS=203.0.113.9:7400,,10.0.0.2:7401\n"
           "OMC_RELAY=relay.example:7400\nOMC_TICKET_ID=6d61746368\nOMC_RELAY_KEY=0102030405060708\n"
           "OMC_UDP_PORT=7777\n%s",
           seat);
  CHECK(!omc_launch_ticket_read(t, strlen(t), TOY_PROFILE, &k));
  CHECK(k.secret_len == 32 && k.secret[0] == 0 && k.secret[31] == 0x1f);
  CHECK(k.host == 1 && k.seats == 2 && k.udp_port == 7777 && !strcmp(k.mode, "1v1"));
  CHECK(k.has_fingerprint && k.fingerprint[0] == 0xaa && k.fingerprint[1] == 0);
  CHECK(k.n_equiv == 2 && k.equiv_list[1][0] == 0xbb && !strcmp(k.equiv, FP_A "," FP_B));
  CHECK(!strcmp(k.player_name, "Ada"));
  CHECK(k.has_identity && k.identity.n_seats == 1 && k.voucher_len == sizeof voucher);
  CHECK(k.identity.seats[0].n_vouchers == 1 && k.identity.seats[0].voucher[0] == k.voucher &&
        !memcmp(k.voucher, voucher, sizeof voucher));
  CHECK(k.n_peers == 2 && !strcmp(k.peers[0], "203.0.113.9:7400") && !strcmp(k.peers[1], "10.0.0.2:7401"));
  CHECK(!strcmp(k.relay, "relay.example:7400") && k.ticket_id_len == 5 && !memcmp(k.ticket_id, "match", 5));
  CHECK(k.relay_key_len == 8 && k.relay_key[7] == 8);
  omc_launch_ticket_clear(&k);
  for (i = 0; i < sizeof k; i++) zero &= ((const uint8_t*)&k)[i] == 0;
  CHECK(zero); /* the secret and keys are gone */

  /* the guest; no identity for another profile; a group that doesn't parse reads as none */
  snprintf(t, sizeof t, "OMC_SECRET=00010203040506070809\nOMC_MACHINE=1\nOMC_EQUIV=" FP_B "," FP_A "\n%s", seat);
  CHECK(!omc_launch_ticket_read(t, strlen(t), "other@0", &k));
  CHECK(!k.host && !k.seats && !k.has_identity && !k.n_equiv && !k.equiv[0] && !k.has_fingerprint);
  CHECK(k.secret_len == 10 && !k.player_name[0] && !k.n_peers && !k.relay[0]);
  omc_launch_ticket_clear(&k);

  /* refused whole: no secret, a short one, a line too long, too many lines */
  CHECK(omc_launch_ticket_read("OMC_MACHINE=0\n", 14, TOY_PROFILE, &k) && !k.secret_len);
  CHECK(omc_launch_ticket_read("OMC_SECRET=0001\n", 16, TOY_PROFILE, &k));
  memset(t, 'a', sizeof t), memcpy(t, "OMC_SECRET=00010203040506070809\nOMC_VOUCHER=", 44), t[sizeof t - 1] = 0;
  CHECK(omc_launch_ticket_read(t, strlen(t), TOY_PROFILE, &k) && !k.secret_len && !k.secret[0]);
  n = (size_t)snprintf(many, sizeof many, "OMC_SECRET=00010203040506070809\n");
  for (i = 0; i < 24; i++) n += (size_t)snprintf(many + n, sizeof many - n, "OMC_X%u=1\n", (unsigned)i);
  CHECK(omc_launch_ticket_read(many, n, TOY_PROFILE, &k));
  CHECK(omc_launch_ticket_read(NULL, 0, TOY_PROFILE, &k) && omc_launch_ticket_read(t, 1, TOY_PROFILE, NULL));
}

static void set_env(const char* name, const char* v) {
#ifdef _WIN32
  _putenv_s(name, v);
#else
  if (*v) setenv(name, v, 1);
  else unsetenv(name);
#endif
}

/* Compare whole HELLO datagrams including their authentication tags. The
 * reference session never asks for a test end, as before field 20. */
static void test_hello(void) {
  static const struct { const char *gate, *value; uint32_t expected; } cases[] = {
    {"", "", 0}, {"", "", 0}, {"1", "", 0}, {"", "300", 0}, {"0", "300", 0},
    {"1", "0", 0}, {"1", "119", 0}, {"1", " 300", 0}, {"1", "300x", 0},
    {"1", "2147483648", 0}, {"1", "300", 300}, {"1", "120", 120}
  };
  static ring inbox[2];
  player p[2] = {0};
  end ends[2] = {{inbox, inbox + 1, p}, {inbox + 1, inbox, p + 1}};
  uint8_t fp[32] = {1}, reference[OMC_PACKET];
  size_t len = 0, i;
  for (i = 0; i < sizeof cases / sizeof *cases; ++i) {
    omc_config c = {0};
    omc_session* s;
    int n;
    set_env("ORCA_TEST_COMMANDS", cases[i].gate);
    set_env("ORCA_TEST_END_AT_FRAME", cases[i].value);
    c.struct_size = sizeof c, c.profile = TOY_PROFILE, c.build = "test", c.host = 1;
    c.first_frame = TOY_FIRST, c.hash_every = 30, c.frame_us = 16683, c.input_bytes = 4;
    c.secret = "test hello", c.secret_len = 10, c.send = link_send, c.ctx = ends;
    s = omc_session_new(&c);
    CHECK(s && !omc_offer_mode(s, "1v1", fp));
    omc_session_offer_suggestions(s);
    if (i) omc_session_offer_test_end(s);
    inbox[1].head = 0;
    omc_update(s, 1000000, &n);
    CHECK(inbox[1].head && inbox[1].data[0][5] == 1);
    if (!i) {
      len = inbox[1].len[0];
      memcpy(reference, inbox[1].data[0], len);
    } else if (!cases[i].expected) {
      CHECK(inbox[1].len[0] == len && !memcmp(reference, inbox[1].data[0], len));
    } else {
      const uint8_t* field = inbox[1].data[0] + len - 8;
      CHECK(inbox[1].len[0] == len + 9 && *field == 20 && get32(field + 1) == 4);
      CHECK(get32(field + 5) == cases[i].expected);
    }
    omc_session_free(s);
  }
}

#define FP_C "cc0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"

/* Play `in` back through a driver, as a build that runs frames itself (run) or follows the plan (a kit),
 * started by omc_drv_replay or by $OMC_REPLAY; then judge it as `omc kit` does (C2, C3, proof, last frame). */
static void play_back(const char* in, const char* out, int plan) {
  static player p;
  static const uint8_t fp[32] = {0xcc, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
                                 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31};
  omc_drv_config c;
  omc_drv_host h;
  omc_drv_status st;
  omc_drv* d;
  omc_record *a, *b;
  omc_compare k;
  const omc_drv_plan* pl;
  uint32_t fa, na, fb, nb, pf, pn, last = 0;
  int i, guard, frames = 0, cols = 0;
  char was[16] = "";
  memset(&p, 0, sizeof p), memset(&c, 0, sizeof c), memset(&h, 0, sizeof h);
  p.barrier_wait = 20; /* the game reaches its start a little later */
  c.size = sizeof c, h.size = sizeof h;
  c.profile = TOY_PROFILE, c.build = "replayer", c.pad_bytes = TOY_BYTES, c.first_frame = TOY_FIRST;
  c.hash_every = TOY_EVERY, c.fingerprint = fp;
  h.ctx = &p, h.load = load, h.hash = hash, h.over = over, h.note = note, h.data_dir = "";
  h.barrier = barrier, h.start = start, h.proof = proof;
  if (!plan) h.run = run;
  set_env("OMC_OUT", out), set_env("OMC_PROOF", "1");
  remove(out);
  if (plan) set_env("OMC_REPLAY", in);
  d = omc_drv_new(&c, &h, NULL);
  set_env("OMC_REPLAY", "");
  CHECK(d != NULL);
  if (!d) return;
  if (!plan) CHECK(!omc_drv_replay(d, in, 0));
  for (guard = 0; guard < 100000; guard++) {
    pl = omc_drv_frame(d, NULL);
    omc_drv_get_status(d, &st);
    if (strcmp(st.state, was)) snprintf(was, sizeof was, "%s", st.state), p.states++;
    for (i = 0; i < pl->n; i++) { /* a kit's frames: run each, then the boundary */
      CHECK(pl->load < 0 && !pl->run[i].rolling_back && pl->run[i].frame == TOY_FIRST + (uint32_t)frames);
      toy_run(&p.game, pl->run[i].inputs), frames++;
      omc_drv_after(d, pl->run[i].frame);
    }
    if (!pl->active) break;
  }
  omc_drv_get_status(d, &st);
  CHECK(!strcmp(st.state, "over") && st.ports == 3 && !st.host);
  CHECK(p.states == 3); /* loading, playing, over */
  CHECK(!strcmp(p.over, "The record ended") && !strcmp(p.record, out));
  CHECK(p.started_from == 9); /* the recorded start values went in */
  CHECK(!omc_drv_frame(d, NULL)->active);
  omc_drv_free(d);
  set_env("OMC_OUT", ""), set_env("OMC_PROOF", "");

  a = omc_record_load_file(in), b = omc_record_load_file(out);
  CHECK(a && b);
  if (!a || !b) return;
  memset(&k, 0, sizeof k);
  CHECK(!omc_record_compare(a, b, &k));
  CHECK(k.start_l1 == 0 && !k.hash_mismatch && !k.proof_mismatch);                    /* C2 */
  CHECK(k.compared_hashes == omc_record_hash_count(a) && k.compared_hashes >= 10);     /* C3 */
  CHECK(!omc_record_inputs(a, &fa, &na, NULL, NULL, NULL) && !omc_record_inputs(b, &fb, &nb, NULL, NULL, NULL));
  CHECK(fa == fb && na == nb && na > 290);                                              /* to its last frame */
  if (plan) CHECK(frames == (int)na);
  CHECK(omc_record_input_hash(a, fa + na - 1) == omc_record_input_hash(b, fb + nb - 1));
  omc_record_hash_at(b, omc_record_hash_count(b) - 1, &last, NULL);
  CHECK(last <= fb + nb - 1);
  CHECK(omc_record_get(b, "fingerprint") && !strcmp(omc_record_get(b, "fingerprint"), FP_C));
  CHECK(!strcmp(omc_record_get(b, "build"), "replayer") && !strcmp(omc_record_get(b, "profile"), TOY_PROFILE));
  CHECK(!omc_record_get(a, "no_pause") == !omc_record_get(b, "no_pause"));
  { /* the replay's proof rows: every frame, two columns, equal to the live match's */
    size_t sl;
    const uint8_t* s = omc_record_setup(b, &sl);
    CHECK(!omc_record_proof_info(b, &pf, &pn, &cols, NULL) && pf == fb && pn == nb && cols == 2);
    CHECK(k.compared_proof_frames == nb);
    CHECK(s && sl == 8 && s[1] == 9); /* the build's own start, as its barrier wrote it */
  }
  omc_record_free(a), omc_record_free(b);
  remove(out);
}

/* Record a match through two drivers (records and proof rows on), then play each side's record back. */
static void replay(void) {
  char host[1024], guest[1024];
  data_dir = ".", set_env("OMC_PROOF", "1");
  ticket_and_link(1, 0);
  data_dir = "", set_env("OMC_PROOF", "");
  snprintf(host, sizeof host, "%s", last_host), snprintf(guest, sizeof guest, "%s", last_guest);
  CHECK(host[0] && guest[0]);
  if (!host[0] || !guest[0]) return;
  {
    omc_record* r = omc_record_load_file(host);
    uint32_t pf, pn;
    CHECK(r && !omc_record_proof_info(r, &pf, &pn, NULL, NULL) && pn > 290); /* the live match's proof rows */
    CHECK(!omc_record_set(r, "no_pause", "1") && !remove(host) && !omc_record_save_file(r, host)); /* kept by its replay */
    omc_record_free(r);
  }
  play_back(host, "replay-run.omr", 0);
  play_back(guest, "replay-plan.omr", 1);
  { /* refused: not a record */
    player p;
    omc_drv* d;
    memset(&p, 0, sizeof p);
    d = make(&p, sizeof(omc_drv_config));
    CHECK(d && omc_drv_replay(d, "no-such-record.omr", 0) != 0);
    omc_drv_free(d);
  }
  remove(host), remove(guest);
}

/* A refused ticket keeps the link for the next match; omc_drv_unlink lets it go (done once, now). */
static void unlink_refused(void) {
  static ring r1, r2;
  static player p;
  end e = {&r1, &r2, &p};
  omc_link l = {&e, link_send, link_read, link_done};
  omc_drv* d;
  memset(&p, 0, sizeof p);
  CHECK((d = make(&p, sizeof(omc_drv_config))) != NULL);
  if (!d) return;
  CHECK(!omc_drv_unlink(d)); /* none held */
  CHECK(!omc_drv_link(d, &l));
  CHECK(omc_drv_ticket(d, "OMC_SECRET=zz\n", 14) != 0 && p.done == 0); /* refused: still held */
  CHECK(!omc_drv_unlink(d) && p.done == 1);
  omc_drv_free(d);
  CHECK(p.done == 1); /* and not again */
}

/* Drive a signed match with virtual time, including the failure paths. Free
 * drains any outstanding upload, so all assertions below observe its ack. */
static void storage(const char* mode) {
  static player p[2];
  static ring inbox[2];
  omc_drv* d[2];
  uint8_t pad[TOY_BYTES] = {0};
  int i, frame, overflow = !strcmp(mode, "overflow");
  int broken = !strcmp(mode, "full") || !strcmp(mode, "no_link") || !strcmp(mode, "id_link");
  if (!strcmp(mode, "retention")) {
    CHECK(!omc_save_search_log("data", "")); /* trigger the configured cap */
    return;
  }
  if (!strcmp(mode, "full")) omc_test_evidence_io(OMC_IO_FULL);
  if (!strcmp(mode, "no_link")) omc_test_evidence_io(OMC_IO_NO_LINK);
  if (overflow) omc_test_evidence_io(OMC_IO_PAUSE);
  data_dir = "data";
  export_replays = !strcmp(mode, "replay_export");
  if (!start_drivers(d, p, inbox, 1, 1, 0)) return;
  if (overflow) {
    for (i = 0; i < 100; i++) {
      char line[64];
      snprintf(line, sizeof line, "search retry=%d\n", i);
      omc_session_search_log(omc_drv_session(d[0]), line);
    }
    strcpy(p[0].expected, "data/Matches/6d61746368/host/match.receipt");
    strcpy(p[1].expected, "data/Matches/6d61746368/guest/match.receipt");
  }
  for (frame = 0; frame < 800 && (!p[0].over[0] || !p[1].over[0]); frame++)
    for (i = 0; i < 2; i++) {
      p[i].clock_us = 1000000 + frame * 16683;
      omc_drv_frame(d[i], pad);
    }
  for (i = 0; i < 2; i++) {
    omc_receipt r;
    omc_drv_free(d[i]);
    CHECK(!strcmp(p[i].over, "Match over"));
    CHECK(p[i].receipts == 1 && !omc_receipt_read(&r, p[i].receipt_bytes, p[i].receipt_len));
    CHECK(r.kind == OMC_COMPLETE);
    CHECK(p[i].evidence_error == broken);
    if (!broken) check_receipt(&p[i]);
    if (overflow) CHECK(p[i].at_callback);
    if (broken) CHECK(!*p[i].local_receipt);
  }
}

int main(int argc, char** argv) {
  if (argc == 2 && !strcmp(argv[1], "--test-end")) {
    data_dir = "test-end-data";
    test_hello();
    set_env("ORCA_TEST_COMMANDS", "1");
    set_env("ORCA_TEST_END_AT_FRAME", "211");
    CHECK(input_timing(0, 211));
    set_env("ORCA_TEST_END_AT_FRAME", "210");
    CHECK(input_timing(0, 210));
    return failed;
  }
  if (argc == 2 && !strcmp(argv[1], "--input-timing")) {
    uint64_t before;
    data_dir = "input-timing-data";
    before = input_timing(0, TOY_FIRST + 299);
    CHECK(before && input_timing(1, TOY_FIRST + 299) == before);
    return failed;
  }
  if (argc == 2 && !strcmp(argv[1], "--leave")) {
    int i;
    data_dir = "leave-data";
    for (i = 0; i < 2; ++i) {
      orderly_exit("meeting", i);
      orderly_exit("choosing", i);
      orderly_exit("loading", i);
      orderly_exit("playing", i);
    }
    return failed;
  }
  if (argc == 3 && !strcmp(argv[1], "--storage")) {
    storage(argv[2]);
    return failed;
  }
  if (argc == 2 && !strcmp(argv[1], "--picks")) {
    /* Each build reads back its own journals, even when another suite is
     * trimming its evidence at the same time. */
    data_dir = "picks-data";
    pick_modes(0), pick_modes(1), pick_modes(2), pick_modes(3);
    return failed;
  }
  if (argc == 2 && !strcmp(argv[1], "--budget")) {
    budget_drivers(0);
    return failed;
  }
  if (argc == 2 && !strcmp(argv[1], "--pacing")) {
    budget_drivers(1);
    pacing_rate();
    return failed;
  }
  additive();
  first_contact(15000000, 0);
  first_contact(45000000, 0);
  first_contact(0, 0);
  first_contact(15000000, 1);
  first_contact(0, 1);
  {
    static player p;
    omc_drv* d;
    game_release = FP_A "x"; /* 65 bytes must never be truncated into another valid key */
    CHECK(!make(&p, sizeof(omc_drv_config)));
    game_release = NULL;
    set_env("OMC_ENGINE_RELEASE", "r3");
    set_env("OMC_FINGERPRINT", FP_A);
    d = make(&p, sizeof(omc_drv_config));
    set_env("OMC_ENGINE_RELEASE", "");
    set_env("OMC_FINGERPRINT", "");
    CHECK(d && !strcmp(omc_drv_engine_release(d), "r3") && !strcmp(omc_drv_fingerprint(d), FP_A));
    omc_drv_free(d);
  }
  abi();
  admission("casual", "r1", 1);
  admission("casual", "r2", 0);
  admission("friend", "r2", 0);
  admission("private", "", 0);
  admission(NULL, "r2", 0);
  admission(NULL, "r1", 1);
  ticket_and_link(0, 0);
  ticket_and_link(1, 0);
  ticket_and_link(0, 1);
  refused_mode("duo", "1v1"); /* the game's mode wins over the ticket's */
  refused_mode(NULL, "duo");  /* none of its own: the ticket's */
  game_refusal = toy_refusal;
  refused_mode("duo", "1v1"); /* the profile names the refused field (config.refusal) */
  delay_for_one_way();
  code_modes_meet("1v1-friends,1v1", sizeof(omc_drv_config), NULL, NULL, "1v1"); /* new host, old guest */
  code_modes_meet(NULL, sizeof(omc_drv_config), NULL, "1v1-friends,1v1", "1v1"); /* old host, new guest */
  code_modes_meet("1v1-friends,1v1", sizeof(omc_drv_config), NULL, "1v1-friends,1v1", "1v1-friends");
  code_modes_meet("1v1,1v1-friends", sizeof(omc_drv_config), NULL, "1v1-friends,1v1", "1v1"); /* the host's order */
  code_modes_meet(NULL, sizeof(omc_drv_config), "1v1-friends,1v1", "1v1-friends,1v1", "1v1-friends"); /* a mode list */
  code_modes_meet("1v1-friends,1v1", (uint32_t)offsetof(omc_drv_config, code_modes), NULL, "1v1-friends,1v1", "1v1");
  ticket_modes_meet("", "arena"); /* no queue name: use the only declared modes */
  ticket_modes_meet("friend", "1v1-friends"); /* a friend's room, a page room, an invite, a room code */
  ticket_modes_meet("room", "1v1-friends");
  ticket_modes_meet("invite", "1v1-friends");
  ticket_modes_meet("private", "1v1-friends");
  ticket_modes_meet("casual", "1v1"); /* the queue: config.mode alone */
  ticket_modes_meet("ranked", "1v1");
  /* The menu's Direct and rooms play 1v1's fixed rules, never the host's own. Who joins says only "room". */
  ticket_modes_meet("direct", "1v1");
  ticket_modes_pair("create_room", "room", "1v1");
  ticket_modes_pair("room", "create_room", "1v1");
  unlink_refused();
  bare_picks_and_select();
  host_proposes(1, 1), host_proposes(0, 1); /* both lock orders, bare picks */
  host_proposes(1, 0), host_proposes(0, 0); /* and [seats][picks] */
  long_line();
  launch_ticket();
  replay();
  printf(failed ? "driver: FAILED\n" : "driver: ok\n");
  return failed;
}
#endif
