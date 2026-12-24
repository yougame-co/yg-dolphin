/* The match driver (omc/driver.h). SPDX-License-Identifier: MIT OR Apache-2.0 */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#endif
#include "omc/driver.h"
#include "omc/timing.h"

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
#include "driver_internal.h"
#include "session_internal.h"
#include "evidence.h"
#include "omc/identity.h"
#include "omc/fingerprint.h"
#include "omc/udp.h"

#define MAX_RUN 40
#define MAX_PICKS 1024
#define MAX_SETUP 65536
#define LINGER_US 1000000u
#define MAX_VOUCHER 1024 /* bytes; a ticket line holds its hex */
#define MAX_PROOF (1u << 20) /* bytes in one proof row */
#define PROOF_COLUMN 4096u
#define SETUP_AFTER_US 300000u /* the host's SETUP waits this long after its own PROPOSAL (see set_up) */
#define REFUSED_US 3000000u /* a setup the session refuses this long is final: the match ends, the link is let go */
#define MAX_MODES 256        /* a comma list of mode names */
#define MAX_AUTO_DELAY 6    /* frames: the round trip's delay stops here (100 ms one way at 60 Hz) */

struct omc_drv {
  omc_drv_config c;
  omc_drv_host h;
  char profile[64], build[96], data_dir[512];
  char input_schema[OMC_INPUT_SCHEMA_MAX + 1];
  char engine_release[OMC_ENGINE_RELEASE_MAX + 1], fp_hex[65];
  uint8_t fp[32];
  /* The modes this side offers, a comma list in order (the session agrees on the host's first one both
   * offer, omc_peer().mode): worked out for each match. */
  char mode[MAX_MODES];
  char game_mode[MAX_MODES];  /* config.mode, kept: "" when the game set none */
  char code_modes[MAX_MODES]; /* config.code_modes: "" when none */
  omc_udp* udp;
  omc_link link;
  omc_clock link_clock;
  int have_link, link_used;
  omc_session* s;
  omc_writer* pending;
  /* a ticket handed in (omc_drv_ticket): read in place of the environment */
  omc_vars vars;
  uint8_t voucher[MAX_VOUCHER]; /* OMC_VOUCHER, for the handed identity's seat 0 */
  uint8_t signed_ticket[OMC_TICKET_VALUE / 2];
  size_t voucher_len;
  uint8_t seats, local_ports, all_ports;
  omc_identity me;
  int have_me, host, matchmade;
  /* this match */
  int connected, proposed, set_up, loaded, at_start, have_barrier, ready, started, over_sent;
  int waiting_shown; /* a slow note is up: the next new frame takes it down */
  const char* over; /* NULL while on */
  char over_text[96];
  uint64_t ended_us;
  uint8_t mine[MAX_PICKS], theirs[MAX_PICKS], live[MAX_PICKS]; /* live: their newest SELECT or PROPOSAL */
  size_t mine_len, theirs_len, live_len;
  int have_theirs;
  uint8_t* setup;
  size_t setup_len;
  uint32_t test_end;
  int32_t set_frame; /* where the match ended, -1 not yet */
  /* the plan */
  omc_drv_plan plan;
  omc_drv_run run[MAX_RUN];
  uint8_t* inputs; /* MAX_RUN * row */
  size_t row;
  int save_next;
  /* a replay (omc_drv_replay): the record played, the one written, and no session */
  const omc_record* rp_in; /* borrowed for Watch, owned for the harness */
  omc_record *rp_owned, *rp_out;
  int rp_pending;
  char rp_path[1024];
  uint32_t rp_first, rp_last, rp_next, rp_hash; /* rp_hash: the next of rp_in's checkpoints */
  size_t rp_bytes;                              /* one recorded frame, every port */
  /* proof rows (OMC_PROOF=1 and host.proof) */
  int proof_on;
  uint8_t* proof;
  size_t proof_width; /* 0 until the record has its proof format */
  /* the host's setup, refused by the session (the mode's rules, the ports): since when, how often */
  uint64_t refused_since;
  int offer_shared, offer_suggestions;
  uint64_t proposed_us; /* when this side sent its PROPOSAL */
  unsigned refusals;
  /* input delay: auto_delay while config.delay is 0 and the player set none (omc_drv_set_delay) */
  int auto_delay;
  uint8_t delay_now;
};

/* Packet and update timestamps share a timeline even when cost measurement is off. */
static uint64_t driver_now(const omc_drv* d) {
  if (d->have_link && d->link_clock.read_us) return omc_clock_now_us(d->link_clock);
  return d->c.pacing && d->h.session_clock_us ? d->h.session_clock_us(d->h.ctx) : omc_now_us();
}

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

/* Resolve again for each match so a ticket never sets the next match's mode. A game can
 * declare only code modes. Use those before assuming singles when no queue mode was supplied. */
static void choose_modes(omc_drv* d, int by_code) {
  const char* launch = var(d, "OMC_MODE");
  const char* modes = d->game_mode[0] ? d->game_mode : launch;
  if (d->code_modes[0] && (by_code || !modes)) modes = d->code_modes;
  copy(d->mode, sizeof d->mode, modes ? modes : "1v1");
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

/* Deliver notes on the serialized driver side. The worker calls the upload
 * hook directly, even if the game stops polling after the final frame. */
static void saved_notes(omc_drv* d, int wait) {
  omc_saved saved;
  while (omc_evidence_collect(&d->pending, &saved, wait)) {
    char path[800];
    if (saved.saved_record) {
      snprintf(path, sizeof path, "%s/match.omr", saved.dir);
      note(d, "record", path);
    }
    if (saved.saved_log) {
      snprintf(path, sizeof path, "%s/match.log", saved.dir);
      note(d, "journal", path);
    }
    if (saved.saved_receipt) {
      snprintf(path, sizeof path, "%s/match.receipt", saved.dir);
      note(d, "receipt", path);
    }
    if (saved.failed) note(d, "evidence-error", "Could not save all local match evidence");
  }
}

static void finish_match(omc_drv* d, const char* over, const char* text) {
  omc_evidence* e = omc_session_evidence(d->s);
  if (d->over) return;
  d->over = over;
  copy(d->over_text, sizeof d->over_text, text);
  d->ended_us = driver_now(d);
  omc_session_save(d->s);
  note(d, "over", text);
  if (!e->writer) note(d, "evidence-error", "Could not start local evidence writer");
  omc_evidence_retire(e, &d->pending);
}

/* ---- a replay (HARNESS.md `replay`): the record's inputs on every port, no network ---- */

static void replay_free(omc_drv* d) {
  omc_record_free(d->rp_owned), omc_record_free(d->rp_out);
  d->rp_in = d->rp_owned = d->rp_out = NULL;
}

static void finish_replay(omc_drv* d, const char* over, const char* text) {
  char path[1024];
  if (d->over) return;
  d->over = over;
  copy(d->over_text, sizeof d->over_text, text);
  if (d->c.watch) {
    note(d, "over", d->over_text);
    return;
  }
  path[0] = 0;
  if (d->rp_path[0]) {
    if (!omc_record_save_file(d->rp_out, d->rp_path)) copy(path, sizeof path, d->rp_path);
  } else if (d->data_dir[0]) {
    char id[33];
    snprintf(path, sizeof path, "%s/Replays", d->data_dir);
    make_dir(path);
    if (omc_random_id(id)) path[0] = 0;
    else {
      snprintf(path, sizeof path, "%s/Replays/%s.omr", d->data_dir, id);
      if (omc_record_save_file(d->rp_out, path)) path[0] = 0;
    }
  }
  if (path[0]) note(d, "record", path);
  else if (d->rp_path[0] || d->data_dir[0]) copy(d->over_text, sizeof d->over_text, "The replay's record could not be saved");
  note(d, "over", d->over_text);
}

static void mismatch(omc_drv* d, const char* what, uint32_t frame) {
  char why[96];
  snprintf(why, sizeof why, "Replay stopped at frame %u. %s doesn't match.", frame, what);
  finish_replay(d, "left:error", why);
}

static void watch_after(omc_drv* d, uint32_t frame) {
  uint64_t expected;
  uint32_t at;
  omc_result result, got = {0};
  if (!d->rp_pending || frame != d->rp_next - 1) {
    mismatch(d, "The frame number", frame);
    return;
  }
  d->rp_pending = 0;
  if (!omc_record_hash_at(d->rp_in, d->rp_hash, &at, &expected) && at == frame) {
    if (d->h.hash(d->h.ctx) != expected) {
      mismatch(d, "The game state", frame);
      return;
    }
    d->rp_hash++;
  }
  if (!omc_record_result(d->rp_in, &result)) {
    if (!!d->h.over(d->h.ctx, frame, &got) != (frame == result.final_frame)) {
      mismatch(d, "The last frame", frame);
      return;
    }
    if (frame == d->rp_last) {
      if (d->h.hash(d->h.ctx) != result.final_l1) {
        mismatch(d, "The final game state", frame);
        return;
      }
      if (omc_record_input_hash(d->rp_in, frame) != result.input_hash) {
        mismatch(d, "The recorded input", frame);
        return;
      }
    }
  }
  if (frame == d->rp_last) finish_replay(d, "result", "Replay finished");
}

/* After `frame` ran: its input, its checkpoint if the record has one there (or hash_every), its proof row. */
static void replay_after(omc_drv* d, uint32_t frame) {
  uint32_t every = d->c.hash_every ? d->c.hash_every : 30, at;
  int recorded = 0;
  if (!d->started || d->over) return;
  if (d->c.watch) {
    watch_after(d, frame);
    return;
  }
  if (frame < d->rp_first || frame > d->rp_last) return;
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
      if (d->rp_out && there && own && len && len <= MAX_SETUP) /* the build's own start, read before the record's goes in */
        omc_record_set_setup(d->rp_out, own, len);
      free(own);
      if (!there) return &d->plan;
    }
    if (d->h.start ? d->h.start(d->h.ctx, d->setup, d->setup_len) : d->h.load(d->h.ctx, d->setup, d->setup_len)) {
      finish_replay(d, "left:error", "This record's start can't be applied");
      return &d->plan;
    }
    if (d->over) return &d->plan;
    if (d->c.watch) {
      uint64_t expected;
      if (omc_record_start_l1(d->rp_in, &expected) || d->h.hash(d->h.ctx) != expected) {
        mismatch(d, "The starting state", d->rp_first);
        return &d->plan;
      }
    } else omc_record_set_start_l1(d->rp_out, d->h.hash(d->h.ctx));
    d->at_start = d->ready = d->started = 1;
    note(d, "playing", "");
    return &d->plan; /* frames from the next call, as after a live start */
  }
  if (d->rp_pending || d->rp_next > d->rp_last) return &d->plan; /* all handed out: it ends at omc_drv_after(last) */
  d->rp_pending = d->c.watch != NULL;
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

/* Snapshot the game before Find. A launcher's value is a fallback only for a game without
 * its own files. Never substitute a cached key for a directory that failed to hash. */
static int admission(omc_drv* d, const omc_drv_config* c, const char** why) {
  size_t n;
  if (omc_release_read(d->engine_release, c->engine_release))
    return *why = "invalid engine release", 1;
  if (c->fingerprint) memcpy(d->fp, c->fingerprint, 32);
  else if (c->game_dir && *c->game_dir) {
    if (omc_fp_folder(c->profile, c->fingerprint_rules ? c->fingerprint_rules : "",
                      c->game_dir, NULL, NULL, d->fp))
      return *why = "couldn't read the gameplay files", 1;
  } else if (env("OMC_FINGERPRINT")) {
    if (hex(env("OMC_FINGERPRINT"), d->fp, 32, &n) || n != 32)
      return *why = "invalid gameplay fingerprint", 1;
  } else return 0;
  to_hex(d->fp, 32, d->fp_hex);
  return 0;
}

const char* omc_drv_fingerprint(const omc_drv* d) { return d->fp_hex; }
const char* omc_drv_engine_release(const omc_drv* d) { return d->engine_release; }

static uint64_t frame_clock(void* ctx) {
  (void)ctx;
  return omc_now_us();
}

static int open_session(omc_drv* d, const uint8_t* secret, size_t secret_len) {
  omc_config c;
  uint8_t ticket_fp[32];
  const uint8_t* fp = d->fp;
  /* Legacy launchers can supply the only key in a handed ticket. Never replace the game's key. */
  if (!d->fp_hex[0] && d->vars.n && var(d, "OMC_FINGERPRINT")) {
    size_t n;
    if (hex(var(d, "OMC_FINGERPRINT"), ticket_fp, 32, &n) || n != 32) return 1;
    fp = ticket_fp;
  }
  replay_free(d); /* a replay that ended gives way to the match */
  memset(&c, 0, sizeof c);
  c.struct_size = sizeof c;
  c.host = d->host;
  c.secret = secret, c.secret_len = secret_len;
  c.name = var(d, "OMC_PLAYER_NAME"); /* NULL: the session reads the environment, else "Player" */
  c.equiv = var(d, "OMC_EQUIV");      /* the matchmaker's equivalence group; a ticket without one has none */
  if (!c.equiv && d->vars.n) c.equiv = "";
  c.profile = d->profile, c.build = d->build;
  c.engine_release = d->engine_release;
  c.input_schema = d->c.input_schema;
  c.input_bytes = d->c.pad_bytes, c.first_frame = d->c.first_frame;
  c.hash_every = d->c.hash_every ? d->c.hash_every : 30;
  c.frame_us = d->c.frame_us ? d->c.frame_us : 16683;
  c.resim_budget_us = OMC_RESIM_AUTO;
  c.frame_clock_us = d->h.frame_clock_us ? d->h.frame_clock_us : frame_clock;
  c.frame_clock_ctx = d->h.ctx;
  c.pacing = d->c.pacing;
  d->delay_now = d->auto_delay ? 1 : d->c.delay; /* auto: 1 frame until the round trip is known */
  c.delay = d->delay_now, c.max_prediction = d->c.max_prediction;
  if (d->have_link) c.send = d->link.send, c.ctx = d->link.ctx, d->link_used = 1;
  else {
    omc_udp_set_migration(d->udp, d->c.migrate_udp == 1);
    c.send = omc_udp_send, c.ctx = d->udp;
  }
  c.check = d->c.check, c.clean = d->c.clean;
  /* A ticket link can be live while the other game is still booting. */
  c.meet_us = d->matchmade ? OMC_MEET_US : 0;
  c.unix_time = (uint64_t)time(NULL);
  choose_modes(d, !d->matchmade || room_ticket(var(d, "OMC_MODE")));
  const char* seats = var(d, "OMC_SEATS");
  d->seats = d->c.local_players;
  if (seats && seats[0] >= '1' && seats[0] <= '4' && !seats[1]) d->seats = (uint8_t)(seats[0] - '0');
  if (!d->seats || d->seats > 4) d->seats = 1;
  d->local_ports = 0, d->all_ports = 0;
  d->have_me = !omc_identity_with_voucher(&d->me, var(d, "OMC_IDENTITY"), var(d, "OMC_VOUCHER"), d->profile,
                                          d->voucher, sizeof d->voucher, &d->voucher_len);
  /* Find and private pools carry the issuer's binary ticket as hex in launch text.
   * HELLO identity field 7 must carry the exact same bytes on both sides. */
  const char* signed_ticket = d->vars.n ? var(d, "OMC_SIGNED_TICKET") : NULL;
  if (signed_ticket) {
    if (!d->have_me || hex(signed_ticket, d->signed_ticket, sizeof d->signed_ticket, &d->me.ticket_len))
      return 1;
    d->me.ticket = d->signed_ticket;
  }
  if (!d->have_me) { /* no player key handed over: a guest key made for this match signs it, so every match
                        still ends with a receipt (IDENTITY.md) */
    omc_key guest;
    d->have_me = !omc_key_new(&guest) && !omc_identity_new(&d->me, NULL) &&
                 !omc_seat_sign(&d->me.seats[0], &guest, d->profile, d->me.session.id, 0, c.unix_time + 4 * 3600);
    if (d->have_me) d->me.n_seats = 1;
  }
  c.me = d->have_me ? &d->me : NULL;
  if (!(d->s = omc_session_new(&c)) && c.me && !signed_ticket)
    c.me = NULL, d->s = omc_session_new(&c); /* play unsigned */
  if (!d->s) return 1;
  omc_evidence_configure(omc_session_evidence(d->s), d->data_dir,
                         d->matchmade ? var(d, "OMC_TICKET_ID") : NULL, var(d, "OMC_NETPLAY_KEY"));
  omc_session_evidence(d->s)->export_replays = d->c.export_replays != 0;
  omc_session_evidence(d->s)->upload = d->h.receipt;
  omc_session_evidence(d->s)->ctx = d->h.ctx;
  if (c.me && d->h.archive &&
      (d->h.archive->size == sizeof(omc_archive) || d->h.archive->size == OMC_ARCHIVE_SIZE_V1) &&
      d->matchmade && !room_ticket(var(d, "OMC_MODE"))) {
    omc_archive* a = &omc_session_evidence(d->s)->archive;
    memset(a, 0, sizeof *a);
    memcpy(a, d->h.archive, d->h.archive->size); /* an older layout has no handoff */
    omc_session_evidence(d->s)->publisher = &d->me.session;
  }
  if (d->have_link) omc_evidence_peer(omc_session_evidence(d->s), "link", "unknown");
  omc_session_offer_test_end(d->s);
  d->test_end = 0;
  if (d->offer_shared) omc_offer_shared_picks(d->s);
  if (d->offer_suggestions) omc_session_offer_suggestions(d->s);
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
  if (d->link_used) d->have_link = d->link_used = 0;
  memset(&d->vars, 0, sizeof d->vars); /* the ticket's secret goes with the match */
  free(d->setup), d->setup = NULL, d->setup_len = 0;
  d->connected = d->proposed = d->set_up = d->loaded = d->at_start = d->have_barrier = 0;
  d->ready = d->started = d->over_sent = d->waiting_shown = 0;
  d->have_theirs = 0, d->mine_len = d->theirs_len = d->live_len = 0, d->ended_us = 0;
  d->refused_since = 0, d->refusals = 0, d->proposed_us = 0;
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

static int offers(const char* list, const char* mode) {
  while (*list) {
    size_t n = strcspn(list, ",");
    if (n == strlen(mode) && !memcmp(list, mode, n)) return 1;
    list += n + (list[n] == ',');
  }
  return 0;
}

static const char* prepare_replay(omc_drv* d, const omc_record* in) {
  size_t len;
  const uint8_t* setup = omc_record_setup(in, &len);
  uint8_t ports[OMC_MAX_PORTS], mask = 0;
  uint32_t first, frames;
  uint16_t bytes;
  int n, i;
  if (!setup || !len || len > MAX_SETUP || (d->c.watch && omc_record_start_l1(in, NULL)))
    return "This replay has no usable starting state.";
  if (omc_record_inputs(in, &first, &frames, ports, &n, &bytes) || !frames || frames > UINT32_MAX - first)
    return "This replay has invalid frame numbers.";
  if (bytes != d->c.pad_bytes) return "This replay uses a different controller format.";
  for (i = 0; i < n; i++) {
    if (ports[i] >= OMC_MAX_PORTS) return "This replay uses an invalid controller port.";
    mask |= (uint8_t)(1u << ports[i]);
  }
  if (d->c.watch) {
    const char *contract = omc_record_get(in, "contract"), *profile = omc_record_get(in, "profile");
    const char *release = omc_record_get(in, "engine_release"), *fp = omc_record_get(in, "fingerprint");
    const char* mode = omc_record_get(in, "mode");
    uint32_t at, count = omc_record_hash_count(in);
    omc_result r;
    if (!contract || strcmp(contract, "omc-0") || !profile || strcmp(profile, d->profile))
      return "This replay is for a different game profile.";
    if (strcmp(release ? release : "", d->engine_release))
      return "This replay needs a different engine release. Open it with the original build.";
    if (!fp || !*d->fp_hex || strcmp(fp, d->fp_hex) || strspn(fp, "0") == 64)
      return "This replay needs the original gameplay files.";
    if (!mode || !*mode || (!offers(d->mode, mode) && !offers(d->code_modes, mode)))
      return "This game doesn't support the replay's mode.";
    if (first != d->c.first_frame ||
        (count && (!omc_record_hash_at(in, 0, &at, NULL) && at < first)) ||
        (count && (!omc_record_hash_at(in, count - 1, &at, NULL) && at >= first + frames)))
      return "This replay has invalid frame numbers.";
    if (!omc_record_result(in, &r)) {
      if (r.final_frame != first + frames - 1) return "The replay's last frame doesn't match.";
      if (r.n_ports != n) return "The replay's result has different controller ports.";
      for (i = 0; i < n; ++i)
        if (r.ports[i].port != ports[i]) return "The replay's result has different controller ports.";
    }
    if (d->c.check && d->c.check(mode, setup, len, NULL, 0, mask))
      return "This game can't use the replay's setup or controller ports.";
  }
  close_session(d), replay_free(d);
  if (!(d->setup = (uint8_t*)malloc(len))) return "Not enough memory to load the replay.";
  d->rp_in = in;
  memcpy(d->setup, setup, len), d->setup_len = len;
  d->rp_first = d->rp_next = first, d->rp_last = first + frames - 1, d->rp_hash = 0;
  d->rp_bytes = (size_t)n * bytes;
  d->host = 0, d->matchmade = 0, d->set_frame = -1, d->over = NULL, d->over_text[0] = 0;
  d->all_ports = d->local_ports = mask;
  return NULL;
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
  if (admission(d, &cc, why)) return free(d), NULL;
  d->c = cc, d->h = hh, c = &d->c, h = &d->h;
  if (c->input_schema) {
    if (!omc_schema_valid((const uint8_t*)c->input_schema, strlen(c->input_schema)))
      return free(d), *why = "invalid input schema", NULL;
    copy(d->input_schema, sizeof d->input_schema, c->input_schema);
    d->c.input_schema = d->input_schema;
  }
  copy(d->profile, sizeof d->profile, c->profile);
  copy(d->game_mode, sizeof d->game_mode, c->mode);
  copy(d->code_modes, sizeof d->code_modes, c->code_modes);
  choose_modes(d, 0);
  d->auto_delay = !c->delay;
  copy(d->build, sizeof d->build, c->build ? c->build : "");
  {
    const char* root = h->data_dir && *h->data_dir ? h->data_dir : env("OMC_DATA_DIR");
    if (omc_data_root(d->data_dir, root)) omc_data_root(d->data_dir, NULL);
  }
  d->row = (size_t)c->pad_bytes * 8; /* up to 8 ports */
  if (!(d->inputs = (uint8_t*)malloc(MAX_RUN * d->row))) return free(d), *why = "no memory", NULL;
  d->plan.run = d->run;
  if (c->watch) {
    *why = prepare_replay(d, c->watch);
    if (*why) return omc_drv_free(d), NULL;
    note(d, "loading", "Loading replay");
  } else if (env("OMC_REPLAY")) {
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
  saved_notes(d, 1);
  if (d->have_link && d->link.done) d->link.done(d->link.ctx);
  free(d->inputs), free(d->proof), free(d);
}

/* Linger only while idle. A new search can deliver its link before the next frame. */
static int busy(omc_drv* d) {
  /* Keep the final ACK window intact even if a new ticket arrives. */
  if (d->s && d->over && !omc_drv_test_end_confirmed(d)) close_session(d);
  return d->s != NULL || d->c.watch != NULL;
}

int omc_drv_ticket(omc_drv* d, const void* bytes, size_t len) {
  /* The same variables as the environment, kept here: the process environment is never touched. */
  const char* why = NULL;
  if (!d || !bytes || busy(d)) return 1;
  if (omc_vars_read(&d->vars, bytes, len) || !d->vars.n) return 1; /* a line it can't keep: refused whole */
  return open_matchmade(d, &why) ? (close_session(d), 1) : 0;
}

int omc_drv_link(omc_drv* d, const omc_link* link) {
  omc_clock clock = {0};
  return omc_drv_link_clock(d, link, clock);
}

int omc_drv_link_clock(omc_drv* d, const omc_link* link, omc_clock clock) {
  if (!d || !link || !link->send || !link->read || busy(d)) return 1;
  if (d->have_link && d->link.done) d->link.done(d->link.ctx); /* replaced before it was used */
  d->link_clock = clock, d->link = *link, d->have_link = 1, d->link_used = 0;
  return 0;
}

int omc_drv_host_code(omc_drv* d, char code[64]) {
  if (!d || busy(d) || d->have_link) return 1; /* a link's matches come from its launcher */
  d->host = 1, d->matchmade = 0;
  if (!(d->udp = omc_udp_host(0, NULL, code))) return 1;
  return open_session(d, (const uint8_t*)omc_udp_secret(d->udp), OMC_SECRET) ? (close_session(d), 1) : 0;
}

int omc_drv_join_code(omc_drv* d, const char* code) {
  uint8_t secret[OMC_SECRET];
  if (!d || busy(d)) return 1;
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
  uint8_t ports[OMC_MAX_PORTS], zero[32] = {0};
  char mode[64];
  uint32_t first = 0, frames = 0;
  uint16_t bytes = 0;
  int n = 0;
  (void)port; /* the record plays every port */
  if (!d || d->s || d->c.watch || !path || !(in = omc_record_load_file(path))) return 1;
  if (prepare_replay(d, in)) return omc_record_free(in), 1;
  d->rp_owned = in;
  if (!(d->rp_out = omc_record_new())) return replay_free(d), 1;
  setup = omc_record_setup(in, &len);
  omc_record_inputs(in, &first, &frames, ports, &n, &bytes);
  copy(d->rp_path, sizeof d->rp_path, env("OMC_OUT"));
  d->proof_on = d->h.proof && (v = env("OMC_PROOF")) && !strcmp(v, "1"), d->proof_width = 0;
  /* what this build played: its own fingerprint, not the record's */
  omc_record_set(d->rp_out, "contract", omc_record_get(in, "contract") ? omc_record_get(in, "contract") : "omc-0");
  omc_record_set(d->rp_out, "profile", d->profile);
  first_mode(mode, sizeof mode, d->mode); /* a record names the mode it played; else this side's first */
  omc_record_set(d->rp_out, "mode", omc_record_get(in, "mode") ? omc_record_get(in, "mode") : mode);
  if (memcmp(d->fp, zero, 32)) omc_record_set(d->rp_out, "fingerprint", d->fp_hex);
  omc_record_set(d->rp_out, "build", d->build);
  if (omc_record_get(in, "no_pause")) omc_record_set(d->rp_out, "no_pause", omc_record_get(in, "no_pause"));
  omc_record_set_setup(d->rp_out, setup, len); /* replaced by the build's own, when barrier writes one */
  omc_record_input_format(d->rp_out, first, ports, n, bytes);
  note(d, "loading", "Playing a record back");
  return 0;
}

const omc_record* omc_drv_recording(const omc_drv* d) { return d ? d->rp_in : NULL; }

int omc_drv_watch_complete(const omc_drv* d) {
  return d && d->c.watch && d->over && !strcmp(d->over, "result");
}

void omc_drv_leave(omc_drv* d) {
  int n;
  if (d && !d->s && d->rp_in && !d->over) finish_replay(d, "left:quit", "You left the replay");
  if (!d || !d->s || d->over) return;
  omc_leave(d->s, "quit");
  omc_update(d->s, driver_now(d), &n); /* record the end; omc_leave sent synchronously */
  finish_match(d, "left:quit", "You left the match");
}

static void poll_net(omc_drv* d) {
  int linked = d->have_link && d->link_used;
  if (linked && d->link_clock.read_us) {
    omc_link_poll_clock(&d->link, d->s, 0, d->link_clock);
  } else if (d->c.pacing && d->h.session_clock_us) {
    uint8_t packet[OMC_PACKET];
    int limit = 1000;
    if (!linked) {
      omc_udp_poll_at(d->udp, d->s, driver_now(d));
      return;
    }
    while (limit--) {
      size_t n = d->link.read(d->link.ctx, packet, 0);
      if (!n) break;
      if (n <= sizeof packet) omc_receive(d->s, packet, n, driver_now(d));
    }
  } else if (linked) omc_link_poll(&d->link, d->s, 0);
  else if (d->udp) omc_udp_poll(d->udp, d->s, 0);
}

void omc_drv_poll(omc_drv* d) {
  if (d) saved_notes(d, 0);
  if (d && d->s) {
    poll_net(d);
    if (d->started && !d->over) omc_session_poll_play(d->s, driver_now(d));
  }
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
  /* Compatibility with builds already out, not a timing guess: released Orca (.36g, .36h) waits on its stage
   * screen for the host's PROPOSAL (HoldForPicks) and clears it in OnSetup, so a PROPOSAL and SETUP handled in
   * one update would still stall it. The gap puts them in different updates. It costs a moment only when the
   * guest locked in first. */
  if (driver_now(d) - d->proposed_us < SETUP_AFTER_US) return;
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
  now = driver_now(d);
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

int omc_drv_test_end_confirmed(const omc_drv* d) {
  return d->over && d->s && omc_session_evidence(d->s)->test_end;
}

static void on_event(omc_drv* d, const omc_event* e) {
  char text[96];
  switch (e->type) {
    case OMC_CONNECTED: { /* names the other side as its build says it ("connected to Orca 0.3.36h") */
      omc_peer_info peer;
      d->connected = 1;
      d->test_end = omc_session_test_end(d->s);
      if (!omc_peer(d->s, &peer) && peer.build && *peer.build)
        snprintf(text, sizeof text, "Connected to %s", peer.build), note(d, "connected", text);
      else
        note(d, "connected", "Connected");
      break;
    }
    case OMC_SELECT: /* never binding: shown, and never over the PROPOSAL they committed to */
      if (d->have_theirs || e->len > MAX_PICKS) break;
      memcpy(d->live, e->data, e->len), d->live_len = e->len;
      note(d, "their-pick", "The other player is choosing");
      break;
    case OMC_PROPOSAL: /* the peer's committed picks: [seats][picks], or bare with picks_seats_at */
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
      if (e->text && (!strcmp(e->text, OMC_ENGINE_MISMATCH) || !strcmp(e->text, OMC_INPUT_MISMATCH)))
        copy(text, sizeof text, e->text);
      else snprintf(text, sizeof text, "refused:%s", e->text ? e->text : "");
      finish_match(d, "refused", text);
      break;
    case OMC_SLOW: /* "load": they are heard but still loading the match (session.h) */
      note(d, "slow", e->text && !strcmp(e->text, "load") ? "Waiting for the other player to load" : "Waiting for the other player");
      d->waiting_shown = d->started;
      break;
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
  omc_stats st = {sizeof st};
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

static const omc_drv_plan* drive_frame(omc_drv* d, const void* pads, omc_sample_pads sample, void* ctx) {
  const omc_event* e;
  int n = 0, i, k;
  saved_notes(d, 0);
  d->plan.active = d->s != NULL;
  d->plan.load = -1, d->plan.n = 0;
  if (!d->s && d->rp_in) return replay_frame(d);
  if (!d->s) return &d->plan;
  poll_net(d);
  if (d->over) {
    if (driver_now(d) - d->ended_us >= LINGER_US) {
      if (omc_drv_test_end_confirmed(d)) omc_leave(d->s, "quit");
      close_session(d), d->plan.active = 0;
    } else omc_update(d->s, driver_now(d), &n); /* the last of it */
    return &d->plan;
  }
  follow_delay(d);
  /* Picking, before a match: the player's choice goes out once made. */
  if (d->connected && !d->setup && d->h.picks && !d->proposed) {
    size_t len = d->h.picks(d->h.ctx, d->mine + 1, sizeof d->mine - 1);
    if (len && len < sizeof d->mine) {
      /* Keep our setup hook's pick bare. Commit only if the session queued it. */
      size_t skip = d->c.picks_seats_at ? 1 : 0;
      d->mine[0] = d->seats;
      if (!omc_propose(d->s, d->mine + skip, len + 1 - skip)) {
        memmove(d->mine, d->mine + 1, len);
        d->mine_len = len, d->proposed = 1, d->proposed_us = driver_now(d);
      }
    }
  }
  set_up(d);
  reach_start(d);
  /* Drain the link before the final pad read. Submit and send on this
   * thread before handing any save, load or simulation work to the game. */
  if (d->started && sample) pads = sample(ctx);
  if (d->started && pads)
    for (i = 0, k = 0; i < 8; i++)
      if (d->local_ports >> i & 1) omc_add_input(d->s, i, (const uint8_t*)pads + (size_t)k++ * d->c.pad_bytes);
  e = omc_update(d->s, driver_now(d), &n);
  /* LEAVE flushes unacknowledged SETUP/BARRIER first. If this update closed
   * the session, trying to ready it would hide the departure as a refused start. */
  if (!d->started && n && e[n - 1].type == OMC_LEFT) {
    on_event(d, &e[n - 1]);
    return &d->plan;
  }
  for (; n-- > 0 && !d->over; e++) {
    if (e->type == OMC_SAVE) {
      if (d->h.run && d->h.save) d->h.save(d->h.ctx, e->frame);
      d->save_next = 1;
    } else if (e->type == OMC_LOAD) {
      if (d->h.run && d->h.restore) d->h.restore(d->h.ctx, e->frame);
      d->plan.load = (int32_t)e->frame, d->plan.n = 0;
    } else if (e->type == OMC_ADVANCE && d->h.run) {
      if (d->waiting_shown && !e->rolling_back) d->waiting_shown = 0, note(d, "playing", "");
      refresh_inputs(d, e->frame);
      d->h.run(d->h.ctx, e->frame, e->inputs, e->rolling_back);
      d->save_next = 0;
      omc_drv_after(d, e->frame);
    } else if (e->type == OMC_ADVANCE) {
      omc_drv_run* r;
      if (d->plan.n == MAX_RUN) continue; /* can't happen: the session rolls back at most 32 */
      if (d->waiting_shown && !e->rolling_back) d->waiting_shown = 0, note(d, "playing", "");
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

const omc_drv_plan* omc_drv_frame(omc_drv* d, const void* pads) {
  return drive_frame(d, pads, NULL, NULL);
}

const omc_drv_plan* omc_drv_sample_frame(omc_drv* d, omc_sample_pads sample, void* ctx) {
  return drive_frame(d, NULL, sample, ctx);
}

void omc_drv_after(omc_drv* d, uint32_t frame) {
  omc_result r;
  uint32_t every;
  if (d && !d->s && d->rp_in) replay_after(d, frame);
  if (!d || !d->s || !d->started || d->over) return;
  every = d->c.hash_every ? d->c.hash_every : 30;
  if (frame % every == 0) omc_add_hash(d->s, frame, d->h.hash(d->h.ctx));
  add_proof(d, omc_session_record(d->s), frame);
  memset(&r, 0, sizeof r);
  /* Ask the profile for the live placements on every pass through the cutoff.
   * omc_finish waits for confirmation and retracts the proposal on rollback. */
  if (d->h.over(d->h.ctx, frame, &r) || (d->test_end && frame == d->test_end)) {
    if (d->set_frame < 0 || (int32_t)frame <= d->set_frame) {
      d->set_frame = (int32_t)frame;
      r.final_frame = frame, r.final_l1 = d->h.hash(d->h.ctx);
      omc_finish(d->s, &r);
    }
  } else if ((int32_t)frame <= d->set_frame) {
    d->set_frame = -1; /* a rollback took the end back */
  }
  omc_frame_done(d->s, frame);
}

int32_t omc_drv_take_pacing_us(omc_drv* d) {
  if (!d->s || d->over || !d->c.pacing) return 0;
  return omc_take_pacing_us_at(d->s, driver_now(d));
}

int omc_drv_get_stats(const omc_drv* d, omc_stats* st) {
  if (d->s) return omc_get_stats(d->s, st);
  if (!st || st->struct_size != omc_sizeof_stats()) return -1;
  memset(st, 0, sizeof *st);
  st->struct_size = sizeof *st;
  return 0;
}

void omc_drv_get_status(const omc_drv* d, omc_drv_status* st) {
  memset(st, 0, sizeof *st);
  if (!d->s && d->rp_in) st->state = d->over ? "over" : d->started ? "playing" : "loading";
  else st->state = !d->s ? "idle" : d->over ? "over" : d->started ? "playing" : d->setup ? "loading"
                   : d->connected ? "choosing" : "meeting";
  if (d->c.watch) {
    st->stats.frame = d->rp_next > d->rp_first ? d->rp_next - 1 : d->rp_first;
    st->stats.checks_equal = d->rp_hash;
    st->peer.mode = omc_record_get(d->rp_in, "mode");
  }
  st->over = d->over ? d->over_text : NULL;
  st->host = d->host, st->ports = d->local_ports;
  if (d->s) {
    omc_stats stats = {sizeof stats};
    omc_get_stats(d->s, &stats);
    memcpy(&st->stats, &stats.rtt_us, sizeof st->stats); /* the fixed prefix through wrong_frames */
    omc_peer(d->s, &st->peer);
  }
}

int omc_drv_set_delay(omc_drv* d, uint8_t frames) {
  if (frames > 15) return 1;
  d->c.delay = frames, d->delay_now = frames, d->auto_delay = 0; /* the player's: the round trip moves it no more */
  return d->s ? omc_set_delay(d->s, frames) : 0;
}

omc_session* omc_drv_session(omc_drv* d) { return d->s; }

const char* omc_drv_modes(const omc_drv* d) { return d->mode; }

int omc_drv_offer_shared_picks(omc_drv* d) {
  if (!d || (d->s && omc_offer_shared_picks(d->s))) return 1;
  d->offer_shared = 1;
  return 0;
}

int omc_drv_shared_picks(const omc_drv* d) { return d && omc_shared_picks(d->s); }

void omc_drv_offer_suggestions(omc_drv* d) {
  d->offer_suggestions = 1;
  if (d->s) omc_session_offer_suggestions(d->s);
}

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
  if (d->link_used) return busy(d); /* let a new search end the linger, never an active match */
  if (d->link.done) d->link.done(d->link.ctx);
  d->have_link = 0;
  return 0;
}

/* ---- OMC1: one committed match, integer peer IDs, explicit buffer lengths ---- */
#define SETUP_V4_MAX 524288u
struct omc_drv_v4 {
  omc_session_v4* session;
  omc_drv_host_v4 host;
  omc_callbacks_v4 io;
  omc_status_v4 status;
  uint32_t every, frame_us;
  uint16_t width;
  int connected, proposed, setup_sent, loaded, held, ready, started, stopped;
  uint8_t* buffer;
  const uint8_t *initial, *barrier;
  size_t initial_len, barrier_len;
  omc_pick_v4 picks[OMC_MAX_PEERS];
  uint8_t mine[256];
  omc_drv_plan plan;
  omc_drv_run run[MAX_RUN];
  int pending, finishing;
  uint32_t finish_frame;
};

size_t omc_sizeof_drv_host_v4(void) { return sizeof(omc_drv_host_v4); }

omc_drv_v4* omc_drv_new_v4(const omc_config_v4* c, const omc_callbacks_v4* cb, const omc_drv_host_v4* h) {
  omc_drv_v4* d;
  if (!c || c->struct_size != sizeof *c || !cb || cb->struct_size != sizeof *cb || !cb->read ||
      !h || h->struct_size != sizeof *h || !h->load || !h->hash || !h->over ||
      (!c->local_peer && !h->setup) || (!h->run && (h->restore || h->save)) ||
      (!!h->restore != !!h->save) || (h->run && c->max_prediction && !h->save)) return NULL;
  d = (omc_drv_v4*)calloc(1, sizeof *d);
  if (!d) return NULL;
  if ((!c->local_peer && !(d->buffer = (uint8_t*)malloc(SETUP_V4_MAX))) ||
      !(d->session = omc_session_new_v4(c, cb))) {
    free(d->buffer), free(d);
    return NULL;
  }
  d->host = *h, d->io = *cb, d->every = c->hash_every, d->frame_us = c->frame_us, d->width = c->input_bytes;
  d->status.struct_size = sizeof d->status;
  omc_get_status_v4(d->session, &d->status);
  d->plan.run = d->run;
  return d;
}

void omc_drv_free_v4(omc_drv_v4* d) {
  if (!d) return;
  omc_session_free_v4(d->session);
  free(d->buffer), free(d);
}

omc_session_v4* omc_drv_session_v4(omc_drv_v4* d) { return d ? d->session : NULL; }

int omc_drv_get_status_v4(const omc_drv_v4* d, omc_status_v4* out) {
  return d ? omc_get_status_v4(d->session, out) : -1;
}

static void read_v4(omc_drv_v4* d, omc_clock clock) {
  uint8_t b[1200], from, path;
  size_t n;
  while ((n = d->io.read(d->io.ctx, &from, &path, b, sizeof b)))
    if (n <= sizeof b) omc_receive_v4(d->session, from, path, b, n, omc_clock_now_us(clock));
  omc_get_status_v4(d->session, &d->status);
  if (d->status.stats.rtt_us)
    omc_session_auto_delay_v4(d->session, omc_drv_delay_for_one_way(d->status.stats.rtt_us / 2, d->frame_us));
}

static void choose_v4(omc_drv_v4* d) {
  const omc_roster_v4* roster = &d->status.roster;
  int i, self = d->status.local_peer;
  size_t len = 0;
  if (!d->connected || d->setup_sent || d->loaded || d->status.reason) return;
  if (!d->proposed) {
    int done = d->host.picks ? d->host.picks(d->host.ctx, d->mine, sizeof d->mine, &len) : 1;
    if (!done) return;
    if (done != 1 || len > sizeof d->mine || omc_propose_v4(d->session, d->mine, len)) {
      omc_session_refuse_v4(d->session, OMC_ADMIT_PICKS);
      return;
    }
    d->proposed = 1, d->picks[self].peer_id = (uint8_t)self;
    d->picks[self].data = d->mine, d->picks[self].len = len;
  }
  if (self) return;
  for (i = 0; i < roster->n_peers; ++i)
    if (!d->picks[i].data) return;
  len = d->host.setup(d->host.ctx, roster, d->picks, roster->n_peers, d->buffer, SETUP_V4_MAX);
  if (omc_setup_v4(d->session, d->buffer, len)) return;
  d->setup_sent = 1;
}

static void hold_v4(omc_drv_v4* d) {
  omc_drv_host_v4* h = &d->host;
  int guest = d->status.local_peer != 0;
  if (!d->loaded || d->ready || d->stopped) return;
  if (!d->held) {
    size_t n = 0;
    int at_start = h->barrier ? h->barrier(h->ctx, d->buffer, guest ? 0 : SETUP_V4_MAX, &n) : 1;
    if (!at_start) return;
    if (at_start < 0) { omc_leave_v4(d->session); return; }
    d->held = 1;
    if (!guest && omc_barrier_v4(d->session, n ? d->buffer : d->initial, n ? n : d->initial_len)) return;
  }
  if (guest) {
    if (!d->barrier) return;
    if ((h->start ? h->start : h->load)(h->ctx, d->barrier, d->barrier_len)) {
      omc_leave_v4(d->session);
      return;
    }
  }
  if (!omc_ready_v4(d->session, h->hash(h->ctx))) d->ready = 1;
}

static void after_v4(omc_drv_v4* d, uint32_t frame) {
  omc_result_v4 result = {0};
  uint64_t l1 = 0;
  int ended;
  result.struct_size = sizeof result;
  if (frame % d->every == 0) {
    l1 = d->host.hash(d->host.ctx);
    omc_add_hash_v4(d->session, frame, l1);
  }
  ended = d->host.over(d->host.ctx, frame, &result);
  if (ended > 0 && !d->finishing) {
    result.final_frame = frame;
    result.final_l1 = frame % d->every ? d->host.hash(d->host.ctx) : l1;
    if (omc_finish_v4(d->session, &result)) omc_leave_v4(d->session);
    else d->finishing = 1, d->finish_frame = frame;
  } else if (ended < 0) omc_leave_v4(d->session);
  omc_frame_done_v4(d->session, frame);
}

void omc_drv_after_v4(omc_drv_v4* d, uint32_t frame) {
  if (!d || d->host.run || d->pending >= d->plan.n || d->run[d->pending].frame != frame) return;
  ++d->pending;
  after_v4(d, frame);
}

static void events_v4(omc_drv_v4* d, const omc_event_v4* e, size_t n) {
  omc_drv_host_v4* h = &d->host;
  int save = 0;
  for (; n; ++e, --n) {
    if (h->event) h->event(h->ctx, e);
    switch (e->type) {
    case OMC_CONNECTED: d->connected = 1; break;
    case OMC_PROPOSAL:
      d->picks[e->peer_id].peer_id = e->peer_id;
      d->picks[e->peer_id].data = e->data;
      d->picks[e->peer_id].len = e->len;
      break;
    case OMC_SETUP:
      d->initial = e->data, d->initial_len = e->len;
      if (h->load(h->ctx, e->data, e->len)) omc_leave_v4(d->session);
      else {
        d->loaded = 1;
        if (d->status.local_peer) omc_accept_v4(d->session);
      }
      break;
    case OMC_BARRIER: d->barrier = e->data, d->barrier_len = e->len; break;
    case OMC_START: d->started = 1; break;
    case OMC_RESULT:
      if (h->receipt) {
        size_t len;
        const void* bytes = omc_session_receipt_v4(d->session, &len);
        h->receipt(h->ctx, bytes, len);
      }
      d->stopped = 1;
      break;
    case OMC_REJECTED: case OMC_VOID_ALL_V4: d->stopped = 1; break;
    case OMC_LOAD:
      if (d->finishing && e->frame <= d->finish_frame) d->finishing = 0;
      /* The legacy plan uses a negative load for "no restore". Never
       * hand out a replay whose restore would be silently skipped. */
      if (!h->run && e->frame > INT32_MAX) { omc_leave_v4(d->session); return; }
      if (h->run) h->restore(h->ctx, e->frame);
      else d->plan.load = (int32_t)e->frame;
      break;
    case OMC_SAVE:
      if (h->save) h->save(h->ctx, e->frame);
      save = 1;
      break;
    case OMC_ADVANCE:
      if (h->run) {
        h->run(h->ctx, e->frame, e->data, e->len, e->rolling_back);
        after_v4(d, e->frame);
      } else {
        omc_drv_run* r = &d->run[d->plan.n++];
        r->frame = e->frame, r->inputs = e->data, r->save = save, r->rolling_back = e->rolling_back;
      }
      save = 0;
      break;
    }
  }
}

static uint64_t fixed_time(const void* now) { return *(const uint64_t*)now; }

void omc_drv_poll_v4(omc_drv_v4* d, uint64_t now) {
  omc_clock clock = {fixed_time, &now};
  omc_drv_poll_clock_v4(d, clock);
}

void omc_drv_poll_clock_v4(omc_drv_v4* d, omc_clock clock) {
  const omc_event_v4* events;
  size_t n;
  if (!d) return;
  read_v4(d, clock);
  events = omc_session_poll_v4(d->session, omc_clock_now_us(clock), &n);
  events_v4(d, events, n);
}

const omc_drv_plan* omc_drv_frame_v4(omc_drv_v4* d, uint64_t now, const void* pads, size_t len) {
  omc_clock clock = {fixed_time, &now};
  return omc_drv_frame_clock_v4(d, clock, pads, len);
}

const omc_drv_plan* omc_drv_frame_clock_v4(omc_drv_v4* d, omc_clock clock, const void* pads, size_t len) {
  const omc_event_v4* events;
  size_t n;
  int i;
  if (!d) return NULL;
  if (d->pending != d->plan.n) return &d->plan;
  d->plan.load = -1, d->pending = d->plan.n = 0;
  read_v4(d, clock);
  if (!d->stopped && !d->status.reason) {
    choose_v4(d);
    hold_v4(d);
    if (d->started && pads) {
      const omc_roster_v4* r = &d->status.roster;
      if (len == (size_t)popcount(r->port_mask[d->status.local_peer]) * d->width)
        for (i = 0; i < r->n_ports; ++i) {
          const omc_port_v4* o = &r->ports[i];
          if (o->peer_id == d->status.local_peer)
            omc_add_input_v4(d->session, o->port, (const uint8_t*)pads + o->local_seat * d->width, d->width);
        }
    }
  }
  events = omc_update_v4(d->session, omc_clock_now_us(clock), &n);
  events_v4(d, events, n);
  d->plan.active = !d->stopped;
  return &d->plan;
}
