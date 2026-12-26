/* Hazards on stage 31, Brawl P+ mode "1v1": two sessions, each an old build (its check wants them off on every
 * stage, and it knows no feature bit), or a new one. No pair may refuse the other's setup or barrier.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "omc/brawl_pplus0.h"
#include "omc/record.h"
#include "omc/session.h"

static int failed;
#define CHECK(x) \
  do { \
    if (!(x)) failed++, printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); \
  } while (0)

enum { ON = 0, OFF = 0x20, BOX = 64 };

typedef struct seat {
  omc_session* s;
  struct seat* to;
  uint8_t box[BOX][1200], setup[OMC_BPP0_MAX_SETUP], start[OMC_BPP0_MAX_SETUP];
  size_t box_len[BOX], setup_len, start_len;
  int n, connected, left;
} seat;

static uint8_t hazards(const void* record, size_t len) {
  static omc_bpp0_setup s;
  CHECK(!omc_bpp0_setup_decode(&s, (const uint8_t*)record, len));
  return s.hazards_off;
}

/* omc_bpp0_check as it was before omc_bpp0_stage_hazards. */
static int old_check(const char* mode, const void* rec, size_t len, const void* setup, size_t setup_len, uint8_t ports) {
  int r = omc_bpp0_check(mode, rec, len, setup, setup_len, ports);
  return r ? r : hazards(rec, len) != OFF ? 11 : 0;
}

static void send_to(void* ctx, const void* p, size_t n) {
  seat* to = ((seat*)ctx)->to;
  if (to->n == BOX || n > sizeof to->box[0]) return;
  memcpy(to->box[to->n], p, n), to->box_len[to->n++] = n;
}

static void run(seat* d, uint64_t* now, int rounds) {
  int i, k, n;
  while (rounds--)
    for (*now += 16683, i = 0; i < 2; i++) {
      const omc_event* e;
      for (k = 0; k < d[i].n; k++) omc_receive(d[i].s, d[i].box[k], d[i].box_len[k], *now);
      d[i].n = 0;
      for (e = omc_update(d[i].s, *now, &n); n--; e++)
        switch (e->type) {
          case OMC_CONNECTED: d[i].connected = 1; break;
          case OMC_SETUP: memcpy(d[i].setup, e->data, d[i].setup_len = e->len); break;
          case OMC_LEFT: case OMC_REJECTED: d[i].left = 1; break;
          default: break;
        }
    }
}

/* What a host writes, at the setup and again at the barrier. */
static size_t host_setup(const omc_session* s, const omc_bpp0_setup* from, uint16_t stage, uint8_t* out) {
  static omc_bpp0_setup x;
  x = *from;
  omc_bpp0_rules(&x);
  x.init_block[0x12] = (uint8_t)(stage >> 8), x.init_block[0x13] = (uint8_t)stage;
  if (omc_stage_hazards(s)) omc_bpp0_stage_hazards(&x);
  return omc_bpp0_setup_encode(&x, out, OMC_BPP0_MAX_SETUP);
}

static void pair(const omc_bpp0_setup* from, int host_new, int guest_new, uint16_t stage, int memory_offers) {
  static seat d[2];
  static const uint8_t secret[16] = {1, 2, 3}, fp[32] = {4};
  static uint8_t rec[OMC_BPP0_MAX_SETUP];
  const uint8_t want = host_new && guest_new && stage == 31 ? ON : OFF;
  uint64_t now = 1000000;
  size_t len;
  int i;
  memset(d, 0, sizeof d);
  for (i = 0; i < 2; i++) {
    omc_config c = {0};
    int is_new = i ? guest_new : host_new;
    c.struct_size = sizeof c, c.host = !i, c.profile = OMC_BPP0_PROFILE, c.build = "test";
    c.secret = secret, c.secret_len = sizeof secret, c.engine_release = "1", c.input_bytes = OMC_BPP0_PAD_BYTES;
    c.first_frame = OMC_BPP0_START_FRAME, c.frame_us = 16683, c.hash_every = OMC_BPP0_EVERY;
    c.send = send_to, c.ctx = &d[i], c.check = is_new ? omc_bpp0_check : old_check, c.clean = omc_bpp0_clean;
    d[i].to = &d[!i], d[i].s = omc_session_new(&c);
    CHECK(d[i].s && !omc_offer_mode(d[i].s, OMC_BPP0_1V1, fp));
    if (is_new) CHECK(!omc_offer_stage_hazards(d[i].s));
    if (memory_offers & (1 << i)) CHECK(!omc_offer_start_memory(d[i].s));
    CHECK(!omc_start_memory(d[i].s));
    CHECK(!omc_stage_hazards(d[i].s));
  }
  run(d, &now, 30);
  for (i = 0; i < 2; i++) {
    CHECK(d[i].connected && !d[i].left);
    CHECK(!omc_stage_hazards(d[i].s) == !(host_new && guest_new));
    CHECK(omc_start_memory(d[i].s) == (memory_offers == 3));
    CHECK(omc_offer_start_memory(d[i].s) == 1);
    CHECK(omc_offer_stage_hazards(d[i].s) == 1); /* too late */
  }
  len = host_setup(d[0].s, from, stage, rec);
  CHECK(len && hazards(rec, len) == want);
  CHECK(!omc_setup(d[0].s, rec, len, 1, 2));
  run(d, &now, 30);
  CHECK(!d[0].left && !d[1].left);
  CHECK(d[1].setup_len == len && !memcmp(d[1].setup, rec, len)); /* the guest loads the host's value */
  /* A pre-128 build may offer hazards. Its barrier stays byte-for-byte
   * unchanged even when the other build offers the new bit. */
  if (omc_start_memory(d[0].s)) {
    static omc_bpp0_setup barrier;
    CHECK(!omc_bpp0_setup_decode(&barrier, rec, len));
    CHECK(!omc_bpp0_add_value(barrier.start, &barrier.n_start, OMC_BPP0_START_MEMORY, 1));
    len = omc_bpp0_setup_encode(&barrier, rec, sizeof rec);
  }
  CHECK(!omc_barrier(d[0].s, rec, len));
  run(d, &now, 30);
  CHECK(!d[0].left && !d[1].left);
  for (i = 0; i < 2; i++) {
    size_t n;
    const uint8_t* p = omc_record_setup(omc_session_record(d[i].s), &n);
    static omc_bpp0_setup replay;
    CHECK(p && n == len && !memcmp(p, rec, n));
    CHECK(p && !omc_bpp0_setup_decode(&replay, p, n));
    CHECK(omc_bpp0_start_memory(&replay) == (memory_offers == 3));
    if (memory_offers != 3) CHECK(n == d[1].setup_len && !memcmp(p, d[1].setup, n));
    omc_session_free(d[i].s);
  }
}

int main(int argc, char** argv) {
  static omc_bpp0_setup from, x;
  static uint8_t on[OMC_BPP0_MAX_SETUP], off[OMC_BPP0_MAX_SETUP];
  omc_record* r = argc == 2 ? omc_record_load_file(argv[1]) : NULL;
  size_t len = 0, n_on, n_off;
  const uint8_t* p = r ? omc_record_setup(r, &len) : NULL;
  int host, guest, stage;
  if (!p || omc_bpp0_setup_decode(&from, p, len)) return printf("no setup\n"), 1;
  for (host = 0; host < 2; host++)
    for (guest = 0; guest < 2; guest++) {
      pair(&from, host, guest, 31, host + 2 * guest);
      pair(&from, host, guest, 1, 0);
      pair(&from, host, guest, 287, 0);
    }
  pair(&from, 1, 1, 31, 1);
  pair(&from, 1, 1, 31, 2);

  /* The check: both values on stage 31 (replays of both kinds), only "off" on every other stage. */
  for (stage = 0; stage < 0x200; stage++) {
    x = from, omc_bpp0_rules(&x);
    x.init_block[0x12] = (uint8_t)(stage >> 8), x.init_block[0x13] = (uint8_t)stage;
    CHECK(x.hazards_off == OFF);
    n_off = omc_bpp0_setup_encode(&x, off, sizeof off);
    CHECK(!omc_bpp0_check(OMC_BPP0_1V1, off, n_off, NULL, 0, 3));
    omc_bpp0_stage_hazards(&x);
    CHECK(x.hazards_off == (stage == 31 ? ON : OFF));
    x.hazards_off = ON, n_on = omc_bpp0_setup_encode(&x, on, sizeof on);
    CHECK(omc_bpp0_check(OMC_BPP0_1V1, on, n_on, NULL, 0, 3) == (stage == 31 ? 0 : 11));
    CHECK(omc_bpp0_check(OMC_BPP0_1V1, on, n_on, off, n_off, 3) == 11); /* the barrier can't change it */
    CHECK(omc_bpp0_check(OMC_BPP0_1V1, off, n_off, on, n_on, 3) == 11);
    x.hazards_off = 0x10, n_on = omc_bpp0_setup_encode(&x, on, sizeof on);
    CHECK(omc_bpp0_check(OMC_BPP0_1V1, on, n_on, NULL, 0, 3) == 11);
  }
  omc_record_free(r);
  printf(failed ? "%d failed\n" : "all passed\n", failed);
  return failed != 0;
}
