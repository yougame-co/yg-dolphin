/* The match driver (omc/driver.h). SPDX-License-Identifier: MIT OR Apache-2.0 */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#endif
#include "omc/driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#define make_dir(p) _mkdir(p)
#else
#include <sys/stat.h>
#define make_dir(p) mkdir(p, 0755)
#endif

#include "launch.h"
#include "omc/identity.h"
#include "omc/udp.h"

#define MAX_RUN 40
#define MAX_PICKS 1024
#define MAX_SETUP 65536
#define LINGER_US 1000000u
#define MAX_VOUCHER 1024 /* bytes; a ticket line holds its hex */
#define MAX_PROOF (1u << 20) /* bytes in one proof row */
#define PROOF_COLUMN 4096u
#define REFUSED_US 3000000u /* a setup the session refuses this long is final: the match ends, the link is let go */
#define MAX_MODES 256        /* a comma list of mode names */
#define MAX_AUTO_DELAY 6    /* frames: the round trip's delay stops here (100 ms one way at 60 Hz) */

struct omc_drv {
  omc_drv_config c;
  omc_drv_host h;
  char profile[64], build[96], data_dir[512];
  /* The modes this side offers, a comma list in order (the session agrees on the host's first one both
   * offer, omc_peer().mode): worked out for each match. */
  char mode[MAX_MODES];
  char game_mode[MAX_MODES];  /* config.mode, kept: "" when the game set none */
  char code_modes[MAX_MODES]; /* config.code_modes: "" when none */
  omc_udp* udp;
  omc_link link;
  omc_clock clock;
  int have_link, link_used;
  omc_session* s;
  /* a ticket handed in (omc_drv_ticket): read in place of the environment */
  omc_vars vars;
  uint8_t voucher[MAX_VOUCHER]; /* OMC_VOUCHER, for the handed identity's seat 0 */
  size_t voucher_len;
  uint8_t seats, local_ports, all_ports;
  omc_identity me;
  int have_me, host, matchmade;
  /* this match */
  int connected, proposed, set_up, loaded, at_start, have_barrier, ready, started, over_sent;
  const char* over; /* NULL while on */
  char over_text[96];
  uint64_t ended_us;
  uint8_t mine[MAX_PICKS], theirs[MAX_PICKS], live[MAX_PICKS]; /* live: their newest SELECT or PROPOSAL */
  size_t mine_len, theirs_len, live_len;
  int have_theirs;
  uint8_t* setup;
  size_t setup_len;
  int32_t set_frame; /* where the match ended, -1 not yet */
  /* the plan */
  omc_drv_plan plan;
  omc_drv_run run[MAX_RUN];
  uint8_t* inputs; /* MAX_RUN * row */
  size_t row;
  int save_next;
  /* a replay (omc_drv_replay): the record played, the one written, and no session */
  omc_record *rp_in, *rp_out;
  char rp_path[1024];
  uint32_t rp_first, rp_last, rp_next, rp_hash; /* rp_hash: the next of rp_in's checkpoints */
  size_t rp_bytes;                              /* one recorded frame, every port */
  /* proof rows (OMC_PROOF=1 and host.proof) */
  int proof_on;
  uint8_t* proof;
  size_t proof_width; /* 0 until the record has its proof format */
  /* the host's setup, refused by the session (the mode's rules, the ports): since when, how often */
  uint64_t refused_since;
  unsigned refusals;
  /* input delay: auto_delay while config.delay is 0 and the player set none (omc_drv_set_delay) */
  int auto_delay;
  uint8_t delay_now;
};

static void note(omc_drv* d, const char* what, const char* text) {
  if (d->h.note) d->h.note(d->h.ctx, what, text ? text : "");
}

static void copy(char* out, size_t cap, const char* in) {
  size_t n = in ? strlen(in) : 0;
  if (n >= cap) n = cap - 1;
  if (n) memcpy(out, in, n);
  out[n] = 0;
}

#define hex omc_hex

static const char* env(const char* name) {
  const char* v = getenv(name);
  return v && *v ? v : NULL;
}

/* The launcher's variable: from the ticket handed in, else the environment. */
static const char* var(const omc_drv* d, const char* name) {
  return d->vars.n ? omc_vars_get(&d->vars, name) : env(name);
}

/* The first mode of a comma list. */
static void first_mode(char* out, size_t cap, const char* list) {
  size_t n = strcspn(list, ",");
  copy(out, n + 1 < cap ? n + 1 : cap, list);
}

/* A ticket that did not come from a queue: the YouGame library writes its find mode as OMC_MODE for a friend's
 * room, a page room or an invite ("friend", "room", "invite"), and the site's queue name for a room code is
 * "private". Such a match offers config.code_modes, as a match by code does. */
static int room_ticket(const char* m) {
  return m && (!strcmp(m, "friend") || !strcmp(m, "room") || !strcmp(m, "invite") || !strcmp(m, "private"));
}

/* Each mode of the list, in order, with the same fingerprint; an empty or repeated name is skipped. */
static void offer_modes(omc_drv* d, const uint8_t fp[32]) {
  const char* p = d->mode;
  while (*p) {
    size_t n = strcspn(p, ",");
    const char* q;
    char name[64];
    int repeated = 0;
    for (q = d->mode; q < p && !repeated; q += strcspn(q, ",") + 1)
      repeated = strcspn(q, ",") == n && !memcmp(q, p, n);
    if (n && n < sizeof name && !repeated) {
      memcpy(name, p, n), name[n] = 0;
      omc_offer_mode(d->s, name, fp);
    }
    p += n + (p[n] == ',');
  }
}

static int popcount(uint8_t v) {
  int n = 0;
  for (; v; v &= (uint8_t)(v - 1)) n++;
  return n;
}

static void to_hex(const uint8_t* b, size_t n, char* out) {
  static const char digits[] = "0123456789abcdef";
  size_t i;
  for (i = 0; i < n; i++) out[2 * i] = digits[b[i] >> 4], out[2 * i + 1] = digits[b[i] & 15];
  out[2 * n] = 0;
}

/* ---- records and receipts ---- */

/* One frame's proof row into r. The first row sets the width and the columns ("proof+<offset>"). */
static void add_proof(omc_drv* d, omc_record* r, uint32_t frame) {
  size_t n;
  if (!d->proof_on || !r) return;
  if (!d->proof && !(d->proof = (uint8_t*)malloc(MAX_PROOF))) { d->proof_on = 0; return; }
  n = d->h.proof(d->h.ctx, frame, d->proof, MAX_PROOF);
  if (!n) return;
  if (n > MAX_PROOF) n = MAX_PROOF;
  if (!d->proof_width) {
    omc_proof_column cols[MAX_PROOF / PROOF_COLUMN];
    char names[MAX_PROOF / PROOF_COLUMN][24];
    size_t at;
    int k = 0;
    for (at = 0; at < n; at += PROOF_COLUMN, k++) {
      snprintf(names[k], sizeof names[k], "proof+%u", (unsigned)at);
      cols[k].name = names[k], cols[k].bytes = (uint16_t)(n - at < PROOF_COLUMN ? n - at : PROOF_COLUMN);
    }
    if (omc_record_proof_format(r, frame, cols, k)) { d->proof_on = 0; return; }
    d->proof_width = n;
  }
  if (n < d->proof_width) memset(d->proof + n, 0, d->proof_width - n);
  omc_record_add_proof(r, frame, d->proof);
}

static void save_file(omc_drv* d, const char* dir, const char* ext, const void* data, size_t len,
                      const omc_record* r, char* path, size_t cap) {
  time_t t = time(NULL);
  struct tm* g = gmtime(&t);
  char stamp[32];
  FILE* f;
  path[0] = 0;
  if (!d->data_dir[0]) return;
  strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", g);
  {
    size_t n = strlen(d->data_dir);
    const char* sep = d->data_dir[n - 1] == '/' || d->data_dir[n - 1] == '\\' ? "" : "/";
    snprintf(path, cap, "%s%s%s", d->data_dir, sep, dir);
    make_dir(path); /* there already is fine */
    snprintf(path, cap, "%s%s%s/%s-%s%s", d->data_dir, sep, dir, stamp, d->host ? "host" : "guest", ext);
  }
  if (r) {
    if (omc_record_save_file(r, path)) path[0] = 0;
    return;
  }
  if (!(f = fopen(path, "wb"))) { path[0] = 0; return; }
  if (fwrite(data, 1, len, f) != len) path[0] = 0;
  if (fclose(f)) path[0] = 0;
}

static void finish_match(omc_drv* d, const char* over, const char* text) {
  char path[700];
  const void* receipt;
  size_t len = 0;
  if (d->over) return;
  d->over = over;
  copy(d->over_text, sizeof d->over_text, text);
  d->ended_us = omc_clock_now_us(d->clock);
  if (d->setup) {
    omc_record* r = omc_session_record(d->s);
    if (r) {
      omc_record_set(r, "build", d->build);
      save_file(d, "Records", ".omr", NULL, 0, r, path, sizeof path);
      if (path[0]) note(d, "record", path);
    }
  }
  if ((receipt = omc_session_receipt(d->s, &len)) && len) {
    if (d->h.receipt) {
      d->h.receipt(d->h.ctx, (const uint8_t*)receipt, len);
    } else {
      save_file(d, "Receipts", ".receipt", receipt, len, NULL, path, sizeof path);
      if (path[0]) note(d, "receipt", path);
    }
  }
  note(d, "over", text);
}

/* ---- a replay (HARNESS.md `replay`): the record's inputs on every port, no network ---- */

static void replay_free(omc_drv* d) {
  omc_record_free(d->rp_in), omc_record_free(d->rp_out);
  d->rp_in = d->rp_out = NULL;
}

static void finish_replay(omc_drv* d, const char* over, const char* text) {
  char path[1024];
  if (d->over) return;
  d->over = over;
  copy(d->over_text, sizeof d->over_text, text);
  path[0] = 0;
  if (d->rp_path[0]) {
    if (!omc_record_save_file(d->rp_out, d->rp_path)) copy(path, sizeof path, d->rp_path);
  } else {
    save_file(d, "Replays", ".omr", NULL, 0, d->rp_out, path, sizeof path);
  }
  if (path[0]) note(d, "record", path);
  else if (d->rp_path[0] || d->data_dir[0]) copy(d->over_text, sizeof d->over_text, "The replay's record could not be saved");
  note(d, "over", d->over_text);
}

/* After `frame` ran: its input, its checkpoint if the record has one there (or hash_every), its proof row. */
static void replay_after(omc_drv* d, uint32_t frame) {
  uint32_t every = d->c.hash_every ? d->c.hash_every : 30, at;
  int recorded = 0;
  if (!d->started || d->over || frame < d->rp_first || frame > d->rp_last) return;
  omc_record_add_input(d->rp_out, frame, omc_record_input(d->rp_in, frame));
  while (!omc_record_hash_at(d->rp_in, d->rp_hash, &at, NULL)) {
    if (at >= frame) {
      recorded = at == frame;
      break;
    }
    d->rp_hash++;
  }
  if (frame % every == 0 || (recorded && at == frame)) omc_record_add_hash(d->rp_out, frame, d->h.hash(d->h.ctx));
  add_proof(d, d->rp_out, frame);
  if (frame == d->rp_last) finish_replay(d, "result", "The record ended");
}

static const omc_drv_plan* replay_frame(omc_drv* d) {
  uint32_t f;
  d->plan.active = !d->over;
  if (d->over) return &d->plan;
  if (!d->loaded) {
    if (d->h.load(d->h.ctx, d->setup, d->setup_len)) {
      finish_replay(d, "left:error", "This record can't be loaded");
      return &d->plan;
    }
    d->loaded = 1;
  }
  if (!d->started) { /* as a guest: the game at its start, then the recorded start values */
    if (d->h.barrier) {
      uint8_t* own = (uint8_t*)malloc(MAX_SETUP);
      size_t len = 0;
      int there = d->h.barrier(d->h.ctx, own, own ? MAX_SETUP : 0, &len);
      if (there && own && len && len <= MAX_SETUP) /* the build's own start, read before the record's goes in */
        omc_record_set_setup(d->rp_out, own, len);
      free(own);
      if (!there) return &d->plan;
    }
    if (d->h.start ? d->h.start(d->h.ctx, d->setup, d->setup_len) : d->h.load(d->h.ctx, d->setup, d->setup_len)) {
      finish_replay(d, "left:error", "This record's start can't be applied");
      return &d->plan;
    }
    omc_record_set_start_l1(d->rp_out, d->h.hash(d->h.ctx));
    d->at_start = d->ready = d->started = 1;
    note(d, "playing", "");
    return &d->plan; /* frames from the next call, as after a live start */
  }
  if (d->rp_next > d->rp_last) return &d->plan; /* all handed out: it ends at omc_drv_after(last) */
  f = d->rp_next++;
  memset(d->inputs, 0, d->row);
  memcpy(d->inputs, omc_record_input(d->rp_in, f), d->rp_bytes);
  if (d->h.run) {
    d->h.run(d->h.ctx, f, d->inputs, 0);
    replay_after(d, f);
    return &d->plan;
  }
  d->run[0].frame = f, d->run[0].inputs = d->inputs, d->run[0].rolling_back = 0;
  d->run[0].save = 0; /* nothing rolls back */
  d->plan.n = 1;
  return &d->plan;
}

/* ---- the session ---- */

static void fingerprint(const omc_drv* d, uint8_t fp[32]) {
  size_t n = 0;
  memset(fp, 0, 32);
  if (d->c.fingerprint) { memcpy(fp, d->c.fingerprint, 32); return; }
  if (var(d, "OMC_FINGERPRINT") && !hex(var(d, "OMC_FINGERPRINT"), fp, 32, &n) && n == 32) return;
  memset(fp, 0, 32); /* none offered (game_dir hashing: P2) */
}

static int open_session(omc_drv* d, const uint8_t* secret, size_t secret_len) {
  omc_config c;
  uint8_t fp[32];
  replay_free(d); /* a replay that ended gives way to the match */
  memset(&c, 0, sizeof c);
  c.host = d->host;
  c.secret = secret, c.secret_len = secret_len;
  c.name = var(d, "OMC_PLAYER_NAME"); /* NULL: the session reads the environment, else "Player" */
  c.equiv = var(d, "OMC_EQUIV");      /* the matchmaker's equivalence group; a ticket without one has none */
  if (!c.equiv && d->vars.n) c.equiv = "";
  c.profile = d->profile, c.build = d->build;
  c.input_bytes = d->c.pad_bytes, c.first_frame = d->c.first_frame;
  c.hash_every = d->c.hash_every ? d->c.hash_every : 30;
  c.frame_us = d->c.frame_us ? d->c.frame_us : 16683;
  d->delay_now = d->auto_delay ? 1 : d->c.delay; /* auto: 1 frame until the round trip is known */
  c.delay = d->delay_now, c.max_prediction = d->c.max_prediction;
  if (d->have_link) c.send = d->link.send, c.ctx = d->link.ctx, d->link_used = 1;
  else c.send = omc_udp_send, c.ctx = d->udp;
  c.check = d->c.check, c.clean = d->c.clean;
  c.meet_us = d->matchmade ? OMC_MEET_US : 0;
  c.unix_time = (uint64_t)time(NULL);
  /* A match by code (no ticket) offers config.code_modes when the game gave them. Else the game's own mode
   * wins; the launcher's queue name (OMC_MODE) fills in only when it set none, else "1v1". Each may be a
   * comma list, offered in order. Worked out for every match, so one ticket's mode never carries over. */
  copy(d->mode, sizeof d->mode,
       (!d->matchmade || room_ticket(var(d, "OMC_MODE"))) && d->code_modes[0] ? d->code_modes
       : d->game_mode[0]                 ? d->game_mode
       : var(d, "OMC_MODE")              ? var(d, "OMC_MODE")
                                         : "1v1");
  d->seats = var(d, "OMC_SEATS") ? (uint8_t)atoi(var(d, "OMC_SEATS")) : d->c.local_players;
  if (!d->seats || d->seats > 4) d->seats = 1;
  d->local_ports = 0, d->all_ports = 0;
  d->have_me = !omc_identity_with_voucher(&d->me, var(d, "OMC_IDENTITY"), var(d, "OMC_VOUCHER"), d->profile,
                                          d->voucher, sizeof d->voucher, &d->voucher_len);
  if (!d->have_me) { /* no player key handed over: a guest key made for this match signs it, so every match
                        still ends with a receipt (IDENTITY.md) */
    omc_key guest;
    d->have_me = !omc_key_new(&guest) && !omc_identity_new(&d->me, NULL) &&
                 !omc_seat_sign(&d->me.seats[0], &guest, d->profile, d->me.session.id, 0, c.unix_time + 4 * 3600);
    if (d->have_me) d->me.n_seats = 1;
  }
  c.me = d->have_me ? &d->me : NULL;
  if (!(d->s = omc_session_new(&c)) && c.me) c.me = NULL, d->s = omc_session_new(&c); /* play unsigned */
  if (!d->s) return 1;
  fingerprint(d, fp);
  offer_modes(d, fp);
  d->set_frame = -1;
  d->over = NULL, d->over_text[0] = 0; /* the last match's end stays readable until a new one */
  d->proof_on = d->h.proof && env("OMC_PROOF") && !strcmp(env("OMC_PROOF"), "1"), d->proof_width = 0;
  note(d, "meeting", d->host ? "Waiting for the other player" : "Joining");
  return 0;
}

static void close_session(omc_drv* d) {
  omc_session_free(d->s), d->s = NULL;
  omc_udp_free(d->udp), d->udp = NULL;
  if (d->have_link && d->link_used && d->link.done) d->link.done(d->link.ctx);
  if (d->link_used) {
    d->have_link = d->link_used = 0;
    memset(&d->clock, 0, sizeof d->clock);
  }
  memset(&d->vars, 0, sizeof d->vars); /* the ticket's secret goes with the match */
  free(d->setup), d->setup = NULL, d->setup_len = 0;
  d->connected = d->proposed = d->set_up = d->loaded = d->at_start = d->have_barrier = 0;
  d->ready = d->started = d->over_sent = 0;
  d->have_theirs = 0, d->mine_len = d->theirs_len = d->live_len = 0, d->ended_us = 0;
  d->refused_since = 0, d->refusals = 0;
}

/* The launcher's go (omc-client, the YouGame app): the same variables BO and Orca read. */
static int open_matchmade(omc_drv* d, const char** why) {
  uint8_t secret[64], id[64], key[64];
  size_t n = 0, idn = 0, keyn = 0;
  const char *machine = var(d, "OMC_MACHINE"), *list = var(d, "OMC_PEERS"), *relay = var(d, "OMC_RELAY");
  char peers[4][64];
  const char* addr[4];
  int np = omc_peers_read(list, peers), direct = 0, relayed = 0, i;
  if (hex(var(d, "OMC_SECRET"), secret, sizeof secret, &n) || n < OMC_SECRET) return *why = "OMC_SECRET: 10 to 64 bytes, hex", 1;
  d->host = machine && !strcmp(machine, "0");
  d->matchmade = 1;
  if (d->have_link) /* the launcher's link reaches the other player: no socket, no peers */
    return open_session(d, secret, n) ? (*why = "the session can't be opened", 1) : 0;
  if (!(d->udp = omc_udp_open((uint16_t)(var(d, "OMC_UDP_PORT") ? atoi(var(d, "OMC_UDP_PORT")) : 0))))
    return *why = "the port can't be opened", 1;
  for (i = 0; i < np; i++) addr[i] = peers[i];
  direct = np > 0 && !omc_udp_peers(d->udp, addr, np);
  if (relay && !hex(var(d, "OMC_TICKET_ID"), id, sizeof id, &idn) && !hex(var(d, "OMC_RELAY_KEY"), key, sizeof key, &keyn))
    relayed = !omc_udp_relay(d->udp, relay, id, idn, d->host ? 0 : 1, key, keyn);
  if (!direct && !relayed) return *why = "the matchmaker's go has no way to reach the other player", 1;
  if (open_session(d, secret, n)) return *why = "the session can't be opened", 1;
  return 0;
}

/* ---- public ---- */

omc_drv* omc_drv_new(const omc_drv_config* c, const omc_drv_host* h, const char** why) {
  const char* ignored;
  omc_drv* d;
  if (!why) why = &ignored;
  *why = NULL;
  omc_drv_config cc;
  omc_drv_host hh;
  if (!c || !h || !c->size || !h->size) return *why = "set config.size and host.size to their sizeof", NULL;
  /* a game built against an older driver.h hands in shorter structs: the rest stays zero */
  memset(&cc, 0, sizeof cc), memcpy(&cc, c, c->size < sizeof cc ? c->size : sizeof cc);
  memset(&hh, 0, sizeof hh), memcpy(&hh, h, h->size < sizeof hh ? h->size : sizeof hh);
  if (!cc.profile) return *why = "no profile", NULL;
  if (!cc.pad_bytes || !hh.load || !hh.hash || !hh.over) return *why = "pad_bytes, load, hash and over", NULL;
  if (!(d = (omc_drv*)calloc(1, sizeof *d))) return *why = "no memory", NULL;
  d->c = cc, d->h = hh, c = &d->c, h = &d->h;
  copy(d->profile, sizeof d->profile, c->profile);
  copy(d->game_mode, sizeof d->game_mode, c->mode);
  copy(d->code_modes, sizeof d->code_modes, c->code_modes);
  copy(d->mode, sizeof d->mode, c->mode ? c->mode : env("OMC_MODE") ? env("OMC_MODE") : "1v1");
  d->auto_delay = !c->delay;
  copy(d->build, sizeof d->build, c->build ? c->build : "");
  copy(d->data_dir, sizeof d->data_dir, h->data_dir ? h->data_dir : env("OMC_DATA_DIR"));
  d->row = (size_t)c->pad_bytes * 8; /* up to 8 ports */
  if (!(d->inputs = (uint8_t*)malloc(MAX_RUN * d->row))) return free(d), *why = "no memory", NULL;
  d->plan.run = d->run;
  if (env("OMC_REPLAY")) {
    if (omc_drv_replay(d, env("OMC_REPLAY"), -1)) *why = "OMC_REPLAY is no record this build can play";
  } else if (env("OMC_SECRET")) {
    if (open_matchmade(d, why)) close_session(d);
  } else if (env("OMC_JOIN_CODE")) {
    if (omc_drv_join_code(d, env("OMC_JOIN_CODE"))) *why = "OMC_JOIN_CODE is not a join code";
  }
  return d;
}

void omc_drv_free(omc_drv* d) {
  if (!d) return;
  omc_drv_leave(d);
  close_session(d), replay_free(d);
  if (d->have_link && d->link.done) d->link.done(d->link.ctx);
  free(d->inputs), free(d->proof), free(d);
}

int omc_drv_ticket(omc_drv* d, const void* bytes, size_t len) {
  /* The same variables as the environment, kept here: the process environment is never touched. */
  const char* why = NULL;
  if (!d || !bytes || d->s) return 1;
  if (omc_vars_read(&d->vars, bytes, len) || !d->vars.n) return 1; /* a line it can't keep: refused whole */
  return open_matchmade(d, &why) ? (close_session(d), 1) : 0;
}

int omc_drv_link(omc_drv* d, const omc_link* link) {
  omc_clock host = {0};
  return omc_drv_link_clock(d, link, host);
}

int omc_drv_link_clock(omc_drv* d, const omc_link* link, omc_clock clock) {
  if (!d || !link || !link->send || !link->read || d->s) return 1;
  if (d->have_link && d->link.done) d->link.done(d->link.ctx); /* replaced before it was used */
  d->clock = clock;
  d->link = *link, d->have_link = 1, d->link_used = 0;
  return 0;
}

int omc_drv_host_code(omc_drv* d, char code[64]) {
  if (!d || d->s || d->have_link) return 1; /* a link's matches come from its launcher */
  d->host = 1, d->matchmade = 0;
  if (!(d->udp = omc_udp_host(0, NULL, code))) return 1;
  return open_session(d, (const uint8_t*)omc_udp_secret(d->udp), OMC_SECRET) ? (close_session(d), 1) : 0;
}

int omc_drv_join_code(omc_drv* d, const char* code) {
  uint8_t secret[OMC_SECRET];
  if (!d || d->s) return 1;
  d->host = 0, d->matchmade = 0;
  if (d->have_link)
    return omc_code_secret(code, secret) || open_session(d, secret, OMC_SECRET) ? (close_session(d), 1) : 0;
  if (!(d->udp = omc_udp_join(code))) return 1;
  return open_session(d, (const uint8_t*)omc_udp_secret(d->udp), OMC_SECRET) ? (close_session(d), 1) : 0;
}

int omc_drv_replay(omc_drv* d, const char* path, int port) {
  omc_record* in;
  const uint8_t* setup;
  const char* v;
  size_t len = 0;
  uint8_t ports[OMC_MAX_PORTS], fp[32], zero[32] = {0};
  char fp_hex[65], mode[64];
  uint32_t first = 0, frames = 0;
  uint16_t bytes = 0;
  int n = 0, i;
  (void)port; /* the record plays every port */
  if (!d || d->s || !path || !(in = omc_record_load_file(path))) return 1;
  setup = omc_record_setup(in, &len);
  if (!setup || !len || omc_record_inputs(in, &first, &frames, ports, &n, &bytes) || !frames || n < 1 ||
      n > 8 || bytes != d->c.pad_bytes) {
    omc_record_free(in);
    return 1;
  }
  close_session(d), replay_free(d); /* from nothing: no picks, no setup, no session */
  d->rp_in = in;
  if (!(d->rp_out = omc_record_new()) || !(d->setup = (uint8_t*)malloc(len))) return replay_free(d), 1;
  memcpy(d->setup, setup, len), d->setup_len = len;
  d->rp_first = d->rp_next = first, d->rp_last = first + frames - 1, d->rp_hash = 0;
  d->rp_bytes = (size_t)n * bytes;
  d->host = 0, d->matchmade = 0, d->set_frame = -1, d->over = NULL, d->over_text[0] = 0;
  for (d->local_ports = 0, i = 0; i < n; i++) d->local_ports |= (uint8_t)(ports[i] < 8 ? 1u << ports[i] : 0);
  d->all_ports = d->local_ports;
  copy(d->rp_path, sizeof d->rp_path, env("OMC_OUT"));
  d->proof_on = d->h.proof && (v = env("OMC_PROOF")) && !strcmp(v, "1"), d->proof_width = 0;
  /* what this build played: its own fingerprint, not the record's */
  omc_record_set(d->rp_out, "contract", omc_record_get(in, "contract") ? omc_record_get(in, "contract") : "omc-0");
  omc_record_set(d->rp_out, "profile", d->profile);
  first_mode(mode, sizeof mode, d->mode); /* a record names the mode it played; else this side's first */
  omc_record_set(d->rp_out, "mode", omc_record_get(in, "mode") ? omc_record_get(in, "mode") : mode);
  fingerprint(d, fp);
  if (memcmp(fp, zero, 32)) to_hex(fp, 32, fp_hex), omc_record_set(d->rp_out, "fingerprint", fp_hex);
  omc_record_set(d->rp_out, "build", d->build);
  omc_record_set_setup(d->rp_out, setup, len); /* replaced by the build's own, when barrier writes one */
  omc_record_input_format(d->rp_out, first, ports, n, bytes);
  note(d, "loading", "Playing a record back");
  return 0;
}

void omc_drv_leave(omc_drv* d) {
  int n;
  if (d && !d->s && d->rp_out && !d->over) finish_replay(d, "left:quit", "You left the replay");
  if (!d || !d->s || d->over) return;
  omc_leave(d->s, "quit");
  omc_update(d->s, omc_clock_now_us(d->clock), &n); /* sends it */
  finish_match(d, "left:quit", "You left the match");
}

static void poll_net(omc_drv* d) {
  if (d->have_link && d->link_used) omc_link_poll_clock(&d->link, d->s, 0, d->clock);
  else if (d->udp) omc_udp_poll(d->udp, d->s, 0);
}

void omc_drv_poll(omc_drv* d) {
  if (d && d->s) poll_net(d);
}

/* Why the session refused the host's setup, in words for the log and the over text. */
static void refusal(omc_drv* d, const uint8_t* rec, size_t len, uint8_t ports, char* out, size_t cap) {
  omc_peer_info p;
  char first[64];
  const char* mode = !omc_peer(d->s, &p) && p.mode ? p.mode : (first_mode(first, sizeof first, d->mode), first);
  int field = len && d->c.check ? d->c.check(mode, rec, len, NULL, 0, ports) : 0;
  const char* name = field && d->c.refusal ? d->c.refusal(field) : NULL;
  if (!len) snprintf(out, cap, "the game wrote no setup");
  else if (field && name) snprintf(out, cap, "mode %s refuses its %s", mode, name);
  else if (field) snprintf(out, cap, "mode %s refuses it", mode);
  else snprintf(out, cap, "the session took no setup of %u bytes", (unsigned)len);
}

static void set_up(omc_drv* d) {
  uint8_t* buf;
  size_t len;
  uint8_t theirs_seats, host_ports, guest_ports;
  size_t skip;
  uint64_t now;
  char why[64], text[96];
  if (!d->host || !d->connected || d->set_up || d->over || !d->mine_len || !d->have_theirs || !d->theirs_len) return;
  /* Picks travel bare when they say their own seat count (picks_seats_at), else as [seats][the game's picks].
   * The host gives its players the low ports. */
  theirs_seats = d->c.picks_seats_at ? (d->theirs_len >= d->c.picks_seats_at ? d->theirs[d->c.picks_seats_at - 1] : 1)
                                     : d->theirs[0];
  if (!theirs_seats || theirs_seats > 4) theirs_seats = 1;
  host_ports = (uint8_t)((1u << d->seats) - 1);
  guest_ports = (uint8_t)(((1u << theirs_seats) - 1) << d->seats);
  if (!(buf = (uint8_t*)malloc(MAX_SETUP))) return;
  skip = d->c.picks_seats_at ? 0 : 1;
  len = d->h.setup ? d->h.setup(d->h.ctx, d->mine, d->mine_len, d->theirs + skip, d->theirs_len - skip, buf, MAX_SETUP)
                   : (memcpy(buf, d->mine, d->mine_len), d->mine_len);
  if (len && !omc_setup(d->s, buf, len, host_ports, guest_ports)) {
    d->set_up = 1;
    free(buf);
    return;
  }
  /* Refused (the mode's rules, the ports) or none written. The game may still change it for a moment
   * (a pick it fixes up), so it is tried every frame for REFUSED_US; then the match ends here, with one
   * log line, the reason in the over text, LEAVE "refused" to the guest, and the link let go (done(),
   * once, at close_session) so the launcher searches again. It never sits silent in the lobby. */
  now = omc_clock_now_us(d->clock);
  if (!d->refusals++) d->refused_since = now;
  if (now - d->refused_since < REFUSED_US) {
    free(buf);
    return;
  }
  refusal(d, buf, len, (uint8_t)(host_ports | guest_ports), why, sizeof why);
  free(buf);
  fprintf(stderr, "omc: the match's setup was refused %u times in %.1f s (%s): the match ends\n", d->refusals,
          (double)(now - d->refused_since) / 1e6, why);
  fflush(stderr);
  if (d->matchmade && !d->link_used) omc_didnt_start(d->s, "setup-refused"); /* omc-client: search again */
  omc_leave(d->s, "refused");
  snprintf(text, sizeof text, "refused:setup (%s)", why);
  finish_match(d, "refused", text);
}

static void keep_setup(omc_drv* d, const omc_event* e) {
  free(d->setup);
  d->setup = (uint8_t*)malloc(e->len ? e->len : 1);
  if (d->setup) memcpy(d->setup, e->data, e->len), d->setup_len = e->len;
}

static void refuse_start(omc_drv* d) {
  omc_leave(d->s, "error"), finish_match(d, "left:error", "The match's start was refused");
}

/* From the loaded setup to ready: once the game is at its start (host.barrier, else at once), the host
 * sends the barrier record and the guest applies it; then both send their start hash. */
static void reach_start(omc_drv* d) {
  uint8_t* buf = NULL;
  size_t len = 0;
  if (!d->loaded || d->ready || d->over) return;
  if (!d->at_start) {
    if (d->h.barrier) {
      if (d->host && !(buf = (uint8_t*)malloc(MAX_SETUP))) return;
      if (!d->h.barrier(d->h.ctx, buf, buf ? MAX_SETUP : 0, &len)) {
        free(buf);
        return;
      }
      if (d->host && len) { /* the barrier record is the match from here on */
        uint8_t* grown = (uint8_t*)realloc(buf, len);
        free(d->setup), d->setup = grown ? grown : buf, d->setup_len = len, buf = NULL;
      }
      free(buf);
    }
    d->at_start = 1;
  }
  if (d->host) {
    if (omc_barrier(d->s, d->setup, d->setup_len) || omc_ready(d->s, d->h.hash(d->h.ctx))) refuse_start(d);
    else d->ready = 1;
  } else if (d->have_barrier) {
    if ((d->h.start ? d->h.start(d->h.ctx, d->setup, d->setup_len) : d->h.load(d->h.ctx, d->setup, d->setup_len)) ||
        omc_ready(d->s, d->h.hash(d->h.ctx)))
      refuse_start(d);
    else d->ready = 1;
  }
}

static void on_event(omc_drv* d, const omc_event* e) {
  char text[96];
  switch (e->type) {
    case OMC_CONNECTED: d->connected = 1, note(d, "connected", "Connected"); break;
    case OMC_SELECT: /* never binding: shown, and never over the PROPOSAL they committed to */
      if (d->have_theirs || e->len > MAX_PICKS) break;
      memcpy(d->live, e->data, e->len), d->live_len = e->len;
      note(d, "their-pick", "The other player is choosing");
      break;
    case OMC_PROPOSAL: /* the guest's committed picks: [seats][picks], or bare with picks_seats_at */
      if (e->len > MAX_PICKS) break;
      memcpy(d->theirs, e->data, e->len), d->theirs_len = e->len, d->have_theirs = 1;
      memcpy(d->live, e->data, e->len), d->live_len = e->len;
      note(d, "their-pick", "The other player picked");
      break;
    case OMC_SETUP:
      d->local_ports = e->ports, d->all_ports = (uint8_t)(e->ports | e->their_ports);
      keep_setup(d, e);
      if (!d->setup || d->h.load(d->h.ctx, d->setup, d->setup_len)) {
        omc_leave(d->s, "error");
        finish_match(d, "left:error", "This match can't be loaded");
        break;
      }
      d->loaded = 1;
      if (!d->host) omc_accept(d->s);
      note(d, "loading", "Loading the match");
      reach_start(d);
      break;
    case OMC_BARRIER:
      keep_setup(d, e); /* now with the values only a loaded match has */
      d->have_barrier = d->setup != NULL;
      reach_start(d);
      break;
    case OMC_START: d->started = 1, note(d, "playing", ""); break;
    case OMC_RESULT: finish_match(d, "result", "Match over"); break;
    case OMC_DESYNC:
      snprintf(text, sizeof text, "This match doesn't count: the two games drifted apart (frame %u)", e->frame);
      finish_match(d, "desync", text);
      break;
    case OMC_LEFT:
      snprintf(text, sizeof text, "left:%s", e->text ? e->text : "");
      finish_match(d, "left", text);
      break;
    case OMC_REJECTED:
      snprintf(text, sizeof text, "refused:%s", e->text ? e->text : "");
      finish_match(d, "refused", text);
      break;
    case OMC_SLOW: note(d, "slow", "Waiting for the other player"); break;
    default: break;
  }
}

/* Orca's DelayForOneWay: ceil(one way / frame + 0.25), the frames one way takes at the match's frame rate plus a
 * quarter frame of margin, rounded up, at least 1, at most MAX_AUTO_DELAY (30 ms one way at 60 Hz: 3; 60 ms: 4).
 * Not static: tests/test_driver.c checks it. */
uint8_t omc_drv_delay_for_one_way(uint32_t one_way_us, uint32_t frame_us);
uint8_t omc_drv_delay_for_one_way(uint32_t one_way_us, uint32_t frame_us) {
  uint64_t f, q;
  if (!frame_us) frame_us = 16683;
  q = (uint64_t)frame_us * 4; /* ceil((4 * one_way + frame) / (4 * frame)), in integers */
  f = ((uint64_t)one_way_us * 4 + frame_us + q - 1) / q;
  return (uint8_t)(f < 1 ? 1 : f > MAX_AUTO_DELAY ? MAX_AUTO_DELAY : f);
}

/* config.delay 0 (and no omc_drv_set_delay): 1 frame, then DelayForOneWay(rtt / 2) once the round trip is
 * measured. Before the start it follows the round trip both ways; during a match it only grows, since
 * lowering it mid-match drops inputs (omc_set_delay). */
static void follow_delay(omc_drv* d) {
  omc_stats st;
  uint8_t want;
  if (!d->auto_delay || d->over) return;
  omc_get_stats(d->s, &st);
  if (!st.rtt_us) return; /* not measured yet */
  want = omc_drv_delay_for_one_way(st.rtt_us / 2, d->c.frame_us);
  if (want == d->delay_now || (d->started && want < d->delay_now)) return;
  if (!omc_set_delay(d->s, want)) d->delay_now = want;
}

/* Before a frame runs (the driver runs it, host.run): inputs that came while the frames before it ran go
 * into it and the frames after it first, so the state saved after it and the rest of a rollback's
 * resimulation take them (Orca refreshes before each save and load). One for a frame that already ran
 * still rolls back at the next omc_update. Events only ever append, so `e` stays good. */
static void refresh_inputs(omc_drv* d, uint32_t frame) {
  poll_net(d);
  omc_refresh(d->s, frame);
}

const omc_drv_plan* omc_drv_frame(omc_drv* d, const void* pads) {
  const omc_event* e;
  int n = 0, i, k;
  d->plan.active = d->s != NULL;
  d->plan.load = -1, d->plan.n = 0;
  if (!d->s && d->rp_out) return replay_frame(d);
  if (!d->s) return &d->plan;
  poll_net(d);
  if (d->over) {
    if (omc_clock_now_us(d->clock) - d->ended_us >= LINGER_US) close_session(d), d->plan.active = 0;
    else omc_update(d->s, omc_clock_now_us(d->clock), &n); /* the last of it */
    return &d->plan;
  }
  follow_delay(d);
  /* Picking, before a match: the player's choice goes out once made. */
  if (d->connected && !d->setup && d->h.picks && !d->proposed) {
    size_t len = d->h.picks(d->h.ctx, d->mine + 1, sizeof d->mine - 1);
    if (len) {
      d->mine_len = len, d->proposed = 1;
      if (d->host) memmove(d->mine, d->mine + 1, len); /* the host's picks stay its own */
      else if (d->c.picks_seats_at) memmove(d->mine, d->mine + 1, len), omc_propose(d->s, d->mine, len);
      else d->mine[0] = d->seats, omc_propose(d->s, d->mine, len + 1);
    }
  }
  set_up(d);
  reach_start(d);
  if (d->started && pads)
    for (i = 0, k = 0; i < 8; i++)
      if (d->local_ports >> i & 1) omc_add_input(d->s, i, (const uint8_t*)pads + (size_t)k++ * d->c.pad_bytes);
  for (e = omc_update(d->s, omc_clock_now_us(d->clock), &n); n-- > 0 && !d->over; e++) {
    if (e->type == OMC_SAVE) {
      if (d->h.run && d->h.save) d->h.save(d->h.ctx, e->frame);
      d->save_next = 1;
    } else if (e->type == OMC_LOAD) {
      if (d->h.run && d->h.restore) d->h.restore(d->h.ctx, e->frame);
      d->plan.load = (int32_t)e->frame, d->plan.n = 0;
    } else if (e->type == OMC_ADVANCE && d->h.run) {
      refresh_inputs(d, e->frame);
      d->h.run(d->h.ctx, e->frame, e->inputs, e->rolling_back);
      d->save_next = 0;
      omc_drv_after(d, e->frame);
    } else if (e->type == OMC_ADVANCE) {
      omc_drv_run* r;
      if (d->plan.n == MAX_RUN) continue; /* can't happen: the session rolls back at most 32 */
      r = &d->run[d->plan.n];
      r->frame = e->frame, r->rolling_back = e->rolling_back, r->save = d->save_next;
      memcpy(d->inputs + d->plan.n * d->row, e->inputs, (size_t)d->c.pad_bytes * (size_t)popcount(d->all_ports));
      r->inputs = d->inputs + d->plan.n * d->row;
      d->save_next = 0, d->plan.n++;
    } else {
      on_event(d, e);
    }
  }
  return &d->plan;
}

void omc_drv_after(omc_drv* d, uint32_t frame) {
  omc_result r;
  uint32_t every;
  if (d && !d->s && d->rp_out) replay_after(d, frame);
  if (!d || !d->s || !d->started || d->over) return;
  every = d->c.hash_every ? d->c.hash_every : 30;
  if (frame % every == 0) omc_add_hash(d->s, frame, d->h.hash(d->h.ctx));
  add_proof(d, omc_session_record(d->s), frame);
  memset(&r, 0, sizeof r);
  if (d->h.over(d->h.ctx, frame, &r)) {
    if (d->set_frame < 0 || (int32_t)frame <= d->set_frame) {
      d->set_frame = (int32_t)frame;
      r.final_frame = frame, r.final_l1 = d->h.hash(d->h.ctx);
      omc_finish(d->s, &r);
    }
  } else if ((int32_t)frame <= d->set_frame) {
    d->set_frame = -1; /* a rollback took the end back */
  }
}

void omc_drv_get_status(const omc_drv* d, omc_drv_status* st) {
  memset(st, 0, sizeof *st);
  if (!d->s && d->rp_out) st->state = d->over ? "over" : d->started ? "playing" : "loading";
  else st->state = !d->s ? "idle" : d->over ? "over" : d->started ? "playing" : d->setup ? "loading"
                   : d->connected ? "choosing" : "meeting";
  st->over = d->over ? d->over_text : NULL;
  st->host = d->host, st->ports = d->local_ports;
  if (d->s) omc_get_stats(d->s, &st->stats), omc_peer(d->s, &st->peer);
}

int omc_drv_set_delay(omc_drv* d, uint8_t frames) {
  if (frames > 15) return 1;
  d->c.delay = frames, d->delay_now = frames, d->auto_delay = 0; /* the player's: the round trip moves it no more */
  return d->s ? omc_set_delay(d->s, frames) : 0;
}

omc_session* omc_drv_session(omc_drv* d) { return d->s; }

const char* omc_drv_modes(const omc_drv* d) { return d->mode; }

int omc_drv_select(omc_drv* d, const void* picks, size_t len) {
  uint8_t buf[MAX_PICKS];
  if (!d || !d->s || !d->connected || d->setup || d->over || !picks || !len || len >= MAX_PICKS) return 1;
  if (d->c.picks_seats_at) return omc_select(d->s, picks, len);
  buf[0] = d->seats, memcpy(buf + 1, picks, len); /* as our PROPOSAL travels */
  return omc_select(d->s, buf, len + 1);
}

size_t omc_drv_their_pick(const omc_drv* d, uint8_t* out, size_t cap, int* final) {
  size_t skip = d && !d->c.picks_seats_at ? 1 : 0, n;
  if (final) *final = 0;
  if (!d || !d->s || d->live_len <= skip) return 0;
  n = d->live_len - skip;
  if (!out || n > cap) return 0;
  memcpy(out, d->live + skip, n);
  if (final) *final = d->have_theirs;
  return n;
}

int omc_drv_unlink(omc_drv* d) {
  if (!d || !d->have_link) return 0;
  if (d->link_used) return 1; /* a match has it: its end calls done */
  if (d->link.done) d->link.done(d->link.ctx);
  d->have_link = 0;
  memset(&d->clock, 0, sizeof d->clock);
  return 0;
}
