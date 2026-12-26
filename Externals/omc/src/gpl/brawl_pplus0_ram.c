/* The Brawl P+ profile's guest-memory readers and writers: setup, start values and the L1 checkpoint.
 * Ported from Brawl Online's core (GameplaySession.cpp CodeMenuValueLines, GameplayRollback.cpp
 * ReadFighterFields), which is GPL-2.0-or-later, so this file is too. It is its own library, omc-bpp0-ram,
 * linked only by the GPL Dolphin forks; libomc itself stays MIT OR Apache-2.0.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdlib.h>
#include <string.h>

#include "../bytes.h"
#include "omc/brawl_pplus0.h"
#include "omc/brawl_pplus0_addr.h"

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

#define CODE_MENU OMC_BPP0_CODE_MENU
#define CODE_MENU_BYTES OMC_BPP0_CODE_MENU_BYTES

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
  global = m32(&m, OMC_BPP0_GLOBAL);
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
  mcopy(&m, OMC_BPP0_PAD_CONFIG, s->pad_layout, sizeof s->pad_layout);
  mcopy(&m, OMC_BPP0_PAD_CONFIG + 0xB5, s->player_pad, 4);
  mcopy(&m, m32(&m, global + 0x1C), s->set_rule, sizeof s->set_rule);
  if (s->set_rule[5] != 2) memset(s->handicap, 0, sizeof s->handicap);
  s->hazards_off = m8(&m, mm + 0x29) & 0x20;
  mcopy(&m, mm + 0x30, s->item_switch, sizeof s->item_switch);
  s->n_code_menu = 0;
  bad = code_menu(s, &m);
  return m.bad || bad;
}

/* ---- start values ---- */

#define GAME_FRAME OMC_BPP0_GAME_FRAME

/* Start points: 4 words in place at Stage (*0x80B8A428) + 0x1B4. */
static const struct {
  const char* name;
  uint32_t addr;
} start_words[] = {
    {"frame_delta", GAME_FRAME + 0x0C},
    {"game_frame", GAME_FRAME + 0x04},
    {"persistent_frame", GAME_FRAME + 0x14},
    {"serial", OMC_BPP0_OBJECT_SERIAL},
};

static const char* const point_names[4] = {"start_point.0", "start_point.1", "start_point.2",
                                           "start_point.3"};

static const char* const rng_names[3] = {"rng.0", "rng.1", "rng.2"};
static const uint32_t rng_addr[3] = {OMC_BPP0_RNG_DEFAULT, OMC_BPP0_RNG_OTHER, OMC_BPP0_RNG_LIBC};

int omc_bpp0_start_from_ram(omc_bpp0_setup* s, omc_read_fn read, void* ctx) {
  return omc_bpp0_start_from_ram_ex(s, 0, read, ctx);
}

int omc_bpp0_start_from_ram_ex(omc_bpp0_setup* s, int rule, omc_read_fn read, void* ctx) {
  ram m = {0};
  uint32_t i, table;
  int bad = 0;
  m.fn = read, m.ctx = ctx;
  if (rule != 0 && rule != 1) return 1;
  s->n_start = 0;
  if (rule) bad |= omc_bpp0_add_value(s->start, &s->n_start, OMC_BPP0_START_MEMORY, 1);
  for (i = 0; i < 4; i++)
    bad |= omc_bpp0_add_value(s->start, &s->n_start, start_words[i].name, m32(&m, start_words[i].addr));
  bad |= omc_bpp0_add_value(s->start, &s->n_start, "app_frame", m32(&m, m32(&m, OMC_BPP0_APPLICATION) + 0x100));
  for (i = 0; i < 3; i++)
    bad |= omc_bpp0_add_value(s->start, &s->n_start, rng_names[i], m32(&m, rng_addr[i]));
  table = m32(&m, OMC_BPP0_STAGE) + 0x1B4;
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

/* Brawl Online 0.2.76, GameplayRollback::FillFreeMatchMemory and GameplaySession's
 * task IDs. All addresses, including guest links, are virtual MEM1/MEM2 addresses. */
static int in_ram(uint32_t a, uint32_t n) {
  return (a >= 0x80000000u && a < 0x81800000u && n <= 0x81800000u - a) ||
         (a >= 0x90000000u && a < 0x94000000u && n <= 0x94000000u - a);
}

static int match_heap(ram m, uint32_t p) {
  static const char* const names[] = {
      "Fighter1Instance", "Fighter2Instance", "Fighter3Instance", "Fighter4Instance",
      "FighterTechqniq", "ItemInstance", "StageInstance", "Physics", "InfoInstance"};
  char name[40];
  uint32_t i;
  for (i = 0; i < sizeof name; ++i) {
    if (!in_ram(p + i, 1)) return 0;
    name[i] = (char)m8(&m, p + i);
    if (!name[i]) break;
  }
  if (m.bad || i == sizeof name) return 0;
  for (i = 0; i < sizeof names / sizeof names[0]; ++i)
    if (!strcmp(name, names[i])) return 1;
  return 0;
}

static void fill(wram* o, uint32_t p, uint32_t n, uint8_t value) {
  uint8_t buf[4096];
  memset(buf, value, sizeof buf);
  while (n && !o->bad) {
    uint32_t chunk = n > sizeof buf ? (uint32_t)sizeof buf : n;
    if (o->fn(o->ctx, p, buf, chunk)) o->bad = 1;
    p += chunk, n -= chunk;
  }
}

/* One bit per aligned address. Validate the complete block walk, then consume
 * boundary bits along the free list. A repeated or interior pointer rejects
 * the whole pool before the first write. The CPU is stopped throughout. */
static void fill_pool(ram m, wram* o, uint32_t pool, uint32_t size) {
  enum { HEADER = 0x20 };
  uint32_t end = pool + size, sentinel, p, n;
  uint8_t* boundaries;
  if (size < 0x24 || !in_ram(pool, size) || pool % 4) return;
  sentinel = m32(&m, pool + 0x20);
  if (sentinel <= pool || sentinel % 4 || sentinel > end - HEADER ||
      m32(&m, sentinel + 4) || m.bad) return;
  boundaries = (uint8_t*)calloc((size + 31) / 32, 1);
  if (!boundaries) {
    o->bad = 1;
    return;
  }
  for (p = sentinel + HEADER; p != end; p += n) {
    if (end - p < HEADER || m32(&m, p) != pool) goto done;
    n = m32(&m, p + 4);
    if (n < HEADER || n % 4 || n > end - p) goto done;
    boundaries[(p - pool) / 32] |= (uint8_t)(1u << (((p - pool) / 4) % 8));
  }
  for (p = m32(&m, sentinel + 8); p && p != sentinel; p = m32(&m, p + 8)) {
    uint32_t off = p - pool, bit = 1u << ((off / 4) % 8);
    if (off >= size || off % 4 || !(boundaries[off / 32] & bit)) goto done;
    boundaries[off / 32] &= (uint8_t)~bit;
  }
  if (m.bad) goto done;
  /* Only validated free headers had their bit consumed. Walk by size again,
   * so no free-list link can be followed after writes have started. */
  for (p = sentinel + HEADER; p < end && !o->bad; p += n) {
    uint32_t off = p - pool;
    n = m32(&m, p + 4);
    if (m.bad || n < HEADER || n % 4 || n > end - p) break;
    if (!(boundaries[off / 32] & (1u << ((off / 4) % 8)))) fill(o, p + HEADER, n - HEADER, 0xCC);
  }
done:
  free(boundaries);
}

static void fill_match_memory(ram m, wram* o) {
  uint32_t i, branch, offset, target;
  for (i = 1; i < 0x48; ++i) {
    uint32_t a = OMC_BPP0_HEAP_INFOS + i * 16;
    ram entry = m;
    uint32_t name = m32(&entry, a), pool = m32(&entry, a + 4), size = m32(&entry, a + 8);
    if (!entry.bad && match_heap(entry, name)) fill_pool(entry, o, pool, size);
  }
  /* Only a relative, non-linking branch to a constructor hook loading 0x935F. */
  branch = m32(&m, OMC_BPP0_FIGHTER_CTOR);
  if (branch >> 26 != 18 || (branch & 3)) return;
  offset = branch & 0x03FFFFFFu;
  if (offset & 0x02000000u) offset |= 0xFC000000u;
  target = OMC_BPP0_FIGHTER_CTOR + offset;
  for (i = 0; i < 16 && in_ram(target + 4 * i, 4); ++i) {
    if ((m32(&m, target + 4 * i) & 0xFC1FFFFFu) == 0x3C00935Fu) {
      fill(o, OMC_BPP0_FIGHTER_VARIABLES, 4 * 0x880, 0);
      break;
    }
  }
}

#define KEPT_BASE 0x7FFF0000u
/* Walk the 17 active lists and the suspended list. At reset reserve every
 * already-kept ID before relocating earlier tasks in scheduler order. At the
 * barrier only raise the counter: an attack still refers to its original ID. */
static void task_counter(ram m, wram* o, uint32_t wanted, int reset) {
  enum { LISTS = 18, LIMIT = 4096, KEPT = 0x10000 };
  uint32_t sched = m32(&m, OMC_BPP0_TASK_SCHEDULER), i, j, p, n = 0, next = 0;
  uint8_t* kept = NULL;
  uint32_t* move = NULL;
  if (reset) {
    kept = (uint8_t*)calloc(KEPT, 1);
    move = (uint32_t*)malloc(LISTS * LIMIT * sizeof *move);
    if (!kept || !move) o->bad = 1;
  }
  if (m.bad || o->bad) goto done;
  if (in_ram(sched, 0x134)) {
    for (i = 0; i < LISTS; ++i) {
      p = m32(&m, sched + (i == 17 ? 0x130 : 0x14 + i * 4));
      for (j = 0; j < LIMIT && in_ram(p, 0x2C); ++j, p = m32(&m, p + 8)) {
        uint32_t id = m32(&m, p + 0x28);
        if (id >= KEPT_BASE) {
          if (reset && id < 0x80000000u) kept[id - KEPT_BASE] = 1;
        } else if (id >= wanted) {
          if (reset) move[n++] = p;
          else wanted = id + 1;
        }
      }
    }
  }
  if (m.bad) goto done;
  p32(o, OMC_BPP0_OBJECT_SERIAL, wanted);
  for (i = 0; i < n && !o->bad; ++i) {
    uint32_t addr = move[i] + 0x28;
    if (m32(&m, addr) >= KEPT_BASE) continue; /* shared tail or cycle, already moved */
    while (next < KEPT && kept[next]) ++next;
    if (m.bad || next == KEPT) {
      o->bad = 1;
      break;
    }
    p32(o, addr, KEPT_BASE + next++);
  }
done:
  if (m.bad) o->bad = 1;
  free(kept);
  free(move);
}

int omc_bpp0_seed_to_ram(const omc_bpp0_setup* s, int rule, omc_bpp0_seed_phase phase,
                         omc_read_fn read, omc_write_fn write, void* ctx) {
  ram m = {read, ctx, 0};
  wram o = {write, ctx, 0};
  uint32_t seeds[3], i;
  if ((rule != 0 && rule != 1) || (unsigned)phase > OMC_BPP0_STAGE_RESEED) return 1;
  if (rule && phase != OMC_BPP0_LOOP_START) fill_match_memory(m, &o);
  if (o.bad) return 1;
  omc_bpp0_match_seeds(s->session_seed, s->match_index, seeds);
  for (i = 0; i < 3; ++i) p32(&o, rng_addr[i], seeds[i]);
  if (phase != OMC_BPP0_STAGE_RESEED) {
    if (rule) task_counter(m, &o, 0x10000, 1);
    else p32(&o, OMC_BPP0_OBJECT_SERIAL, 0x10000);
  }
  return o.bad;
}

int omc_bpp0_start_to_ram(const omc_bpp0_setup* s, omc_read_fn read, omc_write_fn write, void* ctx) {
  return omc_bpp0_start_to_ram_ex(s, 0, read, write, ctx);
}

int omc_bpp0_start_to_ram_ex(const omc_bpp0_setup* s, int rule, omc_read_fn read,
                             omc_write_fn write, void* ctx) {
  ram m = {0};
  wram o = {0};
  const omc_bpp0_value* v;
  uint32_t seeds[3], i, j, app, table;
  m.fn = read, m.ctx = ctx, o.fn = write, o.ctx = ctx;
  if ((rule != 0 && rule != 1) || omc_bpp0_start_memory(s) != rule ||
      (rule && !find(s, "serial"))) return 1;
  app = m32(&m, OMC_BPP0_APPLICATION);
  table = m32(&m, OMC_BPP0_STAGE) + 0x1B4;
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
    if (rule && start_words[i].addr == OMC_BPP0_OBJECT_SERIAL)
      task_counter(m, &o, v->value, 0);
    else
      p32(&o, start_words[i].addr, v->value);
  }
  if ((v = find(s, "app_frame"))) p32(&o, app + 0x100, v->value);
  return o.bad;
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

static int read_l1(omc_bpp0_l1* l, omc_bpp0_group_l1* group, const omc_bpp0_setup* s,
                   omc_read_fn read, void* ctx) {
  ram m = {0};
  uint32_t mm, rule, entries, count, n = 0, i, seen = 0;
  int slot[4] = {-1, -1, -1, -1};
  m.fn = read, m.ctx = ctx;
  memset(l, 0, sizeof *l);
  l->fighter[0].instance = l->fighter[1].instance = 0xFF;
  for (i = 0; i < 4; i++)
    if (s->ports[i].state <= 1) {
      if (group || n < 2) slot[i] = (int)n;
      n++;
    }
  if (group) group->count = (uint8_t)n;
  l->game_frame = m32(&m, OMC_BPP0_GAME_FRAME + 4);
  l->rng[0] = m32(&m, OMC_BPP0_RNG_DEFAULT);
  l->rng[1] = m32(&m, OMC_BPP0_RNG_OTHER);
  l->rng[2] = m32(&m, OMC_BPP0_RNG_LIBC);
  mm = m32(&m, m32(&m, OMC_BPP0_GLOBAL) + 8);
  rule = m32(&m, m32(&m, m32(&m, OMC_BPP0_RULE_ROOT) + 4) + 0x54);
  if ((int32_t)m32(&m, mm + 0x20) > 0) {
    int32_t t = (int32_t)m32(&m, rule + 0xE0);
    l->timer = t > 1 ? (uint32_t)t : 1;
  }
  l->game_set = m8(&m, rule + 0x74) != 0;
  entries = m32(&m, OMC_BPP0_FT_ENTRIES);
  count = m32(&m, OMC_BPP0_FT_ENTRIES + 4);
  if (n > 9) n = 9;
  for (i = 0; i < n && i < count && !m.bad; i++) {
    uint32_t e = entries + i * OMC_BPP0_FT_ENTRY_SIZE, player = m32(&m, e + 0x58);
    if (m32(&m, e + 4) == 0xFFFFFFFFu || player >= 4 || slot[player] < 0 || seen >> player & 1)
      continue;
    seen |= 1u << player;
    if (slot[player] < 2) fighter(&l->fighter[slot[player]], e, &m);
    else fighter(&group->extra[slot[player] - 2], e, &m);
  }
  return m.bad;
}

int omc_bpp0_l1_from_ram(omc_bpp0_l1* l, const omc_bpp0_setup* s, omc_read_fn read, void* ctx) {
  return read_l1(l, NULL, s, read, ctx);
}

int omc_bpp0_group_from_ram(omc_bpp0_group_l1* l, const omc_bpp0_setup* s, omc_read_fn read, void* ctx) {
  memset(l, 0, sizeof *l);
  l->extra[0].instance = l->extra[1].instance = 0xff;
  return read_l1(&l->base, l, s, read, ctx);
}

int omc_bpp0_results_from_ram(omc_result* out, const omc_bpp0_setup* s, omc_read_fn read, void* ctx) {
  ram m = {0};
  uint32_t entries, count, seen = 0, i;
  omc_bpp0_fighter fighters[4] = {0};
  m.fn = read, m.ctx = ctx;
  entries = m32(&m, OMC_BPP0_FT_ENTRIES);
  count = m32(&m, OMC_BPP0_FT_ENTRIES + 4);
  for (i = 0; i < count && i < 9 && !m.bad; i++) {
    uint32_t e = entries + i * OMC_BPP0_FT_ENTRY_SIZE, port = m32(&m, e + 0x58);
    if (port >= 4 || (seen >> port & 1) || s->ports[port].state > 1 ||
        m32(&m, e + 4) == 0xFFFFFFFFu) continue;
    {
      uint32_t data = m32(&m, m32(&m, e + 0x28));
      fighters[port].damage = m32(&m, data + 0x24);
      fighters[port].stocks = m32(&m, data + 0x34);
    }
    seen |= 1u << port;
  }
  out->n_ports = 0;
  for (i = 0; i < 4; i++) {
    omc_port_result* p;
    if (s->ports[i].state > 1) continue;
    if (m.bad || !(seen >> i & 1)) return 1;
    p = &out->ports[out->n_ports++];
    p->port = (uint8_t)i;
    p->stocks = (uint8_t)(fighters[i].stocks > 255 ? 255 : fighters[i].stocks);
    p->damage_bits = fighters[i].damage;
  }
  return m.bad;
}
