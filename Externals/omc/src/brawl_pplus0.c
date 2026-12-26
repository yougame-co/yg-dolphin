/* The Brawl P+ profile's record format, rules and checkpoint encoding. Its guest-memory readers
 * (setup, start values, L1) are in src/gpl/brawl_pplus0_ram.c, GPL-2.0-or-later.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "omc/brawl_pplus0.h"

#include <stdlib.h>
#include <string.h>

#include "bytes.h"
#include "omc/hash.h"

/* ---- setup record ---- */

int omc_bpp0_start_memory(const omc_bpp0_setup* s) {
  uint32_t i;
  for (i = 0; i < s->n_start; ++i)
    if (!strcmp(s->start[i].name, OMC_BPP0_START_MEMORY))
      return s->start[i].value == 1 ? 1 : -1;
  return 0;
}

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

/* init_block +0x12: the stage, big-endian. */
static int hazard_stage(const omc_bpp0_setup* s) { return !s->init_block[0x12] && s->init_block[0x13] == 31; }

void omc_bpp0_stage_hazards(omc_bpp0_setup* s) {
  if (hazard_stage(s)) s->hazards_off = 0;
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
  /* A ditto in one costume: the game never makes it (the second seat takes another costume), and builds
   * that apply that rule and builds that don't start it differently. Also field 6 (the seats), like the
   * seat count above: a refusal with two seats on one character in one costume is this one. Every
   * host's setup path shifts the costume first (kit BrawlPPlus Setup, Brawl Online, Brawlback, Orca). */
  for (k = 0; k < 4; k++) {
    int j;
    for (j = k + 1; j < 4 && !s->ports[k].state; j++)
      if (!s->ports[j].state && s->ports[j].character == s->ports[k].character &&
          s->ports[j].costume == s->ports[k].costume)
        return 6;
  }
  for (i = 0; i < s->n_start; i++) {
    const omc_bpp0_value* v = &s->start[i];
    if (!strcmp(v->name, "frame_delta") ? v->value != 0x3F800000u
        : !strcmp(v->name, "game_frame") ? v->value != 1
                                         : v->value >> 24 && strncmp(v->name, "rng.", 4))
      return 16;
  }
  return 0;
}

const char* omc_bpp0_friends_rules(omc_bpp0_setup* s, const uint8_t game_rule[0x10], uint8_t item_frequency,
                                   uint8_t hazards_off) {
  const char* left = NULL; /* the first value left at 1v1's */
  uint32_t frames;
  int k;
  omc_bpp0_rules(s);
  if ((game_rule[0x02] & 7) != 1) left = "time match";
  if (game_rule[0x04] >= 1 && game_rule[0x04] <= 99) {
    s->set_rule[0x04] = game_rule[0x04];
    for (k = 0; k < 4; k++)
      if (!s->ports[k].state) s->ports[k].stocks = game_rule[0x04];
  } else if (!left) {
    left = "stocks";
  }
  if (game_rule[0x08] >= 1 && game_rule[0x08] <= 99) {
    s->set_rule[0x08] = game_rule[0x08];
    frames = (uint32_t)game_rule[0x08] * 3600u; /* minutes at 60 frames a second: 8 -> 0x7080, 1v1's */
    s->init_block[0x18] = (uint8_t)(frames >> 24), s->init_block[0x19] = (uint8_t)(frames >> 16);
    s->init_block[0x1A] = (uint8_t)(frames >> 8), s->init_block[0x1B] = (uint8_t)frames;
  } else if (!left) {
    left = game_rule[0x08] ? "time limit" : "no time limit";
  }
  if (game_rule[0x06] >= 5 && game_rule[0x06] <= 20) s->set_rule[0x06] = game_rule[0x06];
  else if (!left) left = "damage ratio";
  if (item_frequency <= 5) s->set_rule[0x0C] = item_frequency;
  else if (!left) left = "items";
  if (hazards_off == 0 || hazards_off == 0x20) s->hazards_off = hazards_off;
  else if (!left) left = "hazards";
  if (game_rule[0x05] && !left) left = "handicap";
  return left;
}

const char* omc_bpp0_refusal(int field) {
  switch (field) {
  case 2: return "seed";
  case 3: return "match number";
  case 4: return "start frame";
  case 5: return "stage or time";
  case 6: return "seats";
  case 7: return "handicap";
  case 8: return "controls";
  case 9: return "controller ports";
  case 10: return "rules";
  case 11: return "hazards";
  case 12: return "item switch";
  case 13: return "Code Menu";
  case 14: return "held buttons";
  case 15: return "delay";
  case 16: return "start values";
  default: return "setup";
  }
}

int omc_bpp0_check(const char* mode, const void* record, size_t len, const void* setup, size_t setup_len,
                   uint8_t ports) {
  omc_bpp0_setup* s = (omc_bpp0_setup*)malloc(2 * sizeof *s);
  omc_bpp0_setup* other = s + 1;
  int r = -1, friends = mode && !strcmp(mode, OMC_BPP0_FRIENDS);
  if (s && mode && (friends || !strcmp(mode, OMC_BPP0_1V1)) && !omc_bpp0_setup_decode(s, (const uint8_t*)record, len) &&
      !(r = check_setup(s, ports))) {
    memcpy(other, s, sizeof *s);
    if (!friends) {
      omc_bpp0_rules(other);
      if (!s->hazards_off) omc_bpp0_stage_hazards(other);
    } else {
      /* The host's rules, if each is one the mode takes: else the field that holds it. */
      const char* left = omc_bpp0_friends_rules(other, s->set_rule, s->set_rule[0x0C], s->hazards_off);
      if (left) r = !strcmp(left, "hazards") ? 11 : 10;
    }
    if (!r) r = differs(s, other);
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

static size_t l1_body(const omc_bpp0_l1* l, const omc_bpp0_fighter* extra, int count, uint8_t* p) {
  uint8_t* start = p;
  int i;
  put32(p, l->game_frame), p += 4;
  for (i = 0; i < 3; i++, p += 4) put32(p, l->rng[i]);
  put32(p, l->timer), p += 4;
  *p++ = l->game_set ? 1 : 0;
  for (i = 0; i < count; i++) {
    const omc_bpp0_fighter* f = i < 2 ? &l->fighter[i] : &extra[i - 2];
    *p++ = f->found, *p++ = f->instance;
    put32(p, f->damage), put32(p + 4, f->stocks), put32(p + 8, f->x), put32(p + 12, f->y);
    put32(p + 16, f->status_kind), p += 20;
  }
  return (size_t)(p - start);
}

void omc_bpp0_l1_encode(const omc_bpp0_l1* l, uint8_t o[OMC_BPP0_L1_BYTES]) {
  memset(o, 0, OMC_BPP0_L1_BYTES);
  l1_body(l, NULL, 2, o + 1);
}

uint64_t omc_bpp0_l1_hash(const omc_bpp0_l1* l) {
  uint8_t b[OMC_BPP0_L1_BYTES];
  omc_bpp0_l1_encode(l, b);
  return omc_xxh3(b, sizeof b);
}

uint64_t omc_bpp0_group_hash(const omc_bpp0_group_l1* l) {
  uint8_t bytes[2 + 21 + 4 * 22] = {1, l->count};
  if (l->count <= 2) return omc_bpp0_l1_hash(&l->base);
  if (l->count > 4) return 0;
  return omc_xxh3(bytes, 2 + l1_body(&l->base, l->extra, l->count, bytes + 2));
}

int omc_bpp0_overtime_step(omc_bpp0_overtime* o, const omc_bpp0_l1* l, uint32_t frame) {
  /* Orca Live::OvertimeDraw (the same rule), shared so every build ends on its frame. */
  const uint32_t cap = (uint32_t)(sizeof o->clock / sizeof o->clock[0]);
  const uint32_t state[4] = {l->fighter[0].stocks, l->fighter[0].damage, l->fighter[1].stocks, l->fighter[1].damage};
  uint32_t run;
  while (o->n && o->last[1].frame >= frame) { /* a rollback took it back */
    o->last[1] = o->last[0];
    memset(&o->last[0], 0, sizeof o->last[0]);
    o->n--;
  }
  run = o->n ? o->last[1].run : 0;
  if (frame) {
    const uint32_t i = (frame - 1) % cap;
    if (o->clock[i].read && o->clock[i].frame == frame - 1 && o->clock[i].timer <= 1 && l->timer > o->clock[i].timer &&
        !l->game_set && run < OMC_BPP0_OVERTIME_LIMIT) {
      run = o->n && !memcmp(o->last[1].state, state, sizeof state) ? run + 1 : 1;
      o->last[0] = o->last[1];
      o->last[1].frame = frame, o->last[1].run = run;
      memcpy(o->last[1].state, state, sizeof state);
      if (o->n < 2) o->n++;
    }
  }
  o->clock[frame % cap].frame = frame, o->clock[frame % cap].timer = l->timer, o->clock[frame % cap].read = 1;
  return run >= OMC_BPP0_OVERTIME_LIMIT;
}

static int behind(const omc_port_result* a, const omc_port_result* b) {
  float da, db;
  if (a->stocks != b->stocks) return a->stocks < b->stocks;
  memcpy(&da, &a->damage_bits, 4), memcpy(&db, &b->damage_bits, 4);
  return da > db;
}

void omc_bpp0_place(omc_result* r, int drawn) {
  int i, j;
  for (i = 0; i < r->n_ports && i < OMC_MAX_PORTS; i++) {
    uint8_t place = 1;
    for (j = 0; !drawn && j < r->n_ports && j < OMC_MAX_PORTS; j++)
      if (j != i && behind(&r->ports[i], &r->ports[j])) place++;
    r->ports[i].placement = place;
  }
}

void omc_bpp0_place_teams(omc_result* r, const omc_bpp0_setup* setup, int drawn) {
  unsigned stocks[4] = {0};
  double damage[4] = {0};
  int i, j, groups = 0, group[4];
  if (r->n_ports > 4) return;
  for (i = 0; i < r->n_ports; ++i) {
    const omc_port_result* p = &r->ports[i];
    uint8_t team;
    float d;
    if (p->port >= 4) return;
    team = setup->ports[p->port].team;
    for (j = 0; j < i; ++j)
      if (team != 255 && setup->ports[r->ports[j].port].team == team) break;
    group[i] = j == i ? groups++ : group[j];
    stocks[group[i]] += p->stocks;
    memcpy(&d, &p->damage_bits, 4);
    damage[group[i]] += d;
  }
  for (i = 0; i < r->n_ports; ++i) {
    int t = group[i];
    r->ports[i].placement = 1;
    for (j = 0; !drawn && j < groups; ++j)
      if (stocks[j] > stocks[t] || (stocks[j] == stocks[t] && damage[j] < damage[t]))
        ++r->ports[i].placement;
  }
}

const omc_proof_column omc_bpp0_proof_columns[OMC_BPP0_PROOF_COLUMNS] = {
    {"game_frame", 4},   {"rng.main", 4},     {"rng.other", 4},     {"rng.libc", 4},
    {"timer", 4},        {"game_set", 1},     {"p0.found", 1},      {"p0.instance", 1},
    {"p0.damage", 4},    {"p0.stocks", 4},    {"p0.x", 4},          {"p0.y", 4},
    {"p0.status", 4},    {"p1.found", 1},     {"p1.instance", 1},   {"p1.damage", 4},
    {"p1.stocks", 4},    {"p1.x", 4},         {"p1.y", 4},          {"p1.status", 4},
};

void omc_bpp0_proof_row(const omc_bpp0_l1* l, uint8_t o[OMC_BPP0_PROOF_BYTES]) { l1_body(l, NULL, 2, o); }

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
