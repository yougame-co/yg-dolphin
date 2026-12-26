/* The match session. Packet layout: docs/WIRE.md. SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "session.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bytes.h"
#include "crypto.h"
#include "fields.h"
#include "launch.h"
#include "live.h"
#include "omc/hash.h"
#include "omc/session.h"
#include "slack.h"

#define PACKET 1200
#define HEAD 24
#define MAC 8
#define BODY (PACKET - HEAD - MAC)
#define RING 256 /* frames of inputs kept; a power of two */
#define CHECKS 64
#define MAX_EVENTS 256
#define MAX_MESSAGE (1u << 20)
#define MAX_ROW 1024
#define MAX_DELAY 15
#define MAX_PREDICTION 32
#define SLOW_US 2000000u
#define GONE_US 7000000u
#define START_US 20000000u /* from their first packet to their HELLO, and from GO to their first input */
#define LOAD_US 120000000u
#define PICK_US 90000000u /* host at the start, the guest still picking: SELECT.md "The start wait" */
#define LOBBY_US 180000000u /* from a PROPOSAL (the guest's picks are in) to the host's SETUP; SELECT.md */
#define FRAME_PAYS 100000u /* each new frame of theirs takes this off the wait: 10 a second is enough */
#define SYNC_US 166000u
/* Time sync v2's backstop: the side ahead by more than this (thousandths of a frame, v2's measure) still waits a
 * whole frame, at most once per 30 frames. A peer that can't keep full speed falls behind faster than v2's pacing
 * slows this side (0.5%); without it the lead grows to the prediction window. Normal play never gets there. */
#define TS2_BACKSTOP 2500
/* ...and only once such a lead has held TS2_PERSIST frames in a row (v2.1). A peer that can't keep full speed holds it;
 * a one-off lead after the peer's own stall (a relay outage longer than the prediction window, orca68wb W1b) is the
 * peer's to close, with its skips, and a wait here would only add a hitch on this side (a lead its skips leave, holding,
 * still gets the wait). Once it held, the backstop stays armed
 * (waits whenever past TS2_BACKSTOP) until the two sides are back within TS2_SETTLED: a slow peer pays the persistence
 * once, not every time a wait takes the lead back under the threshold. */
#define TS2_PERSIST 60
#define TS2_SETTLED 1000
#define SELECT_US 50000u /* at most one SELECT this often, unless repeating */
#define MAX_PICKS 256
#define LEAVE_US 500000u
#define MAX_IDENTITY 16384
#define STATE 44 /* frame, L1, inputs */

enum { T_HELLO = 1, T_PROPOSAL, T_SETUP, T_READY, T_GO, T_HASH, T_DESYNC, T_RESULT,
       T_BARRIER, T_ACCEPT, T_INPUT = 32, T_SYNC, T_LEAVE, T_SELECT, T_SUGGEST };
/* HELLO field 19: what this build can do beyond the contract. Each side uses a feature only when both offer it. */
enum { FEAT_SUGGEST = OMC0_FEAT_SUGGEST, FEAT_TIMESYNC2 = OMC0_FEAT_TIMESYNC2,
       FEAT_NO_PAUSE = OMC0_FEAT_NO_PAUSE, FEAT_STAGE_HAZARDS = OMC0_FEAT_STAGE_HAZARDS };
#define SUGGEST_WINDOW 120 /* frames a suggestion was used for, between two of the judge's verdicts */
#define SUGGEST_REST 600   /* frames the judge stops following a peer whose suggestions did harm */
enum { F_GUEST = 1, F_LAST = 2 };
enum { S_HELLO, S_LOBBY, S_SETUP, S_READY, S_PLAY, S_CLOSED };

typedef struct part {
  struct part* next;
  uint64_t sent_us;
  uint32_t seq;
  uint16_t len;
  uint8_t type, flags, sent;
  uint8_t data[BODY - 4];
} part;

typedef struct {
  uint32_t frame;
  uint64_t l1;
  uint8_t set, final, has_sig;
  uint8_t inputs[32], sig[64]; /* SHA-256 of everyone's inputs so far; theirs: their signature */
} check;

typedef struct {
  char name[64];
  uint8_t fp[32];
} mode;

struct omc0_session {
  omc0_config c;
  char profile[64], build[128], name[128];
  uint8_t* token;
  uint8_t id[8], key[32];
  mode modes[16];
  int n_modes;

  int state;
  uint64_t now;
  omc0_event ev[MAX_EVENTS];
  void* own[MAX_EVENTS]; /* freed once the event has been handed out */
  int n_ev, delivered;

  /* packets */
  uint32_t tx_seq, rx_top;
  uint64_t rx_mask, last_rx, last_sync;
  int heard, slow, ack_due;

  /* control messages, in order and resent until acknowledged */
  part *out, **out_end;
  uint32_t ctl_out, ctl_in;
  uint8_t* in;
  uint32_t in_len;

  /* the other side */
  int has_peer, peer_mode;
  char p_build[65], p_name[33];
  uint8_t* p_token;
  uint32_t p_token_len;
  uint8_t p_delay, window;
  uint32_t p_test_end_frame;

  /* time */
  uint32_t rtt, echo, r_frame;
  uint64_t echo_at, r_at;
  uint64_t rx_at; /* the packet being taken in arrived then (omc0_receive's time) */
  uint64_t started_at[RING], came_at[RING]; /* this side began frame f; their input for f arrived */
  omc0_slack slack;
  int has_echo, has_rtt;
  uint32_t rtt_kept[OMC_RTT_KEPT], rtt_n; /* raw round trips, a ring; rtt_n counts them all */
  float adv, p_adv;
  uint32_t since_wait;
  /* time sync v2 (FEAT_TIMESYNC2): this side's lead at each frame it ran, a ring, and their mean from SYNC */
  int16_t ts_hist[OMC0_TS2_SAMPLES];
  uint32_t ts_n;
  int32_t ts_peer; /* frames * 1000 */
  int ts_peer_has;
  uint32_t ts_waits; /* backstop waits this match */
  uint32_t ts_over;  /* frames in a row this side was past TS2_BACKSTOP */
  int ts_armed;      /* the lead held TS2_PERSIST frames: the backstop is armed until back within TS2_SETTLED */

  /* the match */
  uint8_t match, ports[2]; /* 0 here, 1 there */
  int n_ports, row[2], row_all;
  uint8_t *rows[2], *used, *scratch; /* inputs by frame, per side and together */
  uint8_t pend[OMC_MAX_PORTS * 1024];
  uint8_t fed; /* ports with an input since the last frame ran */
  uint32_t cur, next[2], acked, fin, wrong, result_end;
  check mine[CHECKS], theirs[CHECKS];
  int record_set; /* a tape continues in lockstep through its last checkpoint */
  int ready, p_ready, started, finishing, sent_result, has_p_result;
  int accepted; /* guest: past picking for this match (omc0_accept or omc0_ready). Host: the guest said so */
  uint64_t l1, p_l1;
  omc_result result, p_result;
  char left[32]; /* they left, and why; reported once their last messages had time to arrive */
  uint64_t left_us;
  omc_record* rec;
  omc0_stats st;
  int barrier; /* the complete setup has been sent, or has arrived */
  int stuck;   /* no new frame can run until they send something */
  uint64_t stalled; /* how long it has been like that */
  uint64_t updated;

  /* signed results: only when both sides showed an identity */
  omc_key me;
  uint8_t* ident[2]; /* 0 ours, 1 theirs */
  size_t ident_len[2];
  uint64_t born, start_time;
  uint32_t n_matches;
  uint64_t next_hash; /* the first frame whose HASH we haven't had */
  body part, receipt;
  uint8_t part_hash[32];
  omc_sha256_ctx inputs;
  check held, held_mine; /* the newest checkpoint with a good signature of theirs */
  uint8_t end_inputs[32], p_sig[64];
  int has_p_sig, is_void, has_ticket;

  /* SELECT: our newest pick while choosing, and the newest number of theirs */
  uint8_t sel[MAX_PICKS];
  size_t sel_len;
  uint32_t sel_num, sel_top;
  uint64_t sel_sent;
  int sel_has, sel_new;
  int proposed; /* a PROPOSAL went or came in this lobby: the lobby limit (LOBBY_US) counts */

  /* an equivalence group (OMC_EQUIV, HELLO field 9): fingerprints proven to play each other */
  uint8_t equiv[OMC_EQUIV_MAX][32], group[32], p_group[32];
  int n_equiv, sent_group, p_has_group;
  int via_group;   /* the agreed mode met through the group, not by equal fingerprints */
  uint8_t p_fp[32]; /* their fingerprint for the agreed mode */

  /* input suggestions (FEAT_SUGGEST): theirs, by the frame they say a change starts at */
  uint32_t p_feat;   /* their HELLO field 10 when it is a mask (4 bytes, the first NUL); 0 for a text release */
  uint32_t p_feat19; /* their HELLO field 19, the feature mask */
  int p_has19, offer_stage_hazards, offer_pad_layouts, offer_start_memory;
  uint8_t* sug_rows;               /* RING rows of their ports' inputs, as suggested */
  uint8_t* sug_pred;               /* RING rows: what a frame first ran with, when a suggestion was used */
  uint8_t* sug_alt;                /* RING rows: what repeating their last input would have given instead */
  uint32_t sug_frame[RING];        /* the frame a slot's suggestion is for */
  uint8_t sug_mask[RING];          /* which of their ports (by index in their row) a slot holds */
  uint32_t sug_used_at[RING];      /* frame + 1 when that frame first ran on a suggestion, else 0 */
  uint32_t sug_rx_num;             /* newest suggestion number in */
  omc0_suggest_ctx sug_ctx;         /* omc0_suggest_packet's own (single-threaded use) */
  uint32_t sug_judged, sug_win_helped, sug_win_hurt, sug_off_until;
  omc0_suggest_stats sug;
};

uint32_t omc0_features_agreed(uint32_t mine, int has19, uint32_t field19, uint32_t field10) {
  return has19 ? mine & field19 : mine & field10 & FEAT_SUGGEST;
}

/* What this side offers. */
static uint32_t my_features(const omc0_session* s) {
  return (s->c.suggest ? FEAT_SUGGEST : 0u) | (s->c.timesync2 ? FEAT_TIMESYNC2 : 0u) |
         (s->c.no_pause ? FEAT_NO_PAUSE : 0u) | (s->offer_stage_hazards ? FEAT_STAGE_HAZARDS : 0u) |
         (s->offer_pad_layouts ? OMC0_FEAT_PAD_LAYOUTS : 0u) |
         (s->offer_start_memory ? OMC_FEAT_START_MEMORY : 0u);
}

static uint32_t agreed(const omc0_session* s) {
  return omc0_features_agreed(my_features(s), s->p_has19, s->p_feat19, s->p_feat);
}

/* Input suggestions are on for this session: both sides offered them (HELLO field 19, or an older peer's 10). */
static int suggesting(const omc0_session* s) {
  return (agreed(s) & FEAT_SUGGEST) != 0;
}

/* Time sync v2 is on for this session: both sides offered it (HELLO field 19). */
static int timesync2(const omc0_session* s) {
  return (agreed(s) & FEAT_TIMESYNC2) != 0;
}

/* This side's lead over theirs by v2's measure, thousandths of a frame: half the difference of the two means.
 * 0 until both means are in. */
static int32_t ts_ahead(const omc0_session* s);

/* The mean of this side's last OMC0_TS2_SAMPLES leads, in thousandths of a frame. */
static int32_t ts_mean(const omc0_session* s) {
  uint32_t i, n = s->ts_n < OMC0_TS2_SAMPLES ? s->ts_n : OMC0_TS2_SAMPLES;
  int64_t sum = 0;
  for (i = 0; i < n; i++) sum += s->ts_hist[i];
  return n ? (int32_t)(sum * 1000 / (int64_t)n) : 0;
}

/* ---- events ---- */

static omc0_event* push(omc0_session* s, omc0_event_type t, void* own) {
  omc0_event* e;
  if (s->n_ev == MAX_EVENTS) { /* can't happen: rollbacks and messages are both bounded below it */
    free(own);
    return &s->ev[MAX_EVENTS - 1];
  }
  e = &s->ev[s->n_ev];
  memset(e, 0, sizeof *e);
  e->type = t;
  s->own[s->n_ev++] = own;
  return e;
}

static char* copy(const void* p, size_t n) { /* with a zero after it */
  char* r = (char*)malloc(n + 1);
  if (r) {
    if (n) memcpy(r, p, n);
    r[n] = 0;
  }
  return r;
}

static void push_setup(omc0_session* s, char* own, size_t len) {
  omc0_event* e = push(s, OMC0_SETUP, own);
  e->data = (uint8_t*)own, e->len = len, e->ports = s->ports[0], e->their_ports = s->ports[1];
}

static void push_text(omc0_session* s, omc0_event_type t, const char* text) {
  char* own = copy(text, strlen(text));
  push(s, t, own)->text = own ? own : "";
}

/* ---- packets ---- */

static void packet(omc0_session* s, int type, int flags, const uint8_t* body, size_t len) {
  uint8_t b[PACKET], mac[32];
  memcpy(b, "OMC0", 4);
  b[4] = s->ident[0] != NULL, b[5] = (uint8_t)type, b[6] = (uint8_t)(flags | (s->c.host ? 0 : F_GUEST));
  b[7] = s->match;
  memcpy(b + 8, s->id, 8);
  put32(b + 16, ++s->tx_seq), put32(b + 20, s->ctl_in);
  if (len) memcpy(b + HEAD, body, len);
  omc_hmac_sha256(s->key, 32, b, HEAD + len, mac);
  memcpy(b + HEAD + len, mac, MAC);
  s->ack_due = 0;
  s->c.send(s->c.ctx, b, HEAD + len + MAC);
}

static void send_sync(omc0_session* s) {
  uint8_t b[20];
  int ts2 = timesync2(s) && s->ts_n;
  put32(b, (uint32_t)s->now), put32(b + 4, s->echo);
  put32(b + 8, s->has_echo ? (uint32_t)(s->now - s->echo_at) : 0xffffffffu);
  put32(b + 12, (uint32_t)(int32_t)(s->adv * 1000));
  if (ts2) put32(b + 16, (uint32_t)ts_mean(s)); /* an older build reads the first 16 bytes only */
  s->last_sync = s->now;
  packet(s, T_SYNC, 0, b, ts2 ? 20 : 16);
}

static void send_control(omc0_session* s) {
  uint64_t wait = s->has_rtt && s->rtt * 3ull / 2 > 50000 ? s->rtt * 3ull / 2 : 50000;
  part* p;
  int n = 0;
  for (p = s->out; p && n < 16; p = p->next, n++) {
    uint8_t b[BODY];
    if (p->sent && s->now - p->sent_us < wait) continue;
    p->sent = 1, p->sent_us = s->now;
    put32(b, p->seq), memcpy(b + 4, p->data, p->len);
    packet(s, p->type, p->flags, b, p->len + 4u);
  }
}

/* The app may close now: everything still owed, three times over. */
static void send_all(omc0_session* s) {
  int i;
  for (i = 0; i < 3; i++) {
    part* p;
    for (p = s->out; p; p = p->next) p->sent = 0;
    send_control(s);
  }
}

static int control(omc0_session* s, int type, const uint8_t* body, size_t len) {
  size_t at = 0;
  do {
    part* p = (part*)calloc(1, sizeof *p);
    size_t n = len - at < sizeof p->data ? len - at : sizeof p->data;
    if (!p) return 1;
    if (n) memcpy(p->data, body + at, n);
    at += n;
    p->seq = s->ctl_out++, p->type = (uint8_t)type, p->len = (uint16_t)n;
    p->flags = at == len ? F_LAST : 0;
    *s->out_end = p, s->out_end = &p->next;
  } while (at < len);
  return 0;
}

static int send_body(omc0_session* s, int type, body* b) {
  int r = b->bad || b->n > MAX_MESSAGE || control(s, type, b->p, b->n);
  free(b->p);
  return r;
}
/* Text from outside, safe to show: whole UTF-8 characters only. */
/* blank: nothing but spaces (words() turns controls into spaces). */
static int blank(const char* t) {
  while (*t == ' ') t++;
  return !*t;
}

static void words(char* to, size_t cap, const uint8_t* v, uint32_t len) {
  uint32_t i, k, n, c;
  size_t o = 0;
  for (i = 0; i < len; i += n) {
    c = v[i], n = c < 0x80 ? 1 : c >> 5 == 6 ? 2 : c >> 4 == 14 ? 3 : c >> 3 == 30 ? 4 : 0;
    if (n > 1) c &= 0x7Fu >> n;
    for (k = 1; k < n && i + k < len && v[i + k] >> 6 == 2; k++) c = c << 6 | (v[i + k] & 0x3Fu);
    if (!n || k < n || (n > 1 && c < (n == 2 ? 0x80u : n == 3 ? 0x800u : 0x10000u)) || c > 0x10FFFF ||
        c >> 11 == 0x1B) { /* not UTF-8 */
      n = 1;
      continue;
    }
    if (o + n >= cap) break;
    /* control characters, and those that turn the text around them */
    if (c < 32 || (c >= 0x7F && c < 0xA0) || c == 0x200E || c == 0x200F || (c >= 0x2028 && c <= 0x202E) ||
        (c >= 0x2066 && c <= 0x2069))
      to[o++] = ' ';
    else memcpy(to + o, v + i, n), o += n;
  }
  to[o] = 0;
}

/* ---- match ---- */

static uint8_t* at(uint8_t* rows, int row, uint32_t frame) {
  return rows + (size_t)(frame & (RING - 1)) * (size_t)row;
}
static int bits(uint8_t m) {
  int n = 0;
  for (; m; m &= (uint8_t)(m - 1)) n++;
  return n;
}

/* ---- signed results: docs/IDENTITY.md ---- */

/* Everything both sides know about the match now that its setup is complete, written one way. */
static void match_part(omc0_session* s) {
  static const uint8_t nobody[32] = {0};
  omc_identity id[2];
  const omc_identity *h = &id[!s->c.host], *g = &id[!!s->c.host];
  const mode* m = &s->modes[s->peer_mode];
  const uint8_t* setup;
  uint8_t sha[32];
  size_t n;
  int i, seat[2] = {0, 0};
  body* b = &s->part;
  b->n = 0, b->bad = 0;
  if (!s->ident[0] || !s->ident[1] || omc_identity_read(&id[0], s->ident[0], s->ident_len[0]) ||
      omc_identity_read(&id[1], s->ident[1], s->ident_len[1]) ||
      !memcmp(id[0].session.id, id[1].session.id, 32)) /* they show us ourselves */
    return;
  setup = omc_record_setup(s->rec, &n);
  field_u(b, 1, 1, 1), field(b, 2, s->profile, strlen(s->profile));
  /* Through a group the two fingerprints differ: 3 is the host's, 14 the guest's, 15 the group. */
  field(b, 3, s->via_group && !s->c.host ? s->p_fp : m->fp, 32), field(b, 4, m->name, strlen(m->name));
  field(b, 5, h->session.id, 32), field(b, 6, g->session.id, 32);
  field(b, 7, h->nonce, 16), field(b, 8, g->nonce, 16), field_u(b, 9, s->n_matches, 4);
  for (i = 0; i < OMC_MAX_PORTS; i++) {
    int side = s->ports[0] >> i & 1 ? 0 : s->ports[1] >> i & 1 ? 1 : -1;
    uint8_t v[34];
    if (side < 0) continue;
    v[0] = (uint8_t)i, v[1] = (uint8_t)(side == !!s->c.host);
    memcpy(v + 2, seat[side] < id[side].n_seats ? id[side].seats[seat[side]].player : nobody, 32);
    seat[side]++, field(b, 10, v, 34);
  }
  omc_sha256(setup, n, sha), field(b, 11, sha, 32), field_u(b, 12, s->start_time, 8);
  s->has_ticket = h->ticket && g->ticket && h->ticket_len == g->ticket_len &&
                  !memcmp(h->ticket, g->ticket, h->ticket_len);
  if (s->has_ticket)
    omc_sha256(h->ticket, h->ticket_len, sha), field(b, 13, sha, 32);
  if (s->via_group) field(b, 14, s->c.host ? s->p_fp : m->fp, 32), field(b, 15, s->group, 32);
  if (b->bad) b->n = 0;
  omc_sha256(b->p, b->n, s->part_hash);
}

static void put_state(uint8_t* to, uint32_t frame, uint64_t l1, const uint8_t* inputs) {
  put32(to, frame), put64(to + 4, l1), memcpy(to + 12, inputs, 32);
}
static size_t put_result(uint8_t* to, const omc_result* r, const uint8_t* inputs) {
  int i;
  put_state(to, r->final_frame, r->final_l1, inputs), to += STATE;
  for (i = 0; i < r->n_ports; i++, to += 7) {
    to[0] = r->ports[i].port, to[1] = r->ports[i].placement, to[2] = r->ports[i].stocks;
    put32(to + 3, r->ports[i].damage_bits);
  }
  return STATE + 7u * r->n_ports;
}

#define MAX_SIGNED (STATE + 7 * OMC_MAX_PORTS)
/* Ours, or a check of theirs. 0 = ok. */
static int sign(omc0_session* s, const char* purpose, const uint8_t* v, size_t n, uint8_t* sig) {
  uint8_t m[32 + MAX_SIGNED];
  memcpy(m, s->part_hash, 32), memcpy(m + 32, v, n);
  return omc_sign(&s->me, purpose, m, 32 + n, sig);
}
static int verify(omc0_session* s, const char* purpose, const uint8_t* v, size_t n, const uint8_t* sig) {
  uint8_t m[32 + MAX_SIGNED];
  omc_identity them;
  memcpy(m, s->part_hash, 32), memcpy(m + 32, v, n);
  return omc_identity_read(&them, s->ident[1], s->ident_len[1]) ||
         omc_verify(them.session.id, purpose, m, 32 + n, sig);
}

static int new_match(omc0_session* s, uint8_t here, uint8_t there, const uint8_t* setup, size_t len) {
  static const char hex[] = "0123456789abcdef";
  uint8_t list[OMC_MAX_PORTS];
  char fp[65], p_fp[65], group[65];
  int i, w = s->c.input_bytes;
  s->ports[0] = here, s->ports[1] = there, s->n_ports = 0;
  for (i = 0; i < OMC_MAX_PORTS; i++)
    if ((here | there) >> i & 1) list[s->n_ports++] = (uint8_t)i;
  s->row[0] = bits(here) * w, s->row[1] = bits(there) * w, s->row_all = s->n_ports * w;
  for (i = 0; i < 2; i++) free(s->rows[i]), s->rows[i] = (uint8_t*)calloc(RING, (size_t)s->row[i]);
  free(s->scratch);
  s->scratch = (uint8_t*)malloc((size_t)RING * (size_t)s->row[1]);
  free(s->sug_rows), free(s->sug_pred), free(s->sug_alt);
  s->sug_rows = (uint8_t*)calloc(RING, (size_t)s->row[1]);
  s->sug_pred = (uint8_t*)calloc(RING, (size_t)s->row[1]);
  s->sug_alt = (uint8_t*)calloc(RING, (size_t)s->row[1]);
  memset(s->sug_frame, 0xff, sizeof s->sug_frame), memset(s->sug_mask, 0, sizeof s->sug_mask);
  memset(s->sug_used_at, 0, sizeof s->sug_used_at);
  s->sug_rx_num = 0, s->sug_judged = s->sug_win_helped = s->sug_win_hurt = s->sug_off_until = 0;
  { int on = suggesting(s); memset(&s->sug, 0, sizeof s->sug), s->sug.negotiated = on; }
  omc_record_free(s->rec);
  s->rec = omc_record_new();
  if (!s->rows[0] || !s->rows[1] || !s->scratch || !s->rec) return 1;
  s->fed = 0, s->barrier = 0, s->stuck = 0, s->stalled = 0, s->proposed = 0;
  memset(s->pend, 0, sizeof s->pend);
  memset(s->mine, 0, sizeof s->mine), memset(s->theirs, 0, sizeof s->theirs);
  memset(&s->st, 0, sizeof s->st);
  s->cur = s->next[0] = s->next[1] = s->acked = s->fin = s->c.first_frame;
  s->wrong = UINT32_MAX, s->adv = s->p_adv = 0, s->since_wait = 0;
  s->ts_n = 0, s->ts_peer = 0, s->ts_peer_has = 0, s->ts_waits = 0, s->ts_over = 0, s->ts_armed = 0;
  s->r_frame = 0, s->r_at = 0;
  memset(s->started_at, 0, sizeof s->started_at), memset(s->came_at, 0, sizeof s->came_at);
  memset(&s->slack, 0, sizeof s->slack);
  s->ready = s->p_ready = s->started = s->accepted = 0;
  s->record_set = s->finishing = s->sent_result = s->has_p_result = 0;
  s->part.n = s->receipt.n = 0, s->n_matches++, s->next_hash = 0, s->has_p_sig = s->is_void = 0;
  omc_sha256_init(&s->inputs);
  memset(&s->held, 0, sizeof s->held), memset(&s->held_mine, 0, sizeof s->held_mine);
  for (i = 0; i < 32; i++) {
    uint8_t b = s->modes[s->peer_mode].fp[i], p = s->p_fp[i], g = s->group[i];
    fp[i * 2] = hex[b >> 4], fp[i * 2 + 1] = hex[b & 15];
    p_fp[i * 2] = hex[p >> 4], p_fp[i * 2 + 1] = hex[p & 15];
    group[i * 2] = hex[g >> 4], group[i * 2 + 1] = hex[g & 15];
  }
  fp[64] = p_fp[64] = group[64] = 0;
  omc_record_set(s->rec, "contract", "omc-0");
  omc_record_set(s->rec, "profile", s->profile);
  omc_record_set(s->rec, "mode", s->modes[s->peer_mode].name);
  omc_record_set(s->rec, "fingerprint", fp);
  omc_record_set(s->rec, "build", s->build);
  omc_record_set(s->rec, "other-build", s->p_build);
  if (s->via_group) { /* met through an equivalence group: both real fingerprints, and the group */
    omc_record_set(s->rec, "other-fingerprint", p_fp);
    omc_record_set(s->rec, "equiv_group", group);
  }
  return omc_record_set_setup(s->rec, setup, len) ||
         omc_record_input_format(s->rec, s->c.first_frame, list, s->n_ports, s->c.input_bytes);
}

/* Everybody's input for a frame; the other side's last known one when theirs isn't here yet. */
/* Their inputs for a frame not yet confirmed: their last confirmed input, except each port whose newest suggestion
 * (for a frame after the last confirmed one, at or before f) says it changed. Returns 1 when a suggestion was used.
 * `alt` (may be NULL) gets the plain repeat of their last input. */
static int predict_theirs(const omc0_session* s, uint32_t f, uint8_t* out, uint8_t* alt) {
  static const uint8_t none[MAX_ROW] = {0};
  const uint8_t* last = s->next[1] == s->c.first_frame ? none : at(s->rows[1], s->row[1], s->next[1] - 1);
  int k, used = 0, w = s->c.input_bytes, n = s->row[1] / (w ? w : 1);
  uint32_t g, lo = f - s->next[1] > MAX_PREDICTION + MAX_DELAY ? f - MAX_PREDICTION - MAX_DELAY : s->next[1];
  memcpy(out, last, (size_t)s->row[1]);
  if (alt) memcpy(alt, last, (size_t)s->row[1]);
  if (!s->sug_rows || !suggesting(s) || s->cur < s->sug_off_until) return 0;
  for (k = 0; k < n; k++)
    for (g = f + 1; g-- > lo;) {
      uint32_t slot = g & (RING - 1);
      if (s->sug_frame[slot] != g || !(s->sug_mask[slot] >> k & 1)) continue;
      memcpy(out + k * w, s->sug_rows + (size_t)slot * (size_t)s->row[1] + (size_t)(k * w), (size_t)w);
      used = 1;
      break;
    }
  return used;
}

static void inputs_for(omc0_session* s, uint32_t f, uint8_t* out) {
  static const uint8_t none[MAX_ROW] = {0};
  uint8_t guess[MAX_ROW];
  const uint8_t* from[2];
  uint32_t last = f < s->next[1] ? f : s->next[1] - 1;
  int i, w = s->c.input_bytes;
  from[0] = at(s->rows[0], s->row[0], f);
  from[1] = s->next[1] == s->c.first_frame ? none : at(s->rows[1], s->row[1], last);
  if (f >= s->next[1] && predict_theirs(s, f, guess, NULL)) from[1] = guess;
  for (i = 0; i < OMC_MAX_PORTS; i++) {
    int side = s->ports[0] >> i & 1 ? 0 : s->ports[1] >> i & 1 ? 1 : -1;
    if (side < 0) continue;
    memcpy(out, from[side], (size_t)w);
    out += w, from[side] += w;
  }
}

static void desync(omc0_session* s, uint32_t frame, uint64_t mine, uint64_t theirs, int tell) {
  omc0_event* e;
  if (s->state < S_SETUP || s->state > S_PLAY) return;
  if (tell) {
    body b = {0};
    field_u(&b, 1, frame, 4), field_u(&b, 2, mine, 8), field_u(&b, 3, theirs, 8);
    field_u(&b, 4, s->match, 1);
    send_body(s, T_DESYNC, &b);
  }
  s->is_void = 1;
  e = push(s, OMC0_DESYNC, NULL);
  e->frame = frame, e->mine = mine, e->theirs = theirs;
  s->state = S_LOBBY;
}

static void compare(omc0_session* s, uint32_t frame) {
  uint32_t i = frame / s->c.hash_every % CHECKS;
  const check *a = &s->mine[i], *b = &s->theirs[i];
  if (!a->set || !a->final || !b->set || a->frame != frame || b->frame != frame) return;
  if (s->part.n && b->has_sig) { /* over the inputs we know were played, so theirs can't be others */
    uint8_t v[STATE];
    put_state(v, frame, b->l1, a->inputs);
    if (!verify(s, "omc hash1", v, STATE, b->sig)) s->held = *b, s->held_mine = *a;
  }
  if (a->l1 == b->l1) s->st.checks_equal++;
  else desync(s, frame, a->l1, b->l1, 1);
}

static void try_start(omc0_session* s) {
  if (s->state != S_READY || !s->p_ready || s->started) return;
  if (s->l1 != s->p_l1) {
    desync(s, s->c.first_frame, s->l1, s->p_l1, 1);
    return;
  }
  if (!s->c.host) return; /* waits for GO */
  if (control(s, T_GO, NULL, 0)) return;
  s->started = 1, s->state = S_PLAY, s->stalled = 0;
  push(s, OMC0_START, NULL);
}

static int same_result(const omc0_session* s) {
  const omc_result *a = &s->result, *b = &s->p_result;
  int i, same = a->final_frame == b->final_frame && a->final_l1 == b->final_l1 &&
                a->input_hash == b->input_hash && a->n_ports == b->n_ports;
  for (i = 0; same && i < a->n_ports; i++)
    same = a->ports[i].port == b->ports[i].port && a->ports[i].placement == b->ports[i].placement &&
           a->ports[i].stocks == b->ports[i].stocks &&
           a->ports[i].damage_bits == b->ports[i].damage_bits;
  return same;
}

static void try_result(omc0_session* s) {
  const omc_result *a = &s->result, *b = &s->p_result;
  if (s->state != S_PLAY || !s->has_p_result) return;
  if (!s->sent_result) {
    /* They ended on a frame that ran here and can't change any more, and it didn't end here. */
    if (!s->finishing && s->fin > b->final_frame) desync(s, b->final_frame, 0, b->final_l1, 1);
    return;
  }
  if (!same_result(s)) {
    desync(s, a->final_frame, a->final_l1, b->final_l1, 1);
    return;
  }
  if (s->out && s->out->seq < s->result_end) return; /* they may not have ours: not agreed yet */
  omc_record_set_result(s->rec, a);
  push(s, OMC0_RESULT, NULL);
  s->state = S_LOBBY;
}

/* Is the complete setup (or, before there is one, the setup) a match we play? */
static int unfair(omc0_session* s, const void* rec, size_t len, uint8_t ports, int complete) {
  const uint8_t* first = NULL;
  size_t n = 0;
  if (!s->c.check) return 0;
  if (complete) first = omc_record_setup(s->rec, &n);
  return s->c.check(s->modes[s->peer_mode].name, rec, len, first, n, ports) != 0;
}

/* They broke the contract. */
static void refuse(omc0_session* s) {
  omc0_leave(s, "error");
  push_text(s, OMC0_LEFT, "error");
}

/* ---- control messages ---- */

static int in_group(const omc0_session* s, const uint8_t* fp) {
  int i;
  for (i = 0; i < s->n_equiv; i++)
    if (!memcmp(s->equiv[i], fp, 32)) return 1;
  return 0;
}

static void on_hello(omc0_session* s, const uint8_t* p, size_t n) {
  const uint8_t *v, *all = p;
  char profile[64] = "";
  uint32_t len;
  size_t left = n;
  int key, i, same_name = 0, best = -1, rank = 0, group;
  if (s->state != S_HELLO) return;
  s->window = s->c.max_prediction;
  while ((key = next_field(&p, &left, &v, &len))) {
    if (key == 2) words(profile, sizeof profile, v, len);
    if (key == 4) words(s->p_build, sizeof s->p_build, v, len);
    if (key == 5) words(s->p_name, sizeof s->p_name, v, len);
    if (key == 6 && !s->p_token) s->p_token = (uint8_t*)copy(v, len), s->p_token_len = len;
    if (key == 7) s->p_delay = (uint8_t)number(v, len);
    if (key == 8 && number(v, len) < s->window) s->window = (uint8_t)number(v, len);
    if (key == 9 && len == 32) memcpy(s->p_group, v, 32), s->p_has_group = 1;
    /* Field 10 is a feature mask only as Orca sends it: exactly 4 bytes, the first NUL. Anything else there is a
     * peer's text engine release (a kit's): OMC0 doesn't enforce releases, so it is ignored, and its last byte
     * can never turn suggestions on ("2025" and "0.9.67" end in an odd byte). */
    if (key == 10 && len == 4 && !v[0]) s->p_feat = (uint32_t)number(v, len);
    /* As omc reads it: a duplicate or a wrong size offers nothing, and field 10 doesn't stand in. */
    if (key == OMC0_HELLO_FEATURES)
      s->p_feat19 = !s->p_has19 && len == 4 ? get32(v) : 0, s->p_has19 = 1;
    if (key == OMC0_HELLO_TEST_END && len == 4) s->p_test_end_frame = get32(v);
    if (key == 16 && !s->ident[1] && len <= MAX_IDENTITY)
      s->ident[1] = (uint8_t*)copy(v, len), s->ident_len[1] = len;
  }
  if (blank(s->p_name)) strcpy(s->p_name, "Player"); /* an older build may have sent none */
  /* Both sides work this out alone and reach the same answer: the host's first mode that fits. A mode fits with
   * equal fingerprints, or through the group: both sent the same group and it holds both fingerprints. */
  group = s->sent_group && s->p_has_group && !memcmp(s->group, s->p_group, 32);
  for (i = 0; i < s->n_modes; i++) {
    int theirs = 0;
    for (p = all, left = n; (key = next_field(&p, &left, &v, &len));) {
      if (key != 3) continue;
      if (len > 32 && len - 32 == strlen(s->modes[i].name) &&
          !memcmp(v + 32, s->modes[i].name, len - 32)) {
        int equal = !memcmp(v, s->modes[i].fp, 32);
        same_name = 1;
        if (equal || (group && in_group(s, v) && in_group(s, s->modes[i].fp))) {
          if (best < 0 || (!s->c.host && theirs < rank)) {
            best = i, rank = theirs, s->via_group = !equal;
            memcpy(s->p_fp, v, 32);
          }
        }
      }
      theirs++;
    }
  }
  s->peer_mode = best;
  if (strcmp(profile, s->profile) || best < 0) {
    s->state = S_CLOSED;
    send_all(s);
    push_text(s, OMC0_REJECTED,
              strcmp(profile, s->profile) ? "profile" : same_name ? "fingerprint" : "mode");
    return;
  }
  s->state = S_LOBBY, s->has_peer = 1;
  push_text(s, OMC0_CONNECTED, s->modes[best].name);
}

static void on_control(omc0_session* s, int type, const uint8_t* p, size_t n) {
  const uint8_t *v, *rec = NULL, *extra = NULL;
  uint64_t num[5] = {0}, time = 0;
  uint32_t len, rec_len = 0;
  omc_result r;
  int key;
  if (type == T_HELLO) {
    on_hello(s, p, n);
    return;
  }
  if (!s->has_peer || s->state == S_CLOSED) return;
  memset(&r, 0, sizeof r);
  while ((key = next_field(&p, &n, &v, &len))) {
    if (key < 5 && len <= 8) num[key] = number(v, len);
    if (key == 5) rec = v, rec_len = len;
    if (key == 16 && len == 8) time = get64(v);
    if (key == 16 && len == 64) extra = v;
    if (key == 6 && len == 7 && r.n_ports < OMC_MAX_PORTS) {
      omc_port_result* q = &r.ports[r.n_ports++];
      q->port = v[0], q->placement = v[1], q->stocks = v[2], q->damage_bits = get32(v + 3);
    }
  }
  if (type == T_PROPOSAL && rec) {
    char* own = copy(rec, rec_len);
    omc0_event* e = push(s, OMC0_PROPOSAL, own);
    e->data = (uint8_t*)own, e->len = own ? rec_len : 0;
    if (s->state == S_LOBBY) s->proposed = 1, s->stalled = 0; /* their picks are in: the lobby limit counts */
  } else if (type == T_SETUP && rec && !s->c.host) {
    uint8_t h = (uint8_t)num[1], g = (uint8_t)num[2];
    char* own = copy(rec, rec_len);
    if (s->state != S_LOBBY || !own || !h || !g || (h & g) || bits(h) * s->c.input_bytes > MAX_ROW ||
        bits(g) * s->c.input_bytes > MAX_ROW || unfair(s, rec, rec_len, h | g, 0) ||
        new_match(s, g, h, rec, rec_len)) {
      free(own);
      refuse(s);
      return;
    }
    s->match = (uint8_t)num[3], s->state = S_SETUP, s->start_time = time;
    push_setup(s, own, rec_len);
  } else if (type == T_BARRIER && rec && !s->c.host && s->state == S_SETUP && !s->barrier) {
    char* own;
    omc0_event* e;
    if (unfair(s, rec, rec_len, s->ports[0] | s->ports[1], 1)) {
      refuse(s);
      return;
    }
    own = copy(rec, rec_len);
    e = push(s, OMC0_BARRIER, own);
    e->data = (uint8_t*)own, e->len = own ? rec_len : 0;
    s->barrier = 1, omc_record_set_setup(s->rec, rec, rec_len);
  } else if (type == T_ACCEPT && s->c.host && (s->state == S_SETUP || s->state == S_READY) &&
             (uint8_t)num[3] == s->match) {
    s->stalled = s->accepted ? s->stalled : 0, s->accepted = 1; /* the load limit counts from here */
  } else if (type == T_READY && (s->state == S_SETUP || s->state == S_READY)) {
    if (s->c.host && !s->accepted) s->stalled = 0, s->accepted = 1; /* as T_ACCEPT */
    s->p_ready = 1, s->p_l1 = num[1];
    try_start(s);
  } else if (type == T_GO && !s->c.host && s->state == S_READY && s->p_ready) {
    s->started = 1, s->state = S_PLAY, s->stalled = 0;
    push(s, OMC0_START, NULL);
  } else if (type == T_HASH && s->state == S_PLAY && (uint32_t)num[1] >= s->next_hash) {
    check* c = &s->theirs[(uint32_t)num[1] / s->c.hash_every % CHECKS];
    c->frame = (uint32_t)num[1], c->l1 = num[2], c->set = 1, c->has_sig = extra != NULL;
    if (extra) memcpy(c->sig, extra, 64);
    s->next_hash = (uint64_t)c->frame + 1; /* each once: checking a signature takes time */
    compare(s, c->frame);
  } else if (type == T_DESYNC && (uint8_t)num[4] == s->match) {
    desync(s, (uint32_t)num[1], num[3], num[2], 0);
  } else if (type == T_RESULT && s->state == S_PLAY) {
    r.final_frame = (uint32_t)num[1], r.final_l1 = num[2], r.input_hash = num[3];
    s->p_result = r, s->has_p_result = 1, s->has_p_sig = extra != NULL;
    if (extra) memcpy(s->p_sig, extra, 64);
    try_result(s);
  }
}

/* ---- input suggestions ---- */

/* A frame that first ran on a suggestion is now confirmed: did the suggestion get it right where repeating their last
 * input wouldn't have (helped), or the other way round (hurt)? Over each window, more harm than help stops their
 * suggestions for a while. */
static void judge(omc0_session* s, uint32_t f, const uint8_t* got) {
  uint32_t slot = f & (RING - 1);
  const uint8_t* pred = s->sug_pred + (size_t)slot * (size_t)s->row[1];
  const uint8_t* alt = s->sug_alt + (size_t)slot * (size_t)s->row[1];
  int right = !memcmp(pred, got, (size_t)s->row[1]), plain = !memcmp(alt, got, (size_t)s->row[1]);
  s->sug_used_at[slot] = 0;
  if (right && !plain) s->sug.helped++, s->sug_win_helped++;
  if (!right && plain) s->sug.hurt++, s->sug_win_hurt++;
  if (++s->sug_judged < SUGGEST_WINDOW) return;
  if (s->sug_win_hurt > s->sug_win_helped) s->sug_off_until = s->cur + SUGGEST_REST, s->sug.judge_off++;
  s->sug_judged = s->sug_win_helped = s->sug_win_hurt = 0;
}

static void on_suggest(omc0_session* s, const uint8_t* p, size_t n) {
  uint32_t f, num, slot;
  int port, k, w = s->c.input_bytes;
  uint8_t in[MAX_ROW];
  if (s->state != S_PLAY || !suggesting(s) || !s->sug_rows || n < 9 + (size_t)w || w > MAX_ROW) return;
  f = get32(p), num = get32(p + 4), port = p[8];
  if (num <= s->sug_rx_num || port >= OMC_MAX_PORTS || !(s->ports[1] >> port & 1)) return;
  s->sug_rx_num = num, s->sug.received++;
  if (f < s->next[1] || f >= s->cur + RING / 2) return; /* confirmed already, or nonsense */
  memcpy(in, p + 9, (size_t)w);
  if (s->c.clean) s->c.clean(in);
  k = bits((uint8_t)(s->ports[1] & ((1u << port) - 1)));
  slot = f & (RING - 1);
  if (s->sug_frame[slot] != f) s->sug_frame[slot] = f, s->sug_mask[slot] = 0;
  memcpy(s->sug_rows + (size_t)slot * (size_t)s->row[1] + (size_t)(k * w), in, (size_t)w);
  s->sug_mask[slot] |= (uint8_t)(1u << k);
}

void omc0_suggest_prepare(const omc0_session* s, omc0_suggest_ctx* x) {
  x->ok = s->state == S_PLAY && s->started && suggesting(s) && s->c.input_bytes <= MAX_ROW;
  x->frame = s->cur + s->c.delay;
  x->match = s->match, x->ports = s->ports[0], x->host = (uint8_t)!!s->c.host, x->ident = s->ident[0] != NULL;
  memcpy(x->id, s->id, 8), memcpy(x->key, s->key, 32);
  x->input_bytes = s->c.input_bytes, x->clean = s->c.clean;
}

size_t omc0_suggest_build(omc0_suggest_ctx* x, int port, const void* input, uint8_t* out, size_t cap) {
  size_t len = HEAD + 9 + (size_t)x->input_bytes;
  uint8_t mac[32];
  if (!x->ok || port < 0 || port >= OMC_MAX_PORTS || !(x->ports >> port & 1) || !input || len + MAC > cap ||
      len + MAC > PACKET)
    return 0;
  memcpy(out, "OMC0", 4);
  out[4] = x->ident, out[5] = T_SUGGEST, out[6] = (uint8_t)(x->host ? 0 : F_GUEST), out[7] = x->match;
  memcpy(out + 8, x->id, 8);
  put32(out + 16, 0), put32(out + 20, 0); /* its own numbers: outside the packet sequence, never acknowledged */
  put32(out + HEAD, x->frame), put32(out + HEAD + 4, ++x->num), out[HEAD + 8] = (uint8_t)port;
  memcpy(out + HEAD + 9, input, x->input_bytes);
  if (x->clean) x->clean(out + HEAD + 9);
  omc_hmac_sha256(x->key, 32, out, len, mac);
  memcpy(out + len, mac, MAC);
  x->sent++;
  return len + MAC;
}

size_t omc0_suggest_packet(omc0_session* s, int port, const void* input, uint8_t* out, size_t cap) {
  size_t n;
  omc0_suggest_prepare(s, &s->sug_ctx);
  n = omc0_suggest_build(&s->sug_ctx, port, input, out, cap);
  s->sug.sent = s->sug_ctx.sent;
  return n;
}

void omc0_get_suggest(const omc0_session* s, omc0_suggest_stats* out) {
  *out = s->sug;
}

/* ---- other packets ---- */

static void on_input(omc0_session* s, const uint8_t* p, size_t n) {
  uint32_t frame, ack, first, count, f;
  int row = s->row[1];
  if (n < 13 || (s->state != S_PLAY && s->state != S_READY)) return;
  frame = get32(p), ack = get32(p + 4), first = get32(p + 8), count = p[12];
  if (ack > s->acked && ack <= s->next[0]) s->acked = ack;
  if ((frame > s->r_frame || !s->r_at) && frame < s->cur + RING) s->r_frame = frame, s->r_at = s->rx_at;
  if (!count || first > s->next[1] || s->next[1] - first >= count) return;
  if (s->next[1] >= s->cur + RING / 2) return;
  if (omc_unpack(p + 13, n - 13, s->scratch, (size_t)row, (size_t)row, count)) return;
  for (f = s->next[1]; f < first + count && f < s->cur + RING / 2; f++) {
    uint8_t* got = s->scratch + (size_t)(f - first) * (size_t)row;
    int i;
    for (i = 0; s->c.clean && i < row; i += s->c.input_bytes) s->c.clean(got + i);
    memcpy(at(s->rows[1], row, f), got, (size_t)row);
    s->next[1] = f + 1;
    if (s->sug_used_at[f & (RING - 1)] == f + 1) judge(s, f, got);
    if (f < s->cur) { /* late: the frame already ran on a prediction */
      if (s->started_at[f % RING]) omc0_slack_add(&s->slack, (int64_t)s->started_at[f % RING] - (int64_t)s->rx_at);
    } else {
      s->came_at[f % RING] = s->rx_at; /* in time: counted when the frame starts */
    }
    s->stalled -= s->stalled < FRAME_PAYS ? s->stalled : FRAME_PAYS;
    if (f < s->cur && f < s->wrong) {
      uint8_t want[OMC_MAX_PORTS * 1024];
      inputs_for(s, f, want);
      if (memcmp(want, at(s->used, s->row_all, f), (size_t)s->row_all)) s->wrong = f;
    }
  }
}

static void on_sync(omc0_session* s, const uint8_t* p, size_t n) {
  uint32_t hold;
  if (n < 16) return;
  s->echo = get32(p), s->echo_at = s->rx_at, s->has_echo = 1;
  s->p_adv = (float)(int32_t)get32(p + 12) / 1000;
  if (n >= 20 && timesync2(s)) s->ts_peer = (int32_t)get32(p + 16), s->ts_peer_has = 1;
  hold = get32(p + 8);
  if (hold != 0xffffffffu) {
    uint32_t t = (uint32_t)s->rx_at - get32(p + 4) - hold;
    if (t < GONE_US) {
      s->rtt = s->has_rtt ? s->rtt + (uint32_t)(((int32_t)t - (int32_t)s->rtt) / 8) : t;
      s->has_rtt = 1;
      s->rtt_kept[s->rtt_n++ % OMC_RTT_KEPT] = t;
    }
  }
}

/* Their newest pick while they choose. Only ever shown: never binding, never recorded. */
static void on_select(omc0_session* s, const uint8_t* p, size_t n) {
  uint32_t num;
  char* own;
  omc0_event* e = NULL;
  int i;
  if (s->state != S_LOBBY || n < 4 || n - 4 > MAX_PICKS || (num = get32(p)) <= s->sel_top) return;
  s->sel_top = num, s->stalled = 0; /* still choosing: the lobby limit starts again */
  own = copy(p + 4, n - 4);
  if (!own) return;
  for (i = s->delivered; i < s->n_ev; i++) /* one waiting SELECT at most: the newest */
    if (s->ev[i].type == OMC0_SELECT) {
      free(s->own[i]), s->own[i] = own, e = &s->ev[i];
      break;
    }
  if (!e) {
    if (s->n_ev > MAX_EVENTS / 2) {
      free(own);
      return;
    }
    e = push(s, OMC0_SELECT, own);
  }
  e->data = (uint8_t*)own, e->len = n - 4;
}

static void send_select(omc0_session* s) {
  uint8_t b[4 + MAX_PICKS];
  put32(b, s->sel_num), memcpy(b + 4, s->sel, s->sel_len);
  s->sel_sent = s->now, s->sel_new = 0;
  packet(s, T_SELECT, 0, b, 4 + s->sel_len);
}

static int receive_packet(omc0_session* s, const void* packet_, size_t len, uint64_t now, int leaving) {
  const uint8_t* b = (const uint8_t*)packet_;
  uint8_t mac[32], diff = 0;
  uint32_t seq, back, ack;
  size_t n;
  int type, flags, match, i;
  if (s->state == S_CLOSED || len < HEAD + MAC || len > PACKET ||
      memcmp(b, "OMC", 3) || memcmp(b + 8, s->id, 8))
    return 0;
  /* They can quit before our first update. Only LEAVE may precede our HELLO. */
  if (leaving) {
    if (b[3] != '0' || b[5] != T_HELLO) return 0;
  } else if (!s->ctl_out && (b[3] != '0' || b[5] != T_LEAVE)) return 0;
  n = len - MAC;
  if (!!(b[6] & F_GUEST) == !s->c.host) return 0; /* our own packet, sent back at us */
  omc_hmac_sha256(s->key, 32, b, n, mac);
  for (i = 0; i < MAC; i++) diff |= (uint8_t)(mac[i] ^ b[n + (size_t)i]);
  if (diff) return 0;
  if (b[5] == T_SUGGEST) { /* outside the packet sequence: its own number orders it */
    if (b[3] == '0' && b[7] == s->match) on_suggest(s, b + HEAD, n - HEAD);
    /* 0 even when used: a SUGGEST only feeds predictions. Nonzero would let omc0_udp_accept move the
       peer's address to wherever a captured, replayed SUGGEST came from (it has no replay window). */
    return 0;
  }
  seq = get32(b + 16);
  if (seq > s->rx_top) {
    back = seq - s->rx_top;
    s->rx_mask = back > 63 ? 0 : s->rx_mask << back;
    s->rx_top = seq, back = 0;
  } else {
    back = s->rx_top - seq;
  }
  if (back > 63 || s->rx_mask >> back & 1) return 0;
  s->rx_mask |= 1ull << back;
  if (leaving) return 1; /* authenticated address only; never negotiate an unfinished offer */

  if (b[3] != '0') { /* header and mac stay the same in every version, so this is really them */
    if (s->state == S_HELLO) s->state = S_CLOSED, send_all(s), push_text(s, OMC0_REJECTED, "contract");
    return 1;
  }
  s->rx_at = now;
  if (now > s->now) s->now = now;
  if (!s->heard) s->stalled = 0;
  s->last_rx = s->now, s->heard = 1, s->slow = 0;
  ack = get32(b + 20);
  while (s->out && s->out->seq < ack && s->out->sent) {
    part* p = s->out;
    s->out = p->next;
    if (!s->out) s->out_end = &s->out;
    free(p);
  }
  try_result(s);
  type = b[5], flags = b[6], match = b[7], b += HEAD, n -= HEAD;
  if (type == T_INPUT) {
    if (match == s->match) on_input(s, b, n);
  } else if (type == T_SYNC) {
    on_sync(s, b, n);
  } else if (type == T_LEAVE) {
    if (!s->left_us) {
      words(s->left, sizeof s->left, b, (uint32_t)n), s->left_us = s->now + LEAVE_US;
      if (!strcmp(s->left, "load")) strcpy(s->left, "load-here"); /* they gave up on this side's load */
    }
  } else if (type == T_SELECT) {
    on_select(s, b, n);
  } else if (type < T_INPUT && n >= 4) {
    uint8_t* grown;
    s->ack_due = 1;
    if (get32(b) != s->ctl_in || s->n_ev > MAX_EVENTS / 2) return 1;
    if (type == T_SETUP && s->n_ev > s->delivered) return 1; /* the app hasn't seen the last match end */
    n -= 4;
    if (n > MAX_MESSAGE - s->in_len) return 1;
    grown = (uint8_t*)realloc(s->in, s->in_len + n + 1);
    if (!grown) return 1;
    s->in = grown;
    memcpy(s->in + s->in_len, b + 4, n);
    s->in_len += (uint32_t)n, s->ctl_in++;
    if (flags & F_LAST) {
      n = s->in_len, s->in_len = 0;
      on_control(s, type, s->in, n);
    }
  }
  return 1;
}

int omc0_receive(omc0_session* s, const void* packet, size_t len, uint64_t now) {
  return receive_packet(s, packet, len, now, 0);
}

int omc0_peer_hello(omc0_session* s, const void* packet, size_t len) {
  return receive_packet(s, packet, len, 0, 1);
}

/* ---- every frame ---- */

/* How long they may keep us waiting now, whatever else they send. 0 = we aren't waiting for them. */
/* Loading counts only once both are past picking: the host by its SETUP, the guest by omc0_accept or READY.
 * Until then they may still be on a select screen, which has no limit while packets come (SELECT.md).
 * The lobby has one once a PROPOSAL went or came (the guest's picks are in): LOBBY_US to the host's SETUP,
 * started again by any new pick (SELECT either way), so a setup that never comes ends with OMC0_LEFT "lobby". */
static uint64_t patience(const omc0_session* s) {
  if (s->state == S_HELLO) return s->heard ? START_US : s->c.meet_us;
  if (s->state == S_LOBBY) return s->proposed ? LOBBY_US : 0;
  if (s->state == S_SETUP) return s->accepted && !s->c.host && !s->barrier ? LOAD_US : 0;
  if (s->state == S_READY) return s->accepted ? LOAD_US : PICK_US;
  if (s->state != S_PLAY || !s->stuck) return 0;
  return s->next[1] == s->c.first_frame ? START_US : GONE_US;
}

static void send_inputs(omc0_session* s) {
  uint32_t f = s->acked;
  int packets, row = s->row[0];
  for (packets = 0; packets < 4; packets++) {
    uint8_t b[BODY];
    uint32_t n = s->next[0] - f, wrap = RING - (f & (RING - 1));
    size_t len = 0;
    if (n > wrap) n = wrap;
    if (n > 255) n = 255;
    while (n && !(len = omc_pack(at(s->rows[0], row, f), (size_t)row, (size_t)row, n, b + 13,
                                 sizeof b - 13)))
      n /= 2;
    put32(b, s->cur), put32(b + 4, s->next[1]), put32(b + 8, f), b[12] = (uint8_t)n;
    packet(s, T_INPUT, 0, b, 13 + len);
    f += n;
    if (f == s->next[0] || !n) break;
  }
}

static uint8_t prediction_window(const omc0_session* s) {
  return s->record_set ? 0 : s->window;
}

static void play(omc0_session* s) {
  const uint8_t window = prediction_window(s);
  uint32_t lim, f;
  int i, can, redo, w = s->c.input_bytes;

  /* Frames that ran with their true inputs are final: record them, send their checkpoints. */
  lim = s->next[1] < s->cur ? s->next[1] : s->cur;
  if (s->wrong < lim) lim = s->wrong;
  if (s->finishing && lim > s->result.final_frame + 1) lim = s->result.final_frame + 1;
  for (; s->fin < lim; s->fin++) {
    check* c = &s->mine[s->fin / s->c.hash_every % CHECKS];
    /* CupLive copies only these finalized rows, never predicted ADVANCEs. */
    omc_record_add_input(s->rec, s->fin, at(s->used, s->row_all, s->fin));
    omc_sha256_update(&s->inputs, at(s->used, s->row_all, s->fin), (size_t)s->row_all);
    if (c->set && !c->final && c->frame == s->fin) {
      body b = {0};
      c->final = 1;
      omc_record_add_hash(s->rec, c->frame, c->l1);
      field_u(&b, 1, c->frame, 4), field_u(&b, 2, c->l1, 8);
      if (s->part.n) {
        omc_sha256_ctx so_far = s->inputs;
        uint8_t v[STATE], sig[64];
        omc_sha256_final(&so_far, c->inputs);
        put_state(v, c->frame, c->l1, c->inputs);
        if (!sign(s, "omc hash1", v, STATE, sig)) field(&b, 16, sig, 64);
      }
      send_body(s, T_HASH, &b);
      compare(s, c->frame);
      if (s->state != S_PLAY) return;
    }
  }
  redo = s->finishing && s->wrong <= s->result.final_frame; /* the match may not end there */
  if (redo) s->finishing = 0;
  if (s->finishing && !s->sent_result && s->fin > s->result.final_frame) {
    omc_result* r = &s->result;
    body b = {0};
    r->input_hash = omc_record_input_hash(s->rec, r->final_frame);
    field_u(&b, 1, r->final_frame, 4), field_u(&b, 2, r->final_l1, 8);
    field_u(&b, 3, r->input_hash, 8);
    for (i = 0; i < r->n_ports; i++) {
      uint8_t v[7];
      v[0] = r->ports[i].port, v[1] = r->ports[i].placement, v[2] = r->ports[i].stocks;
      put32(v + 3, r->ports[i].damage_bits), field(&b, 6, v, 7);
    }
    if (s->part.n) {
      omc_sha256_ctx so_far = s->inputs;
      uint8_t v[MAX_SIGNED], sig[64];
      omc_sha256_final(&so_far, s->end_inputs);
      if (!sign(s, "omc result1", v, put_result(v, r, s->end_inputs), sig)) field(&b, 16, sig, 64);
    }
    send_body(s, T_RESULT, &b);
    s->sent_result = 1, s->result_end = s->ctl_out;
  }
  try_result(s);
  if (s->state != S_PLAY) return;

  if (s->wrong < s->cur) {
    /* Only the deciding frame or an earlier one can still be wrong. Let the corrected
     * pass decide again; keep this batch's forward advance subject to the old limit. */
    s->record_set = 0;
    push(s, OMC0_LOAD, NULL)->frame = s->wrong;
    for (f = s->wrong; f < s->cur; f++) {
      omc0_event* e;
      if (f > s->wrong) push(s, OMC0_SAVE, NULL)->frame = f;
      inputs_for(s, f, at(s->used, s->row_all, f));
      e = push(s, OMC0_ADVANCE, NULL);
      e->frame = f, e->inputs = at(s->used, s->row_all, f), e->rolling_back = 1;
    }
    s->st.rollbacks++;
    if (s->cur - s->wrong > s->st.longest_rollback) s->st.longest_rollback = s->cur - s->wrong;
    for (i = 0; i < CHECKS; i++)
      if (s->mine[i].set && !s->mine[i].final && s->mine[i].frame >= s->wrong) s->mine[i].set = 0;
  }
  s->wrong = UINT32_MAX;

  s->stuck = s->finishing;
  if (s->fed != s->ports[0]) { /* the game isn't asking for a frame yet */
    send_inputs(s);
    return;
  }
  if (s->r_at) {
    float there = (float)s->r_frame +
                  (float)(s->now - s->r_at + s->rtt / 2) / (float)s->c.frame_us;
    s->adv += ((float)s->cur - there - s->adv) / 30;
  }
  can = !s->finishing && !redo && s->cur < s->next[1] + window && s->next[0] - s->acked < RING / 2;
  s->stuck |= !can && !redo;
  /* A whole-frame wait is the last resort: the host trims its frame rate continuously from
   * omc0_stats.frames_ahead (half of adv - p_adv), so wait only when this side leads by over two frames. */
  if (can && !timesync2(s) && ++s->since_wait >= 30 && s->adv - s->p_adv > 4) s->since_wait = 0, can = 0;
  /* v2's backstop (TS2_BACKSTOP): only for a peer that can't keep up. */
  if (can && timesync2(s)) {
    int32_t ahead = ts_ahead(s);
    s->ts_over = ahead > TS2_BACKSTOP ? s->ts_over + 1 : 0;
    if (s->ts_over >= TS2_PERSIST) s->ts_armed = 1;
    else if (ahead <= TS2_SETTLED) s->ts_armed = 0;
    if (++s->since_wait >= 30 && s->ts_armed && ahead > TS2_BACKSTOP) s->since_wait = 0, can = 0, s->ts_waits++;
  }
  if ((can || !window) && !s->finishing)
    for (; s->next[0] <= s->cur + s->c.delay; s->next[0]++) {
      uint8_t* to = at(s->rows[0], s->row[0], s->next[0]);
      for (i = 0; i < OMC_MAX_PORTS; i++)
        if (s->ports[0] >> i & 1) memcpy(to, s->pend + i * w, (size_t)w), to += w;
    }
  if (can) {
    omc0_event* e;
    push(s, OMC0_SAVE, NULL)->frame = s->cur;
    inputs_for(s, s->cur, at(s->used, s->row_all, s->cur));
    if (s->cur >= s->next[1] && s->sug_rows) {
      uint32_t slot = s->cur & (RING - 1);
      uint8_t* pred = s->sug_pred + (size_t)slot * (size_t)s->row[1];
      if (predict_theirs(s, s->cur, pred, s->sug_alt + (size_t)slot * (size_t)s->row[1]))
        s->sug_used_at[slot] = s->cur + 1, s->sug.used++;
    }
    e = push(s, OMC0_ADVANCE, NULL);
    e->frame = s->cur, e->inputs = at(s->used, s->row_all, s->cur);
    if (s->c.timesync2) /* this side's lead over their newest whole input, as GGPO's frame advantage */
      s->ts_hist[s->ts_n++ % OMC0_TS2_SAMPLES] =
          (int16_t)((int32_t)(s->cur - s->next[1]) + 1 + (int32_t)s->c.delay);
    s->started_at[s->cur % RING] = s->now;
    if (s->came_at[s->cur % RING] && s->next[1] > s->cur)
      omc0_slack_add(&s->slack, (int64_t)s->now - (int64_t)s->came_at[s->cur % RING]);
    s->came_at[s->cur % RING] = 0;
    s->cur++, s->fed = 0;
  } else if (!s->finishing) {
    s->st.waits++;
  }
  send_inputs(s);
}

const omc0_event* omc0_update(omc0_session* s, uint64_t now, int* n) {
  uint64_t step, most;
  int i;
  for (i = 0; i < s->delivered; i++) free(s->own[i]);
  memmove(s->ev, s->ev + s->delivered, (size_t)(s->n_ev - s->delivered) * sizeof *s->ev);
  memmove(s->own, s->own + s->delivered, (size_t)(s->n_ev - s->delivered) * sizeof *s->own);
  s->n_ev -= s->delivered;
  if (now > s->now) s->now = now;
  step = s->now - s->updated < 100000 ? s->now - s->updated : 100000; /* our own pauses don't count */
  s->updated = s->now;
  if (s->state != S_CLOSED) {
    if (!s->ctl_out && !s->left_us) {
      body b = {0};
      s->born = s->now;
      field_u(&b, 1, s->ident[0] != NULL, 1), field(&b, 2, s->profile, strlen(s->profile));
      for (i = 0; i < s->n_modes; i++) {
        uint8_t v[32 + 64];
        size_t len = strlen(s->modes[i].name);
        memcpy(v, s->modes[i].fp, 32), memcpy(v + 32, s->modes[i].name, len);
        field(&b, 3, v, 32 + len);
      }
      field(&b, 4, s->build, strlen(s->build)), field(&b, 5, s->name, strlen(s->name));
      field(&b, 6, s->token, s->c.token_len);
      field_u(&b, 7, s->c.delay, 1), field_u(&b, 8, s->c.max_prediction, 1);
      for (i = 0; i < s->n_modes && !s->sent_group; i++) s->sent_group = in_group(s, s->modes[i].fp);
      if (s->sent_group) field(&b, 9, s->group, 32); /* 0.4: our group holds one of our fingerprints */
      /* Keep field 10 exactly as 0.9.66 sent it for kits that read it as their engine release. */
      if (s->c.suggest) field_u(&b, 10, FEAT_SUGGEST, 4);
      if (s->ident[0]) field(&b, 16, s->ident[0], s->ident_len[0]);
      /* Feature-aware kits read only field 19, even when we offer suggestions alone. */
      if (my_features(s)) field_u(&b, OMC0_HELLO_FEATURES, my_features(s), 4);
      if (s->c.test_end_frame) field_u(&b, OMC0_HELLO_TEST_END, s->c.test_end_frame, 4);
      send_body(s, T_HELLO, &b);
    }
    if (s->state == S_PLAY) play(s);
    send_control(s);
    if (s->state != S_HELLO && s->state != S_LOBBY) s->sel_has = 0; /* a match is on: picks are made */
    if (s->state == S_LOBBY && s->sel_has &&
        s->now - s->sel_sent >= (s->sel_new ? SELECT_US : SYNC_US))
      send_select(s);
    if (s->heard && (s->ack_due || s->now - s->last_sync >= SYNC_US)) send_sync(s);
    if (s->left_us && (s->state != S_PLAY || s->now >= s->left_us)) {
      s->state = S_CLOSED;
      push_text(s, OMC0_LEFT, s->left);
    } else if (s->heard && s->now - s->last_rx >= GONE_US) {
      s->state = S_CLOSED;
      push_text(s, OMC0_LEFT, "timeout");
    } else if ((most = patience(s)) && (s->stalled += step) >= most) {
      const char* why = !s->heard ? "unreachable" : s->state == S_LOBBY ? "lobby"
                        : s->state == S_READY && !s->accepted ? "picks"
                        : s->state == S_SETUP || s->state == S_READY ? "load" : "timeout";
      omc0_leave(s, why);
      push_text(s, OMC0_LEFT, strcmp(why, "picks") ? why : "start"); /* they read "picks": stopped waiting for them */
    } else if (s->heard && !s->slow && s->now - s->last_rx >= SLOW_US) {
      s->slow = 1;
      push(s, OMC0_SLOW, NULL);
    }
  }
  s->delivered = s->n_ev;
  *n = s->n_ev;
  return s->ev;
}

/* ---- calls ---- */

static int ascii(const char* t) {
  while (*t >= 32 && *t < 127) t++;
  return !*t;
}

/* Our identity, as HELLO carries it. */
static int show(omc0_session* s, const omc_identity* me) {
  omc_identity back;
  body b = {0};
  int i, k;
  field(&b, 1, me->session.id, 32), field(&b, 2, me->nonce, 16);
  for (i = 0; i < me->n_seats && i < OMC_MAX_PORTS; i++) {
    const omc_seat* t = &me->seats[i];
    uint8_t* v;
    size_t n = 104;
    for (k = 0; k < t->n_vouchers && k < OMC_MAX_VOUCHERS; k++) {
      n += 2 + t->voucher_len[k];
      if (t->voucher_len[k] > 4096) n = MAX_IDENTITY * 2;
    }
    v = n > MAX_IDENTITY ? NULL : (uint8_t*)malloc(n);
    if (!v) {
      free(b.p);
      return 1;
    }
    memcpy(v, t->player, 32), put64(v + 32, t->not_after), memcpy(v + 40, t->delegation, 64);
    for (k = 0, n = 104; k < t->n_vouchers && k < OMC_MAX_VOUCHERS; k++) {
      put16(v + n, (uint32_t)t->voucher_len[k]), memcpy(v + n + 2, t->voucher[k], t->voucher_len[k]);
      n += 2 + t->voucher_len[k];
    }
    field(&b, 3, v, n), free(v);
  }
  if (me->ticket && me->ticket_len <= MAX_IDENTITY) field(&b, 7, me->ticket, me->ticket_len);
  s->me = me->session, s->ident[0] = b.p, s->ident_len[0] = b.n;
  return b.bad || b.n > MAX_IDENTITY || omc_identity_read(&back, b.p, b.n);
}

omc0_session* omc0_session_new(const omc0_config* c) {
  omc0_session* s;
  const char* env;
  if (!c || !c->send || !c->secret || c->secret_len < 10 || !c->profile || !c->build ||
      strlen(c->profile) >= sizeof s->profile || !c->input_bytes || c->input_bytes > MAX_ROW ||
      !c->hash_every || !c->frame_us || c->delay > MAX_DELAY ||
      c->max_prediction > MAX_PREDICTION || c->token_len > 65536 || (c->token_len && !c->token))
    return NULL;
  s = (omc0_session*)calloc(1, sizeof *s);
  if (!s) return NULL;
  s->c = *c;
  if (s->c.meet_us && s->c.meet_us < OMC_MEET_US) s->c.meet_us = OMC_MEET_US; /* a game's shorter timer: ours */
  s->out_end = &s->out;
  s->token = (uint8_t*)copy(c->token, c->token_len);
  /* Kept for good: events hold pointers into it. */
  s->used = (uint8_t*)calloc(RING, (size_t)OMC_MAX_PORTS * c->input_bytes);
  if (!s->token || !s->used) {
    free(s->token), free(s->used), free(s);
    return NULL;
  }
  if (c->me && (!ascii(c->profile) || show(s, c->me))) {
    omc0_session_free(s);
    return NULL;
  }
  memcpy(s->profile, c->profile, strlen(c->profile));
  words(s->build, sizeof s->build, (const uint8_t*)c->build, (uint32_t)strlen(c->build));
  if (c->name) words(s->name, sizeof s->name, (const uint8_t*)c->name, (uint32_t)strlen(c->name));
  if (blank(s->name) && (env = getenv("OMC_PLAYER_NAME"))) /* the launcher's name for the player */
    words(s->name, sizeof s->name, (const uint8_t*)env, (uint32_t)strlen(env));
  if (blank(s->name)) strcpy(s->name, "Player"); /* HELLO's name is never empty or blank */
  s->n_equiv = omc_equiv_read(c->equiv ? c->equiv : getenv("OMC_EQUIV"), s->equiv, s->group);
  omc_hmac_sha256(c->secret, c->secret_len, "omc id", 6, s->key);
  memcpy(s->id, s->key, 8);
  omc_hmac_sha256(c->secret, c->secret_len, "omc key", 7, s->key);
  s->c.secret = s->c.token = NULL, s->c.profile = s->c.build = s->c.name = s->c.equiv = NULL;
  return s;
}

void omc0_session_free(omc0_session* s) {
  part* p;
  int i;
  if (!s) return;
  while ((p = s->out)) s->out = p->next, free(p);
  for (i = 0; i < s->n_ev; i++) free(s->own[i]);
  free(s->rows[0]), free(s->rows[1]), free(s->used), free(s->scratch);
  free(s->sug_rows), free(s->sug_pred), free(s->sug_alt);
  free(s->token), free(s->p_token), free(s->in);
  free(s->ident[0]), free(s->ident[1]), free(s->part.p), free(s->receipt.p);
  crypto_wipe(&s->me, sizeof s->me);
  omc_record_free(s->rec);
  free(s);
}

/* A launcher (omc-client) that queued this mode says with which fingerprint: OMC_MODE, OMC_FINGERPRINT (hex). If
 * the build's own differs, the match was found in another pool and its receipt won't be the ticket's: say so once,
 * on stderr, in the line the launcher reads to queue right the next time. The match still plays. */
static void queued_pool(const char* name, const uint8_t* fp) {
  const char *mode = getenv("OMC_MODE"), *want = getenv("OMC_FINGERPRINT");
  char have[65];
  int i;
  /* OMC_MODE may be a list ("1v1-friends,1v1"): the queue is its first mode */
  if (!mode || !want || strcspn(mode, ",") != strlen(name) || strncmp(mode, name, strlen(name))) return;
  for (i = 0; i < 32; i++) sprintf(have + 2 * i, "%02x", fp[i]);
  if (!strcmp(want, have)) return; /* omc-client writes lower case */
  fprintf(stderr, "omc: mode %s plays fingerprint %s here; the launcher queued %.64s\n", name, have, want);
  fflush(stderr);
}

int omc0_offer_mode(omc0_session* s, const char* name, const uint8_t* fp) {
  mode* m = &s->modes[s->n_modes];
  if (s->n_modes == 16 || s->ctl_out || !*name || strlen(name) >= sizeof m->name ||
      (s->ident[0] && !ascii(name)))
    return 1;
  memcpy(m->name, name, strlen(name) + 1), memcpy(m->fp, fp, 32);
  s->n_modes++;
  queued_pool(name, fp);
  return 0;
}

int omc0_offer_stage_hazards(omc0_session* s) {
  if (!s || s->state != S_HELLO || s->ctl_out) return 1;
  s->offer_stage_hazards = 1;
  return 0;
}

int omc0_stage_hazards(const omc0_session* s) {
  return s && s->has_peer && (agreed(s) & FEAT_STAGE_HAZARDS);
}

int omc0_offer_pad_layouts(omc0_session* s) {
  if (!s || s->state != S_HELLO || s->ctl_out) return 1;
  s->offer_pad_layouts = 1;
  return 0;
}

int omc0_pad_layouts(const omc0_session* s) {
  return s && s->has_peer && (agreed(s) & OMC0_FEAT_PAD_LAYOUTS);
}

int omc0_offer_start_memory(omc0_session* s) {
  if (!s || s->state != S_HELLO || s->ctl_out) return 1;
  s->offer_start_memory = 1;
  return 0;
}

int omc0_start_memory(const omc0_session* s) {
  return s && s->has_peer && (agreed(s) & OMC_FEAT_START_MEMORY) != 0;
}

int omc0_peer(const omc0_session* s, omc0_peer_info* p) {
  if (!s->has_peer) return 1;
  p->build = s->p_build, p->name = s->p_name, p->mode = s->modes[s->peer_mode].name;
  p->token = s->p_token, p->token_len = s->p_token_len;
  p->delay = s->p_delay, p->max_prediction = s->window;
  p->test_end_frame = s->p_test_end_frame;
  p->no_pause = (agreed(s) & FEAT_NO_PAUSE) != 0;
  p->identity = s->ident[1], p->identity_len = s->ident_len[1];
  return 0;
}

int omc0_select(omc0_session* s, const void* picks, size_t len) {
  if ((s->state != S_HELLO && s->state != S_LOBBY) || len > MAX_PICKS || (len && !picks)) return 1;
  if (s->sel_has && len == s->sel_len && !memcmp(s->sel, picks, len)) return 0;
  if (len) memcpy(s->sel, picks, len);
  s->sel_len = len, s->sel_has = 1, s->sel_new = 1, s->sel_num++;
  if (s->state == S_LOBBY) s->stalled = 0; /* still choosing: the lobby limit starts again */
  return 0;
}

int omc0_propose(omc0_session* s, const void* picks, size_t len) {
  body b = {0};
  if (s->state != S_LOBBY) return 1;
  field(&b, 5, picks, len);
  if (send_body(s, T_PROPOSAL, &b)) return 1;
  s->proposed = 1, s->stalled = 0;
  return 0;
}

int omc0_setup(omc0_session* s, const void* record, size_t len, uint8_t h, uint8_t g) {
  body b = {0};
  char* own;
  if (!s->c.host || s->state != S_LOBBY || !h || !g || (h & g) || len > MAX_MESSAGE / 2 ||
      bits(h) * s->c.input_bytes > MAX_ROW || bits(g) * s->c.input_bytes > MAX_ROW ||
      unfair(s, record, len, h | g, 0))
    return 1;
  own = copy(record, len); /* it may be the last match's, which goes now */
  if (!own || new_match(s, h, g, (uint8_t*)own, len)) {
    free(own);
    return 1;
  }
  s->match++;
  field_u(&b, 1, h, 1), field_u(&b, 2, g, 1), field_u(&b, 3, s->match, 1);
  field(&b, 5, own, len);
  s->start_time = s->ident[0] && s->c.unix_time ? s->c.unix_time + (s->now - s->born) / 1000000 : 0;
  if (s->start_time) field_u(&b, 16, s->start_time, 8);
  if (send_body(s, T_SETUP, &b)) {
    free(own);
    return 1;
  }
  s->state = S_SETUP;
  push_setup(s, own, len);
  return 0;
}

int omc0_barrier(omc0_session* s, const void* record, size_t len) {
  body b = {0};
  if (!s->c.host || s->state != S_SETUP || s->barrier ||
      unfair(s, record, len, s->ports[0] | s->ports[1], 1))
    return 1;
  field(&b, 5, record, len); /* copies it first: it may be our own record's */
  if (b.bad || omc_record_set_setup(s->rec, b.p + 5, len)) {
    free(b.p);
    return 1;
  }
  s->barrier = 1;
  return send_body(s, T_BARRIER, &b);
}

int omc0_accept(omc0_session* s) {
  body b = {0};
  if (s->c.host || (s->state != S_SETUP && s->state != S_READY)) return 1;
  if (s->accepted) return 0; /* READY said so already */
  s->accepted = 1;
  field_u(&b, 3, s->match, 1);
  return send_body(s, T_ACCEPT, &b);
}

int omc0_ready(omc0_session* s, uint64_t l1) {
  body b = {0};
  if (s->state != S_SETUP || !s->barrier) return 1;
  s->l1 = l1, s->ready = 1, s->accepted |= !s->c.host, s->state = S_READY;
  omc_record_set_start_l1(s->rec, l1);
  match_part(s);
  field_u(&b, 1, l1, 8);
  if (send_body(s, T_READY, &b)) return 1;
  try_start(s);
  return 0;
}

int omc0_add_input(omc0_session* s, int port, const void* input) {
  if (port < 0 || port >= OMC_MAX_PORTS || !(s->ports[0] >> port & 1)) return 1;
  memcpy(s->pend + port * s->c.input_bytes, input, s->c.input_bytes);
  if (s->c.clean) s->c.clean(s->pend + port * s->c.input_bytes);
  s->fed |= (uint8_t)(1 << port);
  return 0;
}

void omc0_cancel_input(omc0_session* s) { s->fed = 0; }

int omc0_set_delay(omc0_session* s, uint8_t frames) {
  if (frames > MAX_DELAY) return 1;
  s->c.delay = frames;
  return 0;
}

void omc0_refresh(omc0_session* s, uint32_t frame) {
  uint32_t f;
  if (s->state != S_PLAY || frame < s->fin || frame >= s->cur) return;
  for (f = frame; f < s->cur; f++) inputs_for(s, f, at(s->used, s->row_all, f));
  if (s->wrong >= frame) s->wrong = UINT32_MAX;
}

int omc0_record_game_set(omc0_session* s, uint32_t frame) {
  if (s->state != S_PLAY || s->record_set || frame < s->fin || frame >= s->cur) return 0;
  s->record_set = 1;
  if (frame + 1 == s->cur) return 0;
  /* A correction first revealed the set inside a batch. Reissue its unplayed suffix
   * in lockstep. Keep all local rows already sent and any pending earlier correction. */
  s->cur = frame + 1;
  if (s->wrong >= s->cur) s->wrong = UINT32_MAX;
  return 1;
}

int omc0_add_hash(omc0_session* s, uint32_t frame, uint64_t l1) {
  check* c = &s->mine[frame / s->c.hash_every % CHECKS];
  if (s->state != S_PLAY || frame % s->c.hash_every || frame < s->fin || frame >= s->cur) return 1;
  c->frame = frame, c->l1 = l1, c->set = 1, c->final = 0;
  return 0;
}

int omc0_finish(omc0_session* s, const omc_result* r) {
  if (s->state != S_PLAY || s->sent_result || r->final_frame < s->fin || r->final_frame >= s->cur ||
      r->n_ports > OMC_MAX_PORTS)
    return 1;
  s->result = *r, s->finishing = 1;
  return 0;
}

void omc0_leave(omc0_session* s, const char* why) {
  size_t n = strlen(why);
  int i;
  if (s->state == S_CLOSED) return;
  send_all(s);
  for (i = 0; i < 3; i++) packet(s, T_LEAVE, 0, (const uint8_t*)why, n < 31 ? n : 31);
  s->state = S_CLOSED;
}

const char* omc0_left_text(const char* why) {
  static const char* const line[][2] = {
      {"timeout", "The connection to the other player was lost"},
      {"unreachable", "Couldn't reach the other player. Try again"},
      {"error", "The match ended because of an error"},
      {"load", "The other player's game didn't finish loading"},
      {"load-here", "Your game didn't finish loading in time"},
      {"lobby", "The match setup never came. Try again"},
      {"picks", "The other player stopped waiting for your pick"},
      {"start", "The other player didn't get to the start in time"},
  };
  size_t i;
  for (i = 0; why && i < sizeof line / sizeof line[0]; i++)
    if (!strcmp(why, line[i][0])) return line[i][1];
  return "The other player left";
}

int omc0_didnt_start(const omc0_session* s, const char* why) {
  const char* path = getenv("OMC_DIDNT_START");
  char tmp[1024];
  FILE* f;
  int ok;
  if (s && s->st.checks_equal) return -1;
  if (!path || !*path || strlen(path) + 5 > sizeof tmp) return -2;
  snprintf(tmp, sizeof tmp, "%s.tmp", path);
  if (!(f = fopen(tmp, "wb"))) return -2;
  ok = fprintf(f, "%.200s\n", why && *why ? why : "didnt-start") > 0;
  ok = !fclose(f) && ok;
  remove(path); /* Windows' rename won't replace */
  if (!ok || rename(tmp, path)) return remove(tmp), -2;
  return 0;
}

void omc0_get_slack(const omc0_session* s, omc0_slack* o) { *o = s->slack; }

static int32_t ts_ahead(const omc0_session* s) {
  if (!s->ts_peer_has || s->ts_n < OMC0_TS2_SAMPLES) return 0;
  return (int32_t)(((int64_t)ts_mean(s) - (int64_t)s->ts_peer) / 2);
}

void omc0_get_timesync2(const omc0_session* s, omc0_timesync2* o) {
  memset(o, 0, sizeof *o);
  o->negotiated = timesync2(s);
  o->samples = (int)(s->ts_n < OMC0_TS2_SAMPLES ? s->ts_n : OMC0_TS2_SAMPLES);
  o->has_peer = s->ts_peer_has;
  o->local = (float)ts_mean(s) / 1000;
  o->peer = (float)s->ts_peer / 1000;
  o->backstop_waits = s->ts_waits;
}

omc0_input_window omc0_get_input_window(const omc0_session* s) {
  omc0_input_window w = {s->cur, s->next[0], s->next[1], s->acked, prediction_window(s)};
  return w;
}

const char* omc0_leave_reason(const omc0_session* s) { return s->left_us ? s->left : NULL; }

void omc0_get_stats(const omc0_session* s, omc0_stats* o) {
  uint32_t i, j, n = s->rtt_n < OMC_RTT_KEPT ? s->rtt_n : OMC_RTT_KEPT, sorted[OMC_RTT_KEPT];
  *o = s->st;
  o->rtt_us = s->rtt, o->frames_ahead = (s->adv - s->p_adv) / 2;
  o->rtt_count = n, o->rtt_median_us = 0;
  for (i = 0; i < n; i++) o->rtt_recent_us[i] = s->rtt_kept[(s->rtt_n - n + i) % OMC_RTT_KEPT];
  for (i = 0; i < n; i++) { /* insertion sort: at most 8 */
    uint32_t v = o->rtt_recent_us[i];
    for (j = i; j && sorted[j - 1] > v; j--) sorted[j] = sorted[j - 1];
    sorted[j] = v;
  }
  if (n) o->rtt_median_us = sorted[(n - 1) / 2];
  o->frame = s->cur, o->confirmed = s->next[1];
  o->wrong_frames = s->state == S_PLAY && s->wrong < s->cur ? s->cur - s->wrong : 0;
}

omc_record* omc0_session_record(omc0_session* s) { return s->rec; }

/* Each player's delegation (field 3) or vouchers (field 16). id: 0 ours, 1 theirs. */
static void seat_fields(omc0_session* s, body* out, const omc_identity* id, int key) {
  static const uint8_t nobody[32] = {0};
  int i, k, seat[2] = {0, 0};
  for (i = 0; i < OMC_MAX_PORTS; i++) {
    int side = s->ports[0] >> i & 1 ? 0 : s->ports[1] >> i & 1 ? 1 : -1;
    const omc_seat* t;
    uint8_t d[73];
    if (side < 0 || seat[side] >= id[side].n_seats) continue;
    t = &id[side].seats[seat[side]++];
    if (!memcmp(t->player, nobody, 32)) continue;
    d[0] = (uint8_t)i, put64(d + 1, t->not_after), memcpy(d + 9, t->delegation, 64);
    if (key == 3) field(out, 3, d, sizeof d);
    for (k = 0; key == 16 && k < t->n_vouchers; k++) {
      uint8_t v[1 + 4096];
      if (t->voucher_len[k] > 4096) continue;
      v[0] = (uint8_t)i, memcpy(v + 1, t->voucher[k], t->voucher_len[k]);
      field(out, 16, v, 1 + t->voucher_len[k]);
    }
  }
}

/* Same match part and seat order as the receipt. The two HELLOs must carry the same
 * ticket. Only its digest is in the part; no ticket, result or voucher goes to viewers. */
omc_live* omc0_live_open(omc0_session* s, const omc_live_policy* policy, uint8_t watch_ports,
                         int (*safe)(const uint8_t*, size_t)) {
  body proof = {0};
  omc_identity id[2];
  omc_live* live = NULL;
  if (!s || !s->part.n || !s->has_ticket ||
      omc_identity_read(&id[0], s->ident[0], s->ident_len[0]) ||
      omc_identity_read(&id[1], s->ident[1], s->ident_len[1]))
    return NULL;
  field(&proof, 1, s->part.p, s->part.n);
  seat_fields(s, &proof, id, 3);
  if (!proof.bad)
    live = omc_live_open_proof(proof.p, proof.n, &s->me, s->rec, policy, watch_ports, safe);
  free(proof.p);
  return live;
}

const void* omc0_session_receipt(omc0_session* s, size_t* len) {
  omc_identity id[2];
  omc_receipt whole;
  body* b = &s->receipt;
  uint8_t end[MAX_SIGNED], v[2][STATE + 64], sig[64];
  int me = s->c.host ? 0 : 1, ours = 0, theirs = 0; /* me: 0 host, 1 guest */
  *len = 0, b->n = 0, b->bad = 0;
  if (!s->part.n || omc_identity_read(&id[0], s->ident[0], s->ident_len[0]) ||
      omc_identity_read(&id[1], s->ident[1], s->ident_len[1]))
    return NULL;
  field(b, 1, s->part.p, s->part.n);
  if (s->sent_result && !s->is_void) {
    size_t n = put_result(end, &s->result, s->end_inputs);
    ours = !sign(s, "omc result1", end, n, sig);
    theirs = s->has_p_sig && same_result(s) && !verify(s, "omc result1", end, n, s->p_sig);
    field(b, 2, end, n);
  }
  seat_fields(s, b, id, 3);
  if (s->has_ticket) field(b, 4, id[0].ticket, id[0].ticket_len);
  if (ours && (theirs || !me)) field(b, 5, me ? s->p_sig : sig, 64);
  if (ours && (theirs || me)) field(b, 6, me ? sig : s->p_sig, 64);
  if (!theirs && s->held.has_sig) { /* what they did sign, and without a result what we did */
    put_state(v[me], s->held.frame, s->held_mine.l1, s->held_mine.inputs);
    put_state(v[!me], s->held.frame, s->held.l1, s->held_mine.inputs);
    sign(s, "omc hash1", v[me], STATE, v[me] + STATE), memcpy(v[!me] + STATE, s->held.sig, 64);
    if (!ours || me) field(b, 7, v[0], sizeof v[0]);
    if (!ours || !me) field(b, 8, v[1], sizeof v[1]);
  }
  seat_fields(s, b, id, 16);
  if (b->bad || omc_receipt_read(&whole, b->p, b->n)) return NULL;
  *len = b->n;
  return b->p;
}

/* For the kit and the tests, so not in session.h: sends a message a proper host wouldn't. */
int omc0_session_rogue_setup(omc0_session*);
int omc0_session_rogue_setup(omc0_session* s) {
  body b = {0};
  size_t len;
  const uint8_t* rec = omc_record_setup(s->rec, &len);
  field_u(&b, 1, s->ports[0], 1), field_u(&b, 2, s->ports[1], 1), field_u(&b, 3, s->match + 1u, 1);
  field(&b, 5, rec, len);
  return send_body(s, T_SETUP, &b);
}
