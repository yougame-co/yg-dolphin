/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/bytes.h"
#include "omc/brawl_pplus0.h"
#include "omc/fingerprint.h"
#include "omc/hash.h"
#include "omc/record.h"
#include "omc/udp.h"

static int fails;
#define CHECK(x) \
  do { \
    if (!(x)) fails++, printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); \
  } while (0)

static uint32_t rnd_state = 1;
static uint32_t rnd(void) { /* same on every platform */
  rnd_state ^= rnd_state << 13, rnd_state ^= rnd_state >> 17, rnd_state ^= rnd_state << 5;
  return rnd_state;
}

static void hashes(void) {
  static const uint32_t t[4][5] = {{0, 0, 0x25A5B3E7, 0x474E2888, 0x2E8D2500},
                                   {1, 0, 0x3EB22F0D, 0x6BA9CF37, 0x7D4949B1},
                                   {0x12345678, 3, 0x5D71114B, 0x246272EB, 0xA27B7C76},
                                   {0xDEADBEEF, 1, 0x50F49A49, 0x094A624A, 0x4DB35489}};
  uint8_t h[32];
  int i;
  for (i = 0; i < 4; i++) {
    uint32_t o[3];
    omc_bpp0_match_seeds(t[i][0], t[i][1], o);
    CHECK(!memcmp(o, t[i] + 2, 12));
  }
  omc_sha256("abc", 3, h);
  CHECK(get32(h) == 0xba7816bf && get32(h + 28) == 0xf20015ad);
  omc_hmac_sha256("key", 3, "The quick brown fox jumps over the lazy dog", 43, h);
  CHECK(get32(h) == 0xf7bc83f4);
  CHECK(omc_xxh3("", 0) == 0x2D06800538D394C2ull);
}

static void packing(void) {
  static const uint8_t rows[3][4] = {{5, 0, 0, 5}, {5 ^ 0, 0, 6, 5}, {5, 0, 6, 5}};
  uint8_t o[64], back[3][4];
  /* deltas: 05 00 00 05 | 00 00 06 00 | 00 00 00 00 */
  size_t n = omc_pack(rows[0], 4, 4, 3, o, sizeof o);
  int i;
  CHECK(n && !omc_unpack(o, n, back[0], 4, 4, 3) && !memcmp(rows, back, 12));
  CHECK(omc_unpack(o, n - 1, back[0], 4, 4, 3) && omc_unpack(o, n, back[0], 4, 4, 2));
  for (i = 0; i < 2000; i++) {
    uint8_t a[600], b[600], p[700];
    size_t width = 1 + rnd() % 60, rowsn = 1 + rnd() % (600 / width), k;
    for (k = 0; k < sizeof a; k++) a[k] = rnd() % 3 ? 0 : (uint8_t)rnd();
    n = omc_pack(a, width, width, rowsn, p, omc_pack_bound(width, rowsn));
    CHECK(n && !omc_unpack(p, n, b, width, width, rowsn) && !memcmp(a, b, width * rowsn));
  }
}

static omc_record* sample(void) {
  static const uint8_t ports[2] = {0, 2};
  omc_record* r = omc_record_new();
  omc_proof_column cols[2] = {{"a", 4}, {"b", 2}};
  omc_result x = {0};
  uint32_t f;
  omc_record_set(r, "contract", "omc-0");
  omc_record_set(r, "profile", "toy@0");
  omc_record_set(r, "profile", OMC_BPP0_PROFILE);
  omc_record_set_setup(r, "setup", 5);
  omc_record_set_start_l1(r, 42);
  omc_record_input_format(r, 120, ports, 2, 64);
  omc_record_proof_format(r, 120, cols, 2);
  rnd_state = 7;
  for (f = 120; f < 720; f++) {
    uint8_t in[128] = {0}, row[6] = {0};
    in[3] = (uint8_t)(rnd() % 8 ? 0 : rnd()), in[70] = (uint8_t)(f / 20);
    put32(row, f);
    omc_record_add_input(r, f, in), omc_record_add_proof(r, f, row);
    if (f % 30 == 0) omc_record_add_hash(r, f, f * 77);
  }
  x.final_frame = 719, x.final_l1 = 9, x.input_hash = omc_record_input_hash(r, 719), x.n_ports = 2;
  x.ports[1].port = 2, x.ports[1].damage_bits = 0x42280000;
  omc_record_set_result(r, &x);
  return r;
}

static void records(void) {
  omc_record *a = sample(), *b;
  uint8_t *p, *q, in[128] = {1};
  size_t n, m, i;
  omc_compare c;
  omc_result x;
  CHECK(!omc_record_save(a, &p, &n));
  b = omc_record_load(p, n);
  CHECK(b && !omc_record_save(b, &q, &m) && m == n && !memcmp(p, q, n));
  if (!b) return;
  CHECK(!strcmp(omc_record_get(b, "profile"), OMC_BPP0_PROFILE) && !omc_record_get(b, "prof"));
  CHECK(!omc_record_result(b, &x) && x.ports[1].damage_bits == 0x42280000);
  CHECK(x.input_hash == omc_record_input_hash(b, 719));
  CHECK(!omc_record_compare(a, b, &c) && c.compared_hashes == 20 && c.compared_proof_frames == 600);
  omc_free(q);

  omc_record_add_hash(b, 300, 1);
  CHECK(omc_record_compare(a, b, &c) && c.hash_mismatch && c.first_bad_hash == 300);
  CHECK(!omc_record_add_proof(b, 200, "\0\0\0\310\0\1"));
  CHECK(omc_record_compare(a, b, &c) && c.first_bad_proof == 200 && !strcmp(c.first_bad_column, "b"));
  /* rollback: rewriting a frame drops what came after it; a gap is refused */
  CHECK(!omc_record_add_input(b, 500, in) && !omc_record_input(b, 501) && omc_record_input(b, 500)[0] == 1);
  CHECK(omc_record_add_input(b, 502, in) && omc_record_add_input(b, 119, in));
  omc_record_free(b);

  /* Any damage is refused, and none of it crashes (run this under ASan). */
  for (i = 0; i < n; i++) CHECK(!omc_record_load(p, i));
  for (i = 0; i < 20000; i++) {
    uint8_t* d = (uint8_t*)malloc(n);
    size_t at = rnd() % n, end;
    memcpy(d, p, n);
    d[at] ^= (uint8_t)(1 + rnd() % 255);
    b = omc_record_load(d, n);
    CHECK(!b);
    /* with the checksum made right again the parser itself is on trial */
    end = n - 16;
    put64(d + n - 8, omc_xxh3(d, end));
    omc_record_free(omc_record_load(d, n));
    free(d);
  }
  omc_free(p);
  omc_record_free(a);
}

#ifdef OMC_BPP0_RAM /* the P+ guest-memory readers live in omc-bpp0-ram (GPL); absent in an MIT-only build */
/* ---- a fake guest ---- */

static uint8_t* mem1;
static int rd(void* ctx, uint32_t a, void* out, uint32_t n) {
  uint32_t o = a >= 0x90000000u ? a - 0x90000000u + 0x1800000u : a - 0x80000000u;
  (void)ctx;
  if (a < 0x80000000u || (a >= 0x81800000u && a < 0x90000000u) || n > 0x5800000u || o > 0x5800000u - n) return 1;
  memcpy(out, mem1 + o, n);
  return 0;
}
static int wr(void* ctx, uint32_t a, const void* in, uint32_t n) {
  uint8_t t;
  if (!n || rd(ctx, a, &t, 1) || rd(ctx, a + n - 1, &t, 1)) return 1;
  memcpy(mem1 + (a >= 0x90000000u ? a - 0x90000000u + 0x1800000u : a - 0x80000000u), in, n);
  return 0;
}
static void g32(uint32_t a, uint32_t v) {
  uint8_t b[4];
  put32(b, v), wr(NULL, a, b, 4);
}
static void g8(uint32_t a, uint32_t v) {
  uint8_t b = (uint8_t)v;
  wr(NULL, a, &b, 1);
}

static void menu_line(uint32_t a, const char* text, uint32_t value) {
  g32(a, 0x00400100), g32(a + 4, 0x2000), g32(a + 8, value); /* size 0x40, type 1, text at 0x20 */
  wr(NULL, a + 0x20, text, (uint32_t)strlen(text) + 1);
}

static uint32_t read32(uint32_t addr) {
  uint8_t bytes[4] = {0};
  CHECK(!rd(NULL, addr, bytes, 4));
  return get32(bytes);
}

static void start_memory(void) {
  const uint32_t entry = 0x80494968, name = 0x80090000, pool = 0x80120000, sentinel = pool + 0x40;
  const uint32_t block = sentinel + 0x20, vars = 0x935F0000, hook = 0x80585540;
  const uint32_t scheduler = 0x80200000, task = 0x80201000, serial = 0x8059C668;
  static omc_bpp0_setup setup, replay;
  static uint8_t bytes[OMC_BPP0_MAX_SETUP];
  uint32_t used, i;
  size_t len;
  mem1 = (uint8_t*)calloc(1, 0x5800000);
  g32(entry, name), g32(entry + 4, pool), g32(entry + 8, 0xE0);
  wr(NULL, name, "Physics", 8);
  g32(pool + 0x20, sentinel), g32(sentinel + 8, block);
  g32(block, pool), g32(block + 4, 0x40), g32(block + 8, sentinel);
  g32(block + 0x40, pool), g32(block + 0x44, 0x40), g32(block + 0x60, 42);
  g32(0x805A0068, scheduler), g32(scheduler + 0x14, task);
  g32(scheduler + 0x130, task + 0x100), g32(task + 0x128, 0x7FFF0000);
  g32(0x8059FFAC, 0x80104000), g32(0x80B8A428, 0x80105000);
  g32(hook, 0x4BFFFF00), g32(hook - 0x100 + 60, 0x3C60935F);
  setup.start_frame = OMC_BPP0_START_FRAME;
  g32(vars + 4 * 0x880, 123);
  for (used = 0; used <= 1; ++used) {
    g32(block + 0x20, used), g32(vars, used), g32(vars + 4 * 0x880 - 4, used);
    g32(task + 0x28, used ? 0x10000 : 123);
    CHECK(!omc_bpp0_seed_to_ram(&setup, 1, OMC_BPP0_STAGE_START, rd, wr, NULL));
    CHECK(read32(serial) == 0x10000 && read32(task + 0x28) == (used ? 0x7FFF0001u : 123));
    CHECK(read32(task + 0x128) == 0x7FFF0000);
    for (i = 0; i < 0x20; i += 4) CHECK(read32(block + 0x20 + i) == 0xCCCCCCCC);
    CHECK(read32(block + 8) == sentinel && read32(block + 0x60) == 42);
    CHECK(!read32(vars) && !read32(vars + 4 * 0x880 - 4) && read32(vars + 4 * 0x880) == 123);

    /* Capture the host. A just-booted guest already has an attacker with that ID. */
    CHECK(!omc_bpp0_start_from_ram_ex(&setup, 1, rd, NULL));
    len = omc_bpp0_setup_encode(&setup, bytes, sizeof bytes);
    CHECK(len && !omc_bpp0_setup_decode(&replay, bytes, len) && omc_bpp0_start_memory(&replay) == 1);
    g32(task + 0x28, 0x10000), g32(serial, 7);
    CHECK(omc_bpp0_start_to_ram_ex(&replay, 0, rd, wr, NULL) && read32(serial) == 7);
    CHECK(!omc_bpp0_start_to_ram_ex(&replay, 1, rd, wr, NULL));
    CHECK(read32(serial) == 0x10001 && read32(task + 0x28) == 0x10000);
  }

  /* Legacy peer or unmarked recording: stale bytes, old ID and host counter untouched. */
  g32(block + 0x20, 5), g32(vars, 9);
  CHECK(!omc_bpp0_seed_to_ram(&setup, 0, OMC_BPP0_STAGE_START, rd, wr, NULL));
  CHECK(read32(task + 0x28) == 0x10000 && read32(block + 0x20) == 5 && read32(vars) == 9);
  CHECK(!omc_bpp0_start_from_ram(&setup, rd, NULL));
  len = omc_bpp0_setup_encode(&setup, bytes, sizeof bytes);
  CHECK(len && !omc_bpp0_setup_decode(&replay, bytes, len) && !omc_bpp0_start_memory(&replay));
  CHECK(!omc_bpp0_start_to_ram(&replay, rd, wr, NULL) && read32(serial) == 0x10000);
  CHECK(omc_bpp0_start_to_ram_ex(&replay, 1, rd, wr, NULL));

  /* Loop first. Stage construction may clear, but must never move a new ID. */
  CHECK(!omc_bpp0_seed_to_ram(&setup, 1, OMC_BPP0_LOOP_START, rd, wr, NULL));
  CHECK(read32(block + 0x20) == 5 && read32(vars) == 9);
  g32(task + 0x28, 0x10001), g32(serial, 0x10002);
  g32(hook, 0), g32(block + 8, block); /* unrecognized constructor and cyclic free list */
  CHECK(!omc_bpp0_seed_to_ram(&setup, 1, OMC_BPP0_STAGE_RESEED, rd, wr, NULL));
  CHECK(read32(block + 0x20) == 5 && read32(vars) == 9);
  g32(block + 8, block + 0x20);
  CHECK(!omc_bpp0_seed_to_ram(&setup, 1, OMC_BPP0_STAGE_RESEED, rd, wr, NULL));
  CHECK(read32(block + 0x20) == 5);
  g32(block + 8, sentinel), g32(block + 0x44, 0x44);
  CHECK(!omc_bpp0_seed_to_ram(&setup, 1, OMC_BPP0_STAGE_RESEED, rd, wr, NULL));
  CHECK(read32(block + 0x20) == 5);
  g32(block + 0x44, 0x40);
  CHECK(!omc_bpp0_seed_to_ram(&setup, 1, OMC_BPP0_STAGE_RESEED, rd, wr, NULL));
  CHECK(read32(block + 0x20) == 0xCCCCCCCC && read32(vars) == 9);
  CHECK(read32(task + 0x28) == 0x10001 && read32(serial) == 0x10002);
  free(mem1);
}

static void brawl(void) {
  const uint32_t G = 0x80100000, MM = 0x80101000, RULE = 0x80102000, E = 0x80110000;
  omc_bpp0_setup *s = (omc_bpp0_setup*)calloc(1, sizeof *s), *t = (omc_bpp0_setup*)calloc(1, sizeof *t);
  uint8_t *b = (uint8_t*)malloc(OMC_BPP0_MAX_SETUP), *d = (uint8_t*)malloc(OMC_BPP0_MAX_SETUP);
  uint8_t l1b[OMC_BPP0_L1_BYTES], row[OMC_BPP0_PROOF_BYTES];
  omc_bpp0_l1 l;
  size_t n, i;
  uint32_t width = 0;
  mem1 = (uint8_t*)calloc(1, 0x5800000);

  g32(0x805A00E0, G), g32(G + 8, MM), g32(G + 0x1C, 0x80103000);
  g32(MM + 0x20, 480 * 60);
  for (i = 0; i < 4; i++) g8(MM + 0x98 + (uint32_t)i * 0x5C + 1, i < 2 ? 0 : 3);
  menu_line(0x804E0100, "Zed:  %s", 5);
  menu_line(0x804E0200, "Autosave Replays:  %s", 1);
  menu_line(0x804E0300, "P1 Character Select: %s", 1);
  CHECK(!omc_bpp0_setup_from_ram(s, rd, NULL));
  CHECK(s->n_code_menu == 2 && s->ports[2].state == 3 && s->ports[0].team == 0xFF);

  g32(0x8059C668, 0x10000), g32(0x901812A4, 119), g32(0x901812B4, 500), g32(0x8059FFAC, 0x80104000);
  g32(0x805A00BC, 0x1234), g32(0x80104100, 77), g32(0x80B8A428, 0x80105000);
  for (i = 0; i < 4; i++) g32(0x80105000 + 0x1B4 + 4 * (uint32_t)i, 3 - (uint32_t)i);
  CHECK(!omc_bpp0_start_from_ram(s, rd, NULL) && s->n_start == 12);
  s->session_seed = 0x12345678, s->match_index = 3;
  g32(0x8059C668, 1), g32(0x805A00BC, 1);
  for (i = 0; i < 4; i++) g32(0x80105000 + 0x1B4 + 4 * (uint32_t)i, (uint32_t)i);
  CHECK(!omc_bpp0_start_to_ram(s, rd, wr, NULL));
  CHECK(get32(mem1 + 0x59C668) == 0x10000 && get32(mem1 + 0x5A00BC) == 0x1234);
  CHECK(get32(mem1 + 0x1051B4) == 3);
  s->start[5].name[0] = 'x'; /* no recorded random numbers: the match's seeds */
  CHECK(!omc_bpp0_start_to_ram(s, rd, wr, NULL) && get32(mem1 + 0x5A00BC) == 0x5D71114B);
  g32(0x801051B4, 9);
  CHECK(omc_bpp0_start_to_ram(s, rd, wr, NULL)); /* not a permutation */

  n = omc_bpp0_setup_encode(s, b, OMC_BPP0_MAX_SETUP);
  CHECK(n && !omc_bpp0_setup_decode(t, b, n) && !strcmp(t->code_menu[0].name, "Autosave Replays:  "));
  CHECK(omc_bpp0_setup_encode(t, d, OMC_BPP0_MAX_SETUP) == n && !memcmp(b, d, n));
  CHECK(!omc_bpp0_setup_encode(s, d, n - 1));
  for (i = 0; i < n; i++) CHECK(omc_bpp0_setup_decode(t, b, i));
  for (i = 0; i < 20000; i++) {
    memcpy(d, b, n);
    d[rnd() % n] = (uint8_t)rnd(), d[rnd() % n] = (uint8_t)rnd();
    if (!omc_bpp0_setup_decode(t, d, n)) { /* accepted = canonical */
      uint8_t* e = (uint8_t*)malloc(n);
      CHECK(omc_bpp0_setup_encode(t, e, n) == n && !memcmp(d, e, n));
      free(e);
    }
  }

  /* Two fighters, listed out of port order, with a freed entry's leftovers after them. */
  g32(0x805A0060, 0x80106000), g32(0x80106004, 0x80107000), g32(0x80107054, RULE);
  g32(RULE + 0xE0, 1234), g32(0x80624780, E), g32(0x80624784, 3);
  for (i = 0; i < 2; i++) {
    uint32_t e = E + (uint32_t)i * 0x244, x = 0x80120000 + (uint32_t)i * 0x1000, port = 1 - (uint32_t)i;
    g32(e + 0x58, port), g32(e + 0x28, x), g32(x, x + 0x100);
    g32(x + 0x124, 0x42000000 + port), g32(x + 0x134, 3);
    g32(e + 0x34, x + 0x200), g32(x + 0x260, x + 0x300), g32(x + 0x3D8, x + 0x400);
    g32(x + 0x40C, x + 0x500), g32(x + 0x50C, 10 + port), g32(x + 0x510, 20 + port);
    g32(x + 0x470, x + 0x600), g32(x + 0x634, 30 + port);
  }
  CHECK(!omc_bpp0_l1_from_ram(&l, s, rd, NULL));
  CHECK(l.timer == 1234 && l.fighter[0].found && l.fighter[0].damage == 0x42000000);
  CHECK(l.fighter[1].x == 11 && l.fighter[1].status_kind == 31 && l.fighter[1].stocks == 3);
  omc_bpp0_l1_encode(&l, l1b);
  CHECK(l1b[0] == 0 && get32(l1b + 1) == 119 && l1b[21] == 0 && l1b[22] == 1 && !l1b[66] && !l1b[68]);
  omc_bpp0_proof_row(&l, row);
  CHECK(!memcmp(row, l1b + 1, sizeof row));
  for (i = 0; i < OMC_BPP0_PROOF_COLUMNS; i++) width += omc_bpp0_proof_columns[i].bytes;
  CHECK(width == OMC_BPP0_PROOF_BYTES);
  {
    omc_result result = {0};
    g32(0x80624784, 4);
    for (i = 0; i < 4; i++) {
      uint32_t e = E + (uint32_t)i * 0x244, x = 0x80120000 + (uint32_t)i * 0x1000;
      uint32_t port = 3 - (uint32_t)i;
      s->ports[port].state = 0, s->ports[port].team = (uint8_t)(port % 2);
      g32(e + 0x58, port), g32(e + 0x28, x), g32(x, x + 0x100);
      g32(x + 0x124, 0x42000000 + port), g32(x + 0x134, port);
    }
    {
      omc_bpp0_group_l1 group;
      uint64_t hash;
      CHECK(!omc_bpp0_group_from_ram(&group, s, rd, NULL) && group.count == 4);
      CHECK(group.extra[0].found && group.extra[0].damage == 0x42000002u);
      CHECK(group.extra[1].found && group.extra[1].stocks == 3);
      hash = omc_bpp0_group_hash(&group);
      ++group.extra[1].stocks;
      CHECK(omc_bpp0_group_hash(&group) != hash);
      group.count = 2;
      CHECK(omc_bpp0_group_hash(&group) == omc_bpp0_l1_hash(&group.base));
    }
    CHECK(!omc_bpp0_results_from_ram(&result, s, rd, NULL) && result.n_ports == 4);
    omc_bpp0_place_teams(&result, s, 0);
    for (i = 0; i < 4; i++) {
      CHECK(result.ports[i].port == i && result.ports[i].stocks == i);
      CHECK(result.ports[i].damage_bits == 0x42000000u + (unsigned)i);
      CHECK(result.ports[i].placement == 2 - i % 2);
    }
    omc_bpp0_place_teams(&result, s, 1);
    CHECK(result.ports[0].placement == 1 && result.ports[2].placement == 1);
  }
  free(mem1), free(s), free(t), free(b), free(d);
}

#endif

static void fingerprints(void) {
  static const struct {
    const char* path;
    omc_fp_class c;
  } t[] = {
      {"NETPLAY.GCT", OMC_FP_GAMEPLAY},
      {"rsbe01.gct", OMC_FP_UNUSED},
      {"pf/fighter/mario/FitMario00.pac", OMC_FP_COSMETIC},
      {"pf\\fighter\\mario\\FitMarioMotionEtc.pac", OMC_FP_GAMEPLAY},
      {"pf/fighter/fitmario11.pcs", OMC_FP_COSMETIC},
      {"pf/plugins/Physics.rel", OMC_FP_LISTED},
      {"pf/plugins/PPOnline.rel", OMC_FP_LISTED},
      {"pf/sound/a/b/c.brstm", OMC_FP_COSMETIC},
      {"pf/new/thing.bin", OMC_FP_GAMEPLAY},
  };
  uint8_t a[32] = {1}, x[32], y[32];
  omc_fp* f;
  size_t i;
  for (i = 0; i < sizeof t / sizeof *t; i++) {
    if (omc_fp_classify(omc_bpp0_fp_rules, t[i].path) != t[i].c) printf("  %s\n", t[i].path);
    CHECK(omc_fp_classify(omc_bpp0_fp_rules, t[i].path) == t[i].c);
  }
  f = omc_fp_new(OMC_BPP0_PROFILE, omc_bpp0_fp_rules);
  omc_fp_add(f, "pf/item/b", a), omc_fp_add(f, "NETPLAY.GCT", a), omc_fp_final(f, x), omc_fp_free(f);
  f = omc_fp_new(OMC_BPP0_PROFILE, omc_bpp0_fp_rules);
  omc_fp_add(f, "netplay.gct", a), omc_fp_add(f, "pf\\item\\B", a);
  omc_fp_add(f, "pf/sound/x", a), omc_fp_final(f, y), omc_fp_free(f);
  CHECK(!memcmp(x, y, 32));
}

static size_t link_read(void* ctx, uint8_t* p, uint32_t wait_us) {
  (void)wait_us, memset(p, 7, 100);
  return (*(int*)ctx)-- > 0 ? 100 : 0;
}
static void link_send(void* ctx, const void* p, size_t n) { (void)ctx, (void)p, (void)n; }

static void links(void) {
  char code[OMC_CODE];
  uint8_t secret[OMC_SECRET];
  int waiting = 5;
  omc_link l = {0};
  omc_config c = {sizeof c};
  omc_session* s;
  omc_udp* u = omc_udp_host(0, NULL, code);
  CHECK(u && !omc_code_secret(code, secret) && !memcmp(secret, omc_udp_secret(u), OMC_SECRET));
  CHECK(omc_code_valid(code) == 1);
  code[3] = code[3] == 'A' ? 'B' : 'A';
  CHECK(omc_code_secret(code, secret) && omc_code_secret("", secret));
  CHECK(!omc_code_valid(code) && !omc_code_valid("") && !omc_code_valid(NULL) && !omc_code_valid("abcd2345"));
  l.ctx = &waiting, l.send = link_send, l.read = link_read;
  c.secret = secret, c.secret_len = OMC_SECRET, c.profile = "toy@0", c.build = "t", c.input_bytes = 4;
  c.hash_every = 30, c.frame_us = 16683, c.max_prediction = 10, c.send = l.send, c.ctx = l.ctx;
  s = omc_session_new(&c);
  CHECK(s != NULL);
  if (s) omc_link_poll(&l, s, 0);
  CHECK(waiting == -1); /* all five read, and none of them ours */
  omc_session_free(s), omc_udp_free(u);
}

/* Real matches pass, and nothing else about them may change. */
static void fair(int n, char** files) {
  omc_bpp0_setup* s = (omc_bpp0_setup*)malloc(sizeof *s);
  uint8_t* b = (uint8_t*)malloc(OMC_BPP0_MAX_SETUP);
  int i;
#define VARIANT(change, want) \
  do { \
    size_t k; \
    omc_bpp0_setup_decode(s, p, len); \
    change; \
    k = omc_bpp0_setup_encode(s, b, OMC_BPP0_MAX_SETUP); \
    CHECK(k && omc_bpp0_check("1v1", b, k, p, len, ports) == want); \
  } while (0)
  for (i = 0; i < n; i++) {
    omc_record* r = omc_record_load_file(files[i]);
    size_t len = 0;
    const uint8_t* p = r ? omc_record_setup(r, &len) : NULL;
    uint8_t ports = 3;
    CHECK(p && !omc_bpp0_check("1v1", p, len, NULL, 0, 3));
    if (!p) continue;
    CHECK(omc_bpp0_check("1v1", p, len, NULL, 0, 1) == 6 && omc_bpp0_check("1v1", p, len, NULL, 0, 5) == 6);
    CHECK(omc_bpp0_check("1v1", p, len, NULL, 0, 7) == 6 && omc_bpp0_check("1v1", p, len, NULL, 0, 19) == 6);
    CHECK(omc_bpp0_check("1v1", p, len - 1, NULL, 0, 3) == -1 && omc_bpp0_check("1v1", p, len, p, len - 1, 3) == -1);
    CHECK(omc_bpp0_check("2v2", p, len, NULL, 0, 3) == -1);
    VARIANT((void)0, 0);
    VARIANT(s->n_start = 0, 0);
    VARIANT(s->init_block[5] ^= 0x20, 0);
    VARIANT(s->countdown_pad[0][3] = 1, 0);
    VARIANT(omc_bpp0_rules(s), 0);
    VARIANT(s->start_frame = 0x7FFFFFFF, 4);
    VARIANT(s->init_block[0] ^= 1, 5);
    VARIANT(s->ports[0].stocks = 99, 6);
    VARIANT(s->ports[0].costume ^= 1, 6);
    VARIANT(s->ports[0].character = 0x7F, 6);
    VARIANT((s->ports[1].character = s->ports[0].character, s->ports[1].costume = s->ports[0].costume), 6);
    VARIANT(s->handicap[1] = 100, 7);
    VARIANT(s->pad_layout[0][0] ^= 1, 8);
    VARIANT(s->set_rule[4] = 9, 10);
    VARIANT(s->hazards_off = 0, 11);
    VARIANT(s->item_switch[0] = 1, 12);
    VARIANT(s->code_menu[0].value = 7, 13);
    VARIANT(s->n_code_menu--, 13);
    VARIANT(s->countdown_pad[0][0] = 1, 14);
    VARIANT(s->countdown_pad[0][20] = 1, 14);
    VARIANT(s->start[0].value = 0x7F000000, (strncmp(s->start[0].name, "rng.", 4) ? 16 : 0));
    omc_record_free(r);
  }
  free(s), free(b);
}

/* Mode "1v1-friends": the host's own rules, each in its range, pass; anything else is refused by its field
 * number; a 1v1 record is a friends one too, and 1v1 itself is unchanged (fair, above). */
static void friends(int n, char** files) {
  static const uint8_t rule[0x10] = {0, 0, 1, 0, 3, 0, 10, 0, 5, 1, 1}; /* 3 stocks, 5 minutes, 1.0x */
  omc_bpp0_setup* s = (omc_bpp0_setup*)malloc(2 * sizeof *s);
  omc_bpp0_setup* one = s + 1;
  uint8_t *b = (uint8_t*)malloc(OMC_BPP0_MAX_SETUP), *f = (uint8_t*)malloc(OMC_BPP0_MAX_SETUP);
  uint8_t r[0x10];
  int i, k;
#define FRIENDS(change, want) \
  do { \
    size_t kk; \
    omc_bpp0_setup_decode(s, f, flen); \
    change; \
    kk = omc_bpp0_setup_encode(s, b, OMC_BPP0_MAX_SETUP); \
    CHECK(kk && omc_bpp0_check(OMC_BPP0_FRIENDS, b, kk, f, flen, 3) == want); \
    if (kk && omc_bpp0_check(OMC_BPP0_FRIENDS, b, kk, f, flen, 3) != want) \
      printf("  friends %s: %d\n", #change, omc_bpp0_check(OMC_BPP0_FRIENDS, b, kk, f, flen, 3)); \
  } while (0)
#define LEFT(edit, items, hazards, want) \
  do { \
    const char* left; \
    memcpy(r, rule, sizeof r), edit; \
    left = omc_bpp0_friends_rules(s, r, items, hazards); \
    CHECK(left && !strcmp(left, want)); \
  } while (0)
  CHECK(!strcmp(omc_bpp0_refusal(10), "rules") && !strcmp(omc_bpp0_refusal(11), "hazards"));
  CHECK(!strcmp(omc_bpp0_refusal(6), "seats") && !strcmp(omc_bpp0_refusal(-1), "setup"));
  for (i = 0; i < n; i++) {
    omc_record* rec = omc_record_load_file(files[i]);
    size_t len = 0, flen;
    const uint8_t* p = rec ? omc_record_setup(rec, &len) : NULL;
    CHECK(p != NULL);
    if (!p) continue;
    /* 1v1's own values give exactly 1v1's setup (8 minutes = 0x7080 frames), so a 1v1 record plays as friends. */
    omc_bpp0_setup_decode(s, p, len), omc_bpp0_setup_decode(one, p, len);
    omc_bpp0_rules(one);
    memcpy(r, rule, sizeof r), r[0x04] = 4, r[0x08] = 8;
    CHECK(omc_bpp0_friends_rules(s, r, 0, 0x20) == NULL && !memcmp(s, one, sizeof *s));
    CHECK(!omc_bpp0_check(OMC_BPP0_FRIENDS, p, len, NULL, 0, 3));
    CHECK(!omc_bpp0_check(OMC_BPP0_FRIENDS, p, len, p, len, 3));
    /* The accepted friends setup: 3 stocks, 5 minutes, ratio 1.0, items 2 (low), hazards on. */
    omc_bpp0_setup_decode(s, p, len);
    CHECK(omc_bpp0_friends_rules(s, rule, 2, 0) == NULL);
    CHECK(s->set_rule[0x04] == 3 && s->set_rule[0x08] == 5 && s->set_rule[0x0C] == 2 && s->hazards_off == 0);
    CHECK(s->init_block[0x18] == 0 && s->init_block[0x19] == 0); /* 5 minutes: 18000 = 0x4650 frames */
    CHECK(s->init_block[0x1A] == 0x46 && s->init_block[0x1B] == 0x50);
    for (k = 0; k < 4; k++) CHECK(s->ports[k].state || s->ports[k].stocks == 3);
    flen = omc_bpp0_setup_encode(s, f, OMC_BPP0_MAX_SETUP);
    CHECK(flen && !omc_bpp0_check(OMC_BPP0_FRIENDS, f, flen, NULL, 0, 3));
    CHECK(omc_bpp0_check(OMC_BPP0_1V1, f, flen, NULL, 0, 3) == 5); /* 1v1 takes none of it */
    FRIENDS((void)0, 0);
    FRIENDS(s->n_start = 0, 0);
    FRIENDS(omc_bpp0_friends_rules(s, rule, 2, 0), 0);
    FRIENDS(s->set_rule[0x02] = 0, 10);                             /* time match */
    FRIENDS((s->set_rule[0x04] = 0, s->ports[0].stocks = s->ports[1].stocks = 0), 10);
    FRIENDS((s->set_rule[0x04] = 100, s->ports[0].stocks = s->ports[1].stocks = 100), 10);
    FRIENDS(s->set_rule[0x06] = 30, 10);                            /* damage ratio */
    FRIENDS(s->set_rule[0x0C] = 9, 10);                             /* item frequency */
    FRIENDS(s->set_rule[0x05] = 2, 10);                             /* handicap on */
    FRIENDS(s->set_rule[0x08] = 0, 10);                             /* no time limit */
    FRIENDS(s->set_rule[0x09] = 0, 10);                             /* any other rule */
    FRIENDS(s->hazards_off = 0x10, 11);
    FRIENDS(s->ports[1].stocks = 4, 6);                             /* one seat's stocks unlike set_rule's */
    FRIENDS(s->init_block[0x1B] ^= 1, 5);                           /* time in frames unlike set_rule's minutes */
    FRIENDS(s->handicap[1] = 100, 7);
    FRIENDS(s->item_switch[0] = 1, 12);
    FRIENDS(s->code_menu[0].value = 7, 13);
    /* The barrier may not change what the setup agreed: 4 stocks at the start of a 3-stock setup. */
    omc_bpp0_setup_decode(s, f, flen);
    memcpy(r, rule, sizeof r), r[0x04] = 4;
    omc_bpp0_friends_rules(s, r, 2, 0);
    k = (int)omc_bpp0_setup_encode(s, b, OMC_BPP0_MAX_SETUP);
    CHECK(k && omc_bpp0_check(OMC_BPP0_FRIENDS, f, flen, b, (size_t)k, 3) == 6);
    /* What the fill leaves at 1v1's value, by name. */
    LEFT(r[0x02] = 2, 0, 0x20, "time match");
    LEFT(r[0x04] = 0, 0, 0x20, "stocks");
    LEFT(r[0x04] = 100, 0, 0x20, "stocks");
    LEFT(r[0x08] = 0, 0, 0x20, "no time limit");
    LEFT(r[0x08] = 100, 0, 0x20, "time limit");
    LEFT(r[0x06] = 30, 0, 0x20, "damage ratio");
    LEFT((void)0, 9, 0x20, "items");
    LEFT((void)0, 0, 1, "hazards");
    LEFT(r[0x05] = 1, 0, 0x20, "handicap");
    LEFT(r[0x02] = 0, 0, 0x20, "time match");
    CHECK(s->set_rule[0x02] == 1 && s->set_rule[0x04] == 3 && s->init_block[0x1B] == 0x50); /* the rest still taken */
    omc_record_free(rec);
  }
  free(s), free(b), free(f);
}

/* A host reading its packets itself, and a guest with other game files: both must hear why not. */
static void refused(void) {
  char code[OMC_CODE];
  omc_udp* u[2];
  omc_session* s[2];
  const char* why[2] = {"", ""};
  int i, n, round;
  u[0] = omc_udp_host(0, NULL, code), u[1] = omc_udp_join(code);
  for (i = 0; i < 2; i++) {
    uint8_t fp[32] = {0};
    omc_config c = {sizeof c};
    fp[0] = (uint8_t)i, c.host = !i, c.secret = omc_udp_secret(u[i]), c.secret_len = OMC_SECRET;
    c.profile = "toy@0", c.build = "t", c.input_bytes = 4, c.hash_every = 30, c.frame_us = 16683;
    c.max_prediction = 10, c.send = omc_udp_send, c.ctx = u[i];
    s[i] = omc_session_new(&c), omc_offer_mode(s[i], "1v1", fp);
  }
  for (round = 0; round < 60; round++) {
    uint8_t b[OMC_PACKET];
    size_t len;
    while ((len = omc_udp_read(u[0], b, 0)))
      if (omc_receive(s[0], b, len, omc_now_us())) omc_udp_accept(u[0]);
    omc_udp_poll(u[1], s[1], 16000);
    for (i = 0; i < 2; i++) {
      const omc_event* e = omc_update(s[i], omc_now_us(), &n);
      for (; n--; e++)
        if (e->type == OMC_REJECTED) why[i] = e->text ? "said" : "";
    }
  }
  CHECK(*why[0] && *why[1]);
  for (i = 0; i < 2; i++) omc_session_free(s[i]), omc_udp_free(u[i]);
}

/* A cleaned pad stays as it is, and no real one changes. */
static void pads(int n, char** files) {
  static const struct {
    int at;
    uint8_t in[4], out[4];
  } t[] = {{0x3C, {0, 0, 0, 1}, {0}},
           {0x18, {0x3F, 0x80, 0, 0}, {0}},
           {0x2C, {0x7F, 0xC0, 0, 0}, {0}},
           {0x38, {0xFF, 7, 7, 7}, {0xFF, 7, 7, 7}},
           {0x38, {0xFC, 7, 7, 7}, {0, 7, 7, 7}},
           {0x38, {1, 0, 0, 0}, {0}},
           {0x14, {1, 2, 3, 4}, {1, 2, 3, 4}},
           {0x30, {0x7F, 0xFF, 0xFF, 0xFF}, {0x7F, 0xFF, 0xFF, 0xFF}}};
  size_t i;
  for (i = 0; i < sizeof t / sizeof *t; i++) {
    uint8_t a[OMC_BPP0_PAD_BYTES] = {0}, b[OMC_BPP0_PAD_BYTES] = {0};
    memcpy(a + t[i].at, t[i].in, 4), memcpy(b + t[i].at, t[i].out, 4);
    omc_bpp0_clean(a);
    CHECK(!memcmp(a, b, sizeof a));
    omc_bpp0_clean(a);
    CHECK(!memcmp(a, b, sizeof a));
  }
  while (n--) {
    omc_record* r = omc_record_load_file(files[n]);
    uint32_t first = 0, count = 0, f;
    CHECK(r && !omc_record_inputs(r, &first, &count, NULL, NULL, NULL) && count);
    for (f = first; f < first + count; f++) {
      uint8_t pad[2 * OMC_BPP0_PAD_BYTES];
      memcpy(pad, omc_record_input(r, f), sizeof pad);
      omc_bpp0_clean(pad), omc_bpp0_clean(pad + OMC_BPP0_PAD_BYTES);
      CHECK(!memcmp(pad, omc_record_input(r, f), sizeof pad));
    }
    omc_record_free(r);
  }
}

/* Project+'s overtime (omc_bpp0_overtime_step): the clock runs 100..0, then 600..0 per overtime. */
static uint32_t ot_clock(uint32_t f) { return f <= 100 ? 100 - f : 600 - (f - 101) % 601; }
static uint32_t overtime_end(uint32_t change_at, uint32_t rollback_at) {
  omc_bpp0_overtime o;
  omc_bpp0_l1 l;
  uint32_t f, back = 0;
  memset(&o, 0, sizeof o), memset(&l, 0, sizeof l);
  l.fighter[0].stocks = l.fighter[1].stocks = 4;
  for (f = 1; f < 200000; f++) {
    l.timer = ot_clock(f);
    l.fighter[1].damage = f >= change_at ? 0x41200000u : 0; /* 10% from change_at on */
    const int over = omc_bpp0_overtime_step(&o, &l, f);
    if (f == rollback_at && !back) {
      back = 1, f -= 7; /* a wrong guess: load frame f-6 and run again */
      continue;
    }
    if (over) return f;
  }
  return 0;
}

static void placing(void) {
  omc_result r;
  const float ten = 10.f, zero = 0.f;
  memset(&r, 0, sizeof r);
  r.n_ports = 2, r.ports[0].stocks = r.ports[1].stocks = 4;
  memcpy(&r.ports[0].damage_bits, &zero, 4), memcpy(&r.ports[1].damage_bits, &ten, 4);
  omc_bpp0_place(&r, 0);
  CHECK(r.ports[0].placement == 1 && r.ports[1].placement == 2);
  omc_bpp0_place(&r, 1);
  CHECK(r.ports[0].placement == 1 && r.ports[1].placement == 1); /* a draw, whatever the damage */
  r.ports[1].stocks = 5, omc_bpp0_place(&r, 0);
  CHECK(r.ports[0].placement == 2 && r.ports[1].placement == 1);
  memcpy(&r.ports[1].damage_bits, &zero, 4), r.ports[1].stocks = 4, omc_bpp0_place(&r, 0);
  CHECK(r.ports[0].placement == 1 && r.ports[1].placement == 1); /* level */
}

static void overtime(void) {
  const uint32_t first = 101, every = 601; /* overtime k starts at 101 + (k-1)*601 */
  const uint32_t end = first + 17 * every;
  CHECK(overtime_end(~0u, 0) == end);
  CHECK(overtime_end(~0u, end) == end);               /* the ending frame run again */
  CHECK(overtime_end(~0u, end - every + 3) == end);   /* a rollback over the 17th overtime */
  CHECK(overtime_end(first + 4 * every + 50, 0) == end + 5 * every); /* damage after the 5th: count restarts */
  {
    omc_bpp0_overtime o;
    omc_bpp0_l1 l;
    memset(&o, 0, sizeof o), memset(&l, 0, sizeof l);
    l.timer = 0;
    CHECK(!omc_bpp0_overtime_step(&o, &l, 10));
    l.timer = 600, l.game_set = 1;
    CHECK(!omc_bpp0_overtime_step(&o, &l, 11) && !o.n); /* game set: no overtime */
    l.timer = 0, l.game_set = 0;
    CHECK(!omc_bpp0_overtime_step(&o, &l, 20));
    l.timer = 600;
    CHECK(!omc_bpp0_overtime_step(&o, &l, 22) && !o.n); /* a frame missing in between */
  }
}

int main(int argc, char** argv) {
  pads(argc - 1, argv + 1);
  fair(argc - 1, argv + 1);
  friends(argc - 1, argv + 1);
  hashes(), packing(), records(), fingerprints(), links(), refused(), overtime(), placing();
#ifdef OMC_BPP0_RAM
  start_memory();
  brawl();
#endif
  printf(fails ? "%d failed\n" : "all passed\n", fails);
  return fails != 0;
}
