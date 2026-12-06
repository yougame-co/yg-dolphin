/* Written from the profile document only. SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "omc/brawl_pplus0.h"

#include <stdlib.h>
#include <string.h>

#include "bytes.h"
#include "omc/hash.h"

/* ---- setup record ---- */

typedef struct {
  uint8_t* p;
  size_t n, cap;
  int bad;
} out;

static void w(out* o, const void* p, size_t n) {
  if (o->bad || o->cap - o->n < n) {
    o->bad = 1;
    return;
  }
  memcpy(o->p + o->n, p, n);
  o->n += n;
}
static void w8(out* o, uint32_t v) {
  uint8_t b = (uint8_t)v;
  w(o, &b, 1);
}
static void w16(out* o, uint32_t v) {
  uint8_t b[2];
  put16(b, v), w(o, b, 2);
}
static void w32(out* o, uint32_t v) {
  uint8_t b[4];
  put32(b, v), w(o, b, 4);
}

/* Writes the values ordered by name; equal names keep the order they came in. */
static void w_values(out* o, const omc_bpp0_value* v, uint32_t n, int unique) {
  uint16_t idx[OMC_BPP0_MAX_VALUES];
  uint32_t i, j;
  if (n > OMC_BPP0_MAX_VALUES) {
    o->bad = 1;
    return;
  }
  for (i = 0; i < n; i++) {
    if (!v[i].name[0] || !memchr(v[i].name, 0, sizeof v[i].name)) {
      o->bad = 1;
      return;
    }
    for (j = i; j && strcmp(v[idx[j - 1]].name, v[i].name) > 0; j--) idx[j] = idx[j - 1];
    if (unique && j && !strcmp(v[idx[j - 1]].name, v[i].name)) o->bad = 1;
    idx[j] = (uint16_t)i;
  }
  w16(o, n);
  for (i = 0; i < n; i++) {
    const omc_bpp0_value* x = &v[idx[i]];
    size_t len = strlen(x->name);
    w8(o, (uint32_t)len), w(o, x->name, len), w32(o, x->value);
  }
}

size_t omc_bpp0_setup_encode(const omc_bpp0_setup* s, uint8_t* buf, size_t cap) {
  static const char profile[14] = OMC_BPP0_PROFILE;
  out o = {0};
  int i;
  o.p = buf, o.cap = cap;
  w(&o, profile, 14);
  w32(&o, s->session_seed), w32(&o, s->match_index), w32(&o, s->start_frame);
  w(&o, s->init_block, sizeof s->init_block);
  for (i = 0; i < 4; i++) {
    const omc_bpp0_port* p = &s->ports[i];
    w8(&o, p->character), w8(&o, p->state), w8(&o, p->stocks), w8(&o, p->costume), w8(&o, p->team);
  }
  for (i = 0; i < 4; i++) w16(&o, s->handicap[i]);
  w(&o, s->pad_layout, sizeof s->pad_layout);
  w(&o, s->player_pad, 4);
  w(&o, s->set_rule, sizeof s->set_rule);
  w8(&o, s->hazards_off);
  w(&o, s->item_switch, sizeof s->item_switch);
  w_values(&o, s->code_menu, s->n_code_menu, 0);
  w(&o, s->countdown_pad, sizeof s->countdown_pad);
  w(&o, s->delay, 2);
  w_values(&o, s->start, s->n_start, 1);
  return o.bad ? 0 : o.n;
}

typedef struct {
  const uint8_t* p;
  size_t n;
  int bad;
} in;

static void r(in* i, void* p, size_t n) {
  if (i->bad || i->n < n) {
    i->bad = 1;
    memset(p, 0, n);
    return;
  }
  memcpy(p, i->p, n);
  i->p += n, i->n -= n;
}
static uint32_t r8(in* i) {
  uint8_t b;
  r(i, &b, 1);
  return b;
}
static uint32_t r16(in* i) {
  uint8_t b[2];
  r(i, b, 2);
  return get16(b);
}
static uint32_t r32(in* i) {
  uint8_t b[4];
  r(i, b, 4);
  return get32(b);
}

static uint32_t r_values(in* i, omc_bpp0_value* v, int unique) {
  uint32_t n = r16(i), k;
  if (n > OMC_BPP0_MAX_VALUES) {
    i->bad = 1;
    return 0;
  }
  for (k = 0; k < n && !i->bad; k++) {
    uint32_t len = r8(i);
    if (!len || len >= sizeof v[k].name) {
      i->bad = 1;
      break;
    }
    memset(v[k].name, 0, sizeof v[k].name);
    r(i, v[k].name, len);
    v[k].value = r32(i);
    if (memchr(v[k].name, 0, len)) i->bad = 1;
    if (k && strcmp(v[k - 1].name, v[k].name) > (unique ? -1 : 0)) i->bad = 1;
  }
  return n;
}

int omc_bpp0_setup_decode(omc_bpp0_setup* s, const uint8_t* buf, size_t len) {
  static const char profile[14] = OMC_BPP0_PROFILE;
  char got[14];
  in i = {0};
  int k;
  i.p = buf, i.n = len;
  memset(s, 0, sizeof *s);
  r(&i, got, 14);
  if (memcmp(got, profile, 14)) return 1;
  s->session_seed = r32(&i), s->match_index = r32(&i), s->start_frame = r32(&i);
  r(&i, s->init_block, sizeof s->init_block);
  for (k = 0; k < 4; k++) {
    omc_bpp0_port* p = &s->ports[k];
    p->character = (uint8_t)r8(&i), p->state = (uint8_t)r8(&i), p->stocks = (uint8_t)r8(&i);
    p->costume = (uint8_t)r8(&i), p->team = (uint8_t)r8(&i);
  }
  for (k = 0; k < 4; k++) s->handicap[k] = (uint16_t)r16(&i);
  r(&i, s->pad_layout, sizeof s->pad_layout);
  r(&i, s->player_pad, 4);
  r(&i, s->set_rule, sizeof s->set_rule);
  s->hazards_off = (uint8_t)r8(&i);
  r(&i, s->item_switch, sizeof s->item_switch);
  s->n_code_menu = r_values(&i, s->code_menu, 0);
  r(&i, s->countdown_pad, sizeof s->countdown_pad);
  r(&i, s->delay, 2);
  s->n_start = r_values(&i, s->start, 1);
  return i.bad || i.n;
}

uint64_t omc_bpp0_setup_hash(const uint8_t* p, size_t n) { return omc_xxh3(p, n); }

int omc_bpp0_add_value(omc_bpp0_value* list, uint32_t* n, const char* name, uint32_t value) {
  size_t len = strlen(name);
  if (*n >= OMC_BPP0_MAX_VALUES || !len || len >= sizeof list->name) return 1;
  memset(list[*n].name, 0, sizeof list->name);
  memcpy(list[*n].name, name, len);
  list[(*n)++].value = value;
  return 0;
}

void omc_bpp0_match_seeds(uint32_t session_seed, uint32_t match_index, uint32_t o[3]) {
  uint32_t v[3];
  v[0] = session_seed, v[1] = match_index, v[2] = 0x50502B31u;
  omc_seed_seq(v, 3, o, 3);
  o[0] &= 0x7fffffffu, o[1] &= 0x7fffffffu;
}

/* ---- guest memory ---- */

typedef struct {
  omc_read_fn fn;
  void* ctx;
  int bad;
} ram;

static uint32_t m32(ram* m, uint32_t a) {
  uint8_t b[4];
  if (m->bad || !a || m->fn(m->ctx, a, b, 4)) {
    m->bad = 1;
    return 0;
  }
  return get32(b);
}
static uint8_t m8(ram* m, uint32_t a) {
  uint8_t b;
  if (m->bad || !a || m->fn(m->ctx, a, &b, 1)) {
    m->bad = 1;
    return 0;
  }
  return b;
}
static void mcopy(ram* m, uint32_t a, void* p, uint32_t n) {
  if (m->bad || !a || m->fn(m->ctx, a, p, n)) m->bad = 1, memset(p, 0, n);
}

#define CODE_MENU 0x804E0000u
#define CODE_MENU_BYTES 0x2520u

/* Profile section 6: the value lines of P+'s Code Menu, by name. */
static int code_menu(omc_bpp0_setup* s, ram* m) {
  uint8_t* menu = (uint8_t*)malloc(CODE_MENU_BYTES);
  uint32_t o;
  int bad = 0;
  if (!menu) return 1;
  mcopy(m, CODE_MENU, menu, CODE_MENU_BYTES);
  for (o = 0; !m->bad && !bad && o + 0x20 <= CODE_MENU_BYTES; o += 4) {
    const uint8_t* line = menu + o;
    uint32_t size = get16(line), type = line[2], text = line[6], k;
    char name[64];
    if (size % 4 || size < 0x20 || size > 0x400 || o + size > CODE_MENU_BYTES) continue;
    if (type > 2 || text < 0x1C || text >= size) continue;
    if (type == 0) {
      uint32_t opts = get32(line + 0x18);
      if (opts < CODE_MENU || opts >= CODE_MENU + CODE_MENU_BYTES) continue;
    } else if (text != 0x20) {
      continue;
    }
    for (k = 0; k < sizeof name && text + k < size; k++) {
      uint8_t c = line[text + k];
      if (c == '%' || c < 0x20 || c > 0x7e) break;
      name[k] = (char)c;
    }
    if (!k || k == sizeof name || text + k >= size || line[text + k] != '%') continue;
    if (!((name[0] | 32) >= 'a' && (name[0] | 32) <= 'z')) continue;
    name[k] = 0;
    if (strstr(name, "Character Select")) continue;
    bad = omc_bpp0_add_value(s->code_menu, &s->n_code_menu, name, get32(line + 8));
    o += size - 4; /* on to the next line */
  }
  free(menu);
  return bad;
}

int omc_bpp0_setup_from_ram(omc_bpp0_setup* s, omc_read_fn read, void* ctx) {
  ram m = {0};
  uint32_t global, mm;
  uint8_t teams;
  int i, bad;
  m.fn = read, m.ctx = ctx;
  global = m32(&m, 0x805A00E0u);
  mm = m32(&m, global + 0x08);
  teams = m8(&m, mm + 0x13);
  s->start_frame = OMC_BPP0_START_FRAME;
  mcopy(&m, mm + 0x08, s->init_block, sizeof s->init_block);
  for (i = 0; i < 4; i++) {
    uint32_t pl = mm + 0x98 + (uint32_t)i * 0x5C;
    uint8_t h[2];
    s->ports[i].character = m8(&m, pl);
    s->ports[i].state = m8(&m, pl + 1);
    s->ports[i].stocks = m8(&m, pl + 4);
    s->ports[i].costume = m8(&m, pl + 5);
    s->ports[i].team = teams ? m8(&m, pl + 0x0B) : 0xFF;
    mcopy(&m, pl + 0x26, h, 2);
    s->handicap[i] = get16(h);
  }
  mcopy(&m, 0x805B7480u, s->pad_layout, sizeof s->pad_layout);
  mcopy(&m, 0x805B7480u + 0xB5, s->player_pad, 4);
  mcopy(&m, m32(&m, global + 0x1C), s->set_rule, sizeof s->set_rule);
  if (s->set_rule[5] != 2) memset(s->handicap, 0, sizeof s->handicap);
  s->hazards_off = m8(&m, mm + 0x29) & 0x20;
  mcopy(&m, mm + 0x30, s->item_switch, sizeof s->item_switch);
  s->n_code_menu = 0;
  bad = code_menu(s, &m);
  return m.bad || bad;
}

/* ---- start values ---- */

#define GAME_FRAME 0x901812A0u

/* Start points: 4 words in place at Stage (*0x80B8A428) + 0x1B4. */
static const struct {
  const char* name;
  uint32_t addr;
} start_words[] = {
    {"frame_delta", GAME_FRAME + 0x0C},
    {"game_frame", GAME_FRAME + 0x04},
    {"persistent_frame", GAME_FRAME + 0x14},
    {"serial", 0x8059C668u},
};

static const char* const point_names[4] = {"start_point.0", "start_point.1", "start_point.2",
                                           "start_point.3"};

static const char* const rng_names[3] = {"rng.0", "rng.1", "rng.2"};
static const uint32_t rng_addr[3] = {0x805A00BCu, 0x805A0424u, 0x8059FF58u};

int omc_bpp0_start_from_ram(omc_bpp0_setup* s, omc_read_fn read, void* ctx) {
  ram m = {0};
  uint32_t i, table;
  int bad = 0;
  m.fn = read, m.ctx = ctx;
  s->n_start = 0;
  for (i = 0; i < 4; i++)
    bad |= omc_bpp0_add_value(s->start, &s->n_start, start_words[i].name, m32(&m, start_words[i].addr));
  bad |= omc_bpp0_add_value(s->start, &s->n_start, "app_frame", m32(&m, m32(&m, 0x8059FFACu) + 0x100));
  for (i = 0; i < 3; i++)
    bad |= omc_bpp0_add_value(s->start, &s->n_start, rng_names[i], m32(&m, rng_addr[i]));
  table = m32(&m, 0x80B8A428u) + 0x1B4;
  for (i = 0; i < 4; i++)
    bad |= omc_bpp0_add_value(s->start, &s->n_start, point_names[i], m32(&m, table + 4 * i));
  return bad || m.bad;
}

static const omc_bpp0_value* find(const omc_bpp0_setup* s, const char* name) {
  uint32_t i;
  for (i = 0; i < s->n_start; i++)
    if (!strcmp(s->start[i].name, name)) return &s->start[i];
  return NULL;
}

typedef struct {
  omc_write_fn fn;
  void* ctx;
  int bad;
} wram;

static void p32(wram* o, uint32_t addr, uint32_t v) {
  uint8_t b[4];
  put32(b, v);
  if (o->fn(o->ctx, addr, b, 4)) o->bad = 1;
}

int omc_bpp0_start_to_ram(const omc_bpp0_setup* s, omc_read_fn read, omc_write_fn write, void* ctx) {
  ram m = {0};
  wram o = {0};
  const omc_bpp0_value* v;
  uint32_t seeds[3], i, j, app, table;
  m.fn = read, m.ctx = ctx, o.fn = write, o.ctx = ctx;
  app = m32(&m, 0x8059FFACu);
  table = m32(&m, 0x80B8A428u) + 0x1B4;
  if (m.bad) return 1;
  if (find(s, point_names[0])) {
    uint32_t used = 0;
    for (i = 0; i < 4; i++) {
      uint32_t own = m32(&m, table + 4 * i);
      for (j = 0; j < 4; j++) {
        if (!(v = find(s, point_names[j]))) return 1;
        if (!(used >> j & 1) && v->value == own) break;
      }
      if (j == 4 || m.bad) return 1;
      used |= 1u << j;
    }
    for (i = 0; i < 4; i++) p32(&o, table + 4 * i, find(s, point_names[i])->value);
  }
  omc_bpp0_match_seeds(s->session_seed, s->match_index, seeds);
  for (i = 0; i < 3; i++) /* building the stage has already drawn from them */
    p32(&o, rng_addr[i], (v = find(s, rng_names[i])) ? v->value : seeds[i]);
  for (i = 0; i < 4; i++) {
    if (!(v = find(s, start_words[i].name))) continue;
    if (i == 0 && (v->value >> 23 & 0xFF) == 0xFF) continue; /* frame_delta must be finite */
    p32(&o, start_words[i].addr, v->value);
  }
  if ((v = find(s, "app_frame"))) p32(&o, app + 0x100, v->value);
  return o.bad;
}

/* ---- what a fair match is ---- */

/* P+ 3.2.1b's Code Menu as it starts: name, how many lines in a row, value. */
static const struct {
  const char* name;
  int lines;
  uint32_t value;
} menu[] = {
    {"ALC Modifier:  ", 4, 0x3F000000},
    {"ASDI Distance:  ", 1, 0x40400000},
    {"Aerial & Dash Attack Item Grab Toggle:  ", 1, 0x0},
    {"Alternate Stages:  ", 1, 0x0},
    {"Automatic L-Cancelling:  ", 4, 0x0},
    {"Autosave Replays:  ", 1, 0x0},
    {"Autoskip Results Screen:  ", 1, 0x0},
    {"Base Shield Damage:  ", 1, 0x0},
    {"Big Head Mode:  ", 1, 0x0},
    {"Camera Lock:  ", 1, 0x0},
    {"Code Menu Activation:  ", 1, 0x2},
    {"Collision Display:  ", 1, 0x0},
    {"Crowd Cheers:  ", 1, 0x0},
    {"Debug Mode:  ", 1, 0x0},
    {"Disable DPad:  ", 4, 0x0},
    {"Draw DI:  ", 1, 0x0},
    {"Electric Hitlag Multiplier:  ", 1, 0x3FC00000},
    {"Endless Friendlies Mode:  ", 1, 0x0},
    {"Endless Friendlies Stage Selection:  ", 1, 0x0},
    {"FPS Display:  ", 1, 0x0},
    {"Flight Mode:  ", 1, 0x0},
    {"HUD:  ", 1, 0x1},
    {"Hitbox Display:  ", 1, 0x0},
    {"Hitlag Maximum:  ", 1, 0x41F00000},
    {"Hitlag Multiplier:  ", 1, 0x3EAAAAAB},
    {"Hitstun Multiplier:  ", 1, 0x3ECCCCCD},
    {"Horizontal Acceleration:  ", 1, 0x3F800000},
    {"Infinite Shield:  ", 4, 0x0},
    {"Input Buffer:  ", 4, 0x0},
    {"Jumpsquat Modifier Maximum Length:  ", 1, 0xE10},
    {"Jumpsquat Modifier Minimum Length:  ", 1, 0x1},
    {"Jumpsquat Modifier Mode:  ", 1, 0x0},
    {"Jumpsquat Modifier Value:  ", 1, 0x3},
    {"Knockback Decay Rate:  ", 1, 0x3D50E560},
    {"Max Horizontal Speed:  ", 1, 0x40000000},
    {"Max Vertical Speed:  ", 1, 0x40000000},
    {"Minimum Shield Size Scale:  ", 1, 0x3E19999A},
    {"Player 1:  ", 1, 0x0},
    {"Player 2:  ", 1, 0x1},
    {"Player 3:  ", 1, 0x2},
    {"Player 4:  ", 1, 0x3},
    {"Press DPad to select percent:  ", 4, 0x0},
    {"Random Angle Mode:  ", 1, 0x0},
    {"Red Flash on L-Cancel Failure:  ", 4, 0x0},
    {"SDI Distance:  ", 1, 0x40C00000},
    {"Save Previous Replay:  ", 1, 0x0},
    {"Select Percent:  ", 4, 0x0},
    {"Shield Damage Multiplier:  ", 1, 0x3F800000},
    {"Shield Size Multiplier:  ", 1, 0x3F800000},
    {"Shield Tilt Multiplier:  ", 1, 0x3F000000},
    {"Stage Collisions:  ", 1, 0x0},
    {"Staling Toggle:  ", 1, 0x0},
    {"Tag-Based Costumes:  ", 1, 0x0},
    {"Vertical Acceleration:  ", 1, 0x3F800000},
    {"Wall Bounce Knockback Multiplier:  ", 1, 0x3F4CCCCD},
    {"Walljump Horizontal Multiplier:  ", 1, 0x3F666666},
    {"War Mode:  ", 1, 0x0}};

void omc_bpp0_rules(omc_bpp0_setup* s) {
  static const uint8_t init[0x20] = {0x00, 0x2A, 0x81, 0x08, 0x80, 0, 0, 0, 0, 0, 0, 0,    0,    0, 0, 0xFF,
                                     0x78, 0,    0,    0,    0,    0, 0, 0, 0, 0, 0x70, 0x80, 0, 0, 0, 0};
  static const uint8_t rule[0x10] = {0, 0, 1, 0, 4, 0, 0x0A, 0, 8, 1, 1};
  static const uint8_t items[0x10] = {0, 0, 0, 0, 0, 0, 0, 0, 0x7F, 0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF};
  static const omc_bpp0_port nobody = {0x3E, 3, 0, 0, 0xFF};
  uint8_t b[0x20];
  size_t i;
  int k;
  memcpy(b, init, sizeof b);
  b[0x05] = s->init_block[0x05] & 0x20;                   /* set once the match is loaded */
  memcpy(b + 0x12, s->init_block + 0x12, 3);              /* stage, substage */
  memcpy(s->init_block, b, sizeof b);
  s->start_frame = OMC_BPP0_START_FRAME;
  for (k = 0; k < 4; k++) {
    if (s->ports[k].state) s->ports[k] = nobody;
    else s->ports[k].stocks = 4, s->ports[k].team = 0xFF;
    s->player_pad[k] = s->ports[k].state ? 0xFF : (uint8_t)k;
  }
  memset(s->handicap, 0, sizeof s->handicap);
  memcpy(s->set_rule, rule, sizeof rule);
  s->hazards_off = 0x20;
  memcpy(s->item_switch, items, sizeof items);
  memset(s->code_menu, 0, sizeof s->code_menu), s->n_code_menu = 0;
  for (i = 0; i < sizeof menu / sizeof *menu; i++)
    for (k = 0; k < menu[i].lines; k++)
      omc_bpp0_add_value(s->code_menu, &s->n_code_menu, menu[i].name, menu[i].value);
}

/* The first field that differs, by its number in the profile. Both were decoded, so unused bytes are 0. */
#define DIFFERS(number, field) \
  if (memcmp(&a->field, &b->field, sizeof a->field)) return number
static int differs(const omc_bpp0_setup* a, const omc_bpp0_setup* b) {
  DIFFERS(2, session_seed);
  DIFFERS(3, match_index);
  DIFFERS(4, start_frame);
  DIFFERS(5, init_block);
  DIFFERS(6, ports);
  DIFFERS(7, handicap);
  DIFFERS(8, pad_layout);
  DIFFERS(9, player_pad);
  DIFFERS(10, set_rule);
  DIFFERS(11, hazards_off);
  DIFFERS(12, item_switch);
  DIFFERS(13, n_code_menu);
  DIFFERS(13, code_menu);
  DIFFERS(15, delay);
  return 0;
}

static int check_setup(const omc_bpp0_setup* s, uint8_t ports) {
  static const uint8_t zero[OMC_BPP0_PAD_BYTES] = {0};
  uint32_t i;
  int k, n = 0;
  for (k = 0; k < 4; k++) {
    uint8_t pad[OMC_BPP0_PAD_BYTES];
    int plays = !s->ports[k].state;
    if (plays != (ports >> k & 1)) return 6;
    n += plays;
    /* The game has no fighter behind any other number. */
    if (plays && (s->ports[k].character > 0x35 || s->ports[k].character == 0x34)) return 6;
    memcpy(pad, s->countdown_pad[k], sizeof pad);
    if (pad[0x38] != (plays ? 0 : 0xFF)) return 14;
    pad[0x38] = 0;
    if (plays) { /* held buttons, twice, and the kind of controller */
      if ((get32(pad) | get32(pad + 4)) & ~0x0F7Fu || get32(pad + 0x3C) > 3) return 14;
      memset(pad, 0, 8), memset(pad + 0x3C, 0, 4);
    }
    if (memcmp(pad, zero, sizeof pad)) return 14;
  }
  if (n != 2 || ports > 15) return 6;
  for (i = 0; i < s->n_start; i++) {
    const omc_bpp0_value* v = &s->start[i];
    if (!strcmp(v->name, "frame_delta") ? v->value != 0x3F800000u
        : !strcmp(v->name, "game_frame") ? v->value != 1
                                         : v->value >> 24 && strncmp(v->name, "rng.", 4))
      return 16;
  }
  return 0;
}

int omc_bpp0_check(const char* mode, const void* record, size_t len, const void* setup, size_t setup_len,
                   uint8_t ports) {
  omc_bpp0_setup* s = (omc_bpp0_setup*)malloc(2 * sizeof *s);
  omc_bpp0_setup* other = s + 1;
  int r = -1;
  if (s && !strcmp(mode, OMC_BPP0_1V1) && !omc_bpp0_setup_decode(s, (const uint8_t*)record, len) && !(r = check_setup(s, ports))) {
    memcpy(other, s, sizeof *s);
    omc_bpp0_rules(other);
    r = differs(s, other);
    if (!r && setup) {
      r = omc_bpp0_setup_decode(other, (const uint8_t*)setup, setup_len) ? -1 : 0;
      other->init_block[0x05] = s->init_block[0x05];
      if (!r) r = differs(s, other);
    }
  }
  free(s);
  return r;
}

void omc_bpp0_clean(uint8_t pad[OMC_BPP0_PAD_BYTES]) {
  memset(pad + 0x18, 0, 0x18);
  if (pad[0x38] && pad[0x38] < 0xFD) pad[0x38] = 0;
  memset(pad + 0x3C, 0, 4);
}

/* ---- L1 ---- */

static void fighter(omc_bpp0_fighter* f, uint32_t e, ram* m) {
  uint32_t data, mod, pos;
  ram own = *m;
  f->found = 1;
  f->instance = m8(&own, e + 0x0A);
  /* A pointer that leads nowhere leaves its fields at 0 and stops nothing else. */
  data = m32(&own, m32(&own, e + 0x28));
  f->damage = m32(&own, data + 0x24);
  f->stocks = m32(&own, data + 0x34);
  own.bad = 0;
  if (f->instance > 3) return;
  mod = m32(&own, m32(&own, m32(&own, e + 0x34 + 8u * f->instance) + 0x60) + 0xD8);
  pos = m32(&own, mod + 0x0C);
  f->x = m32(&own, pos + 0x0C);
  f->y = m32(&own, pos + 0x10);
  f->status_kind = m32(&own, m32(&own, mod + 0x70) + 0x34);
}

int omc_bpp0_l1_from_ram(omc_bpp0_l1* l, const omc_bpp0_setup* s, omc_read_fn read, void* ctx) {
  ram m = {0};
  uint32_t mm, rule, entries, count, n = 0, i, seen = 0;
  int slot[4] = {-1, -1, -1, -1};
  m.fn = read, m.ctx = ctx;
  memset(l, 0, sizeof *l);
  l->fighter[0].instance = l->fighter[1].instance = 0xFF;
  for (i = 0; i < 4; i++)
    if (s->ports[i].state <= 1) {
      if (n < 2) slot[i] = (int)n;
      n++;
    }
  l->game_frame = m32(&m, 0x901812A0u + 4);
  l->rng[0] = m32(&m, 0x805A00BCu);
  l->rng[1] = m32(&m, 0x805A0424u);
  l->rng[2] = m32(&m, 0x8059FF58u);
  mm = m32(&m, m32(&m, 0x805A00E0u) + 8);
  rule = m32(&m, m32(&m, m32(&m, 0x805A0060u) + 4) + 0x54);
  if ((int32_t)m32(&m, mm + 0x20) > 0) {
    int32_t t = (int32_t)m32(&m, rule + 0xE0);
    l->timer = t > 1 ? (uint32_t)t : 1;
  }
  l->game_set = m8(&m, rule + 0x74) != 0;
  entries = m32(&m, 0x80624780u);
  count = m32(&m, 0x80624784u);
  if (n > 9) n = 9;
  for (i = 0; i < n && i < count && !m.bad; i++) {
    uint32_t e = entries + i * 0x244, player = m32(&m, e + 0x58);
    if (m32(&m, e + 4) == 0xFFFFFFFFu || player >= 4 || slot[player] < 0 || seen >> player & 1)
      continue;
    seen |= 1u << player;
    fighter(&l->fighter[slot[player]], e, &m);
  }
  return m.bad;
}

static size_t l1_body(const omc_bpp0_l1* l, uint8_t* p) {
  uint8_t* start = p;
  int i;
  put32(p, l->game_frame), p += 4;
  for (i = 0; i < 3; i++, p += 4) put32(p, l->rng[i]);
  put32(p, l->timer), p += 4;
  *p++ = l->game_set ? 1 : 0;
  for (i = 0; i < 2; i++) {
    const omc_bpp0_fighter* f = &l->fighter[i];
    *p++ = f->found, *p++ = f->instance;
    put32(p, f->damage), put32(p + 4, f->stocks), put32(p + 8, f->x), put32(p + 12, f->y);
    put32(p + 16, f->status_kind), p += 20;
  }
  return (size_t)(p - start);
}

void omc_bpp0_l1_encode(const omc_bpp0_l1* l, uint8_t o[OMC_BPP0_L1_BYTES]) {
  memset(o, 0, OMC_BPP0_L1_BYTES);
  l1_body(l, o + 1);
}

uint64_t omc_bpp0_l1_hash(const omc_bpp0_l1* l) {
  uint8_t b[OMC_BPP0_L1_BYTES];
  omc_bpp0_l1_encode(l, b);
  return omc_xxh3(b, sizeof b);
}

const omc_proof_column omc_bpp0_proof_columns[OMC_BPP0_PROOF_COLUMNS] = {
    {"game_frame", 4},   {"rng.main", 4},     {"rng.other", 4},     {"rng.libc", 4},
    {"timer", 4},        {"game_set", 1},     {"p0.found", 1},      {"p0.instance", 1},
    {"p0.damage", 4},    {"p0.stocks", 4},    {"p0.x", 4},          {"p0.y", 4},
    {"p0.status", 4},    {"p1.found", 1},     {"p1.instance", 1},   {"p1.damage", 4},
    {"p1.stocks", 4},    {"p1.x", 4},         {"p1.y", 4},          {"p1.status", 4},
};

void omc_bpp0_proof_row(const omc_bpp0_l1* l, uint8_t o[OMC_BPP0_PROOF_BYTES]) { l1_body(l, o); }

const char omc_bpp0_fp_rules[] =
    "unused    **/*.txt\n"
    "unused    **/_README_*\n"
    "unused    saves/**\n"
    "unused    launcher/**\n"
    "unused    rp/**\n"
    "unused    GCTRealMate*\n"
    "unused    *.bat\n"
    "unused    info.xml\n"
    "gameplay  NETPLAY.GCT\n"
    "gameplay  NETBOOST.GCT\n"
    "unused    *.GCT\n"
    "unused    Source/**\n"
    "listed    *.dol\n"
    "listed    pf/plugins/PPOnline*.rel\n"
    "gameplay  pf/plugins/AsyncRSP.rel\n"
    "gameplay  pf/plugins/lavaInjectLoader.rel\n"
    "gameplay  pf/plugins/lavaNeutralSpawns.rel\n"
    "listed    pf/plugins/**\n"
    "gameplay  pf/injects/**\n"
    "cosmetic  pf/fighter/**/Fit*[0-9][0-9].pac\n"
    "cosmetic  pf/fighter/**/Fit*[0-9][0-9].pcs\n"
    "cosmetic  pf/fighter/**/Fit*AltZ.p[ac][cs]\n"
    "cosmetic  pf/fighter/**/Fit*AltR.p[ac][cs]\n"
    "cosmetic  pf/fighter/**/Fit*Dark.p[ac][cs]\n"
    "gameplay  pf/fighter/**\n"
    "gameplay  pf/module/**\n"
    "gameplay  pf/stage/**\n"
    "gameplay  pf/item/**\n"
    "gameplay  pf/system/**\n"
    "gameplay  pf/effect/**\n"
    "gameplay  pf/BrawlEx/FighterConfig/**\n"
    "gameplay  pf/BrawlEx/SlotConfig/**\n"
    "cosmetic  pf/BrawlEx/CosmeticConfig/**\n"
    "cosmetic  pf/BrawlEx/CSSSlotConfig/**\n"
    "cosmetic  pf/sound/**\n"
    "cosmetic  pf/sfx/**\n"
    "cosmetic  pf/menu/**\n"
    "cosmetic  pf/menu2/**\n"
    "cosmetic  pf/menu3/**\n"
    "cosmetic  pf/info/**\n"
    "cosmetic  pf/info2/**\n"
    "cosmetic  pf/movie/**\n"
    "cosmetic  pf/toy/**\n"
    "gameplay  **\n";
