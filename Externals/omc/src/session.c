/* The match session. Packet layout: docs/WIRE.md. SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "omc/session.h"
#include "omc/timing.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bytes.h"
#include "crypto.h"
#include "fields.h"
#include "evidence.h"
#include "launch.h"
#include "session_internal.h"
#include "live_internal.h"
#include "omc/hash.h"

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
#define COST_SAMPLES 32
#define COST_WINDOW_US 2000000u
#define DELAY_RECOVERY_US 3000000u
#define PACE_WINDOW 10u /* new frames, never polls or replays */
#define PACE_STEP_US 2000
#define PACE_INTERVAL_US 200000u /* at most five steps in any second */
#define PACE_FLIPS (60000000u / (2 * PACE_INTERVAL_US))
#define SLOW_US 2000000u
#define GONE_US 7000000u
#define START_US 20000000u /* from their first packet to their HELLO */
#define LOAD_US 120000000u
#define PICK_US 90000000u /* host at the start, the guest still picking: SELECT.md "The start wait" */
#define SECOND_PICK_US 60000000u /* first final pick to the other, independent of cursor changes */
#define LOBBY_US 180000000u /* both picks to SETUP */
enum { OUR_PICK = 1, THEIR_PICK = 2, BOTH_PICKS = 3 };
#define FRAME_PAYS 100000u /* each new frame of theirs takes this off the wait: 10 a second is enough */
#define SYNC_US 166000u
#define PLAY_IDLE_US 50000u /* when only the network thread is polling */
#define SELECT_US 50000u /* at most one SELECT this often, unless repeating */
#define MAX_PICKS 256
#define LEAVE_US 500000u
#define MAX_IDENTITY 16384
#define STATE 44 /* frame, L1, inputs */

enum { T_HELLO = 1, T_PROPOSAL, T_SETUP, T_READY, T_GO, T_HASH, T_DESYNC, T_RESULT,
       T_BARRIER, T_ACCEPT, T_INPUT = 32, T_SYNC, T_LEAVE, T_SELECT, T_SUGGEST };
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

typedef struct {
  uint32_t end; /* original next frame while cur walks through a split rollback */
  uint32_t normal, costs[COST_SAMPLES], first, samples;
  uint64_t sampled_at[COST_SAMPLES], under_since;
  uint32_t timed, reruns, limit; /* next completion, replays left in this plan, allowance */
  uint64_t stamp, spent;
  int raised;
  int split; /* the plan continues a rollback begun in an earlier update */
  int redo; /* a predicted match end is being rechecked across updates */
} resim;

typedef struct {
  int ready, direction, last;
  float sample;
  unsigned advances;
  uint64_t last_step, peer_at;
  uint64_t flips[PACE_FLIPS]; /* reversals are at least two intervals apart */
} pacing;

/* The first of arrival or first simulation stores its timestamp. The
 * second records one sample. The stream tail and original head tell us
 * which came first, even at time zero and during a split replay. */
typedef struct {
  omc_slack hist;
  uint64_t stamp[RING];
} arrivals;

static void slack_sample(arrivals* a, uint64_t start, uint64_t arrival) {
  uint64_t dt = start >= arrival ? start - arrival : arrival - start;
  int64_t delta = dt > INT64_MAX ? INT64_MAX : (int64_t)dt;
  omc_slack_add(&a->hist, start >= arrival ? delta : -delta);
}

static void arrived(arrivals* a, uint32_t frame, uint32_t head, uint64_t now) {
  if (frame < head) slack_sample(a, a->stamp[frame % RING], now);
  else a->stamp[frame % RING] = now;
}

static void started(arrivals* a, uint32_t frame, uint32_t next, uint64_t now) {
  if (frame < next) slack_sample(a, now, a->stamp[frame % RING]);
  else a->stamp[frame % RING] = now;
}

typedef struct {
  omc_suggest_ctx ctx;
  omc_suggest_stats stats;
  uint32_t received, judged, helped, hurt;
  uint64_t off_until;
  uint32_t frame[RING];
  uint8_t local[MAX_ROW]; /* last real or suggested pad, compact local port order */
  uint8_t mask[RING], used[RING], rows[];
} suggestions;

struct omc_session {
  omc_config c;
  char profile[64], build[128], name[128];
  char engine_release[OMC_ENGINE_RELEASE_MAX + 1];
  char input_schema[OMC_INPUT_SCHEMA_MAX + 1];
  uint8_t* token;
  uint8_t id[8], key[32];
  mode modes[16];
  int n_modes;

  int state;
  uint64_t now;
  omc_event ev[MAX_EVENTS];
  void* own[MAX_EVENTS]; /* freed once the event has been handed out */
  int n_ev, delivered;

  /* packets */
  uint32_t tx_seq, rx_top;
  uint64_t rx_mask, last_rx, last_tx, last_sync;
  int has_rx_top, heard, slow, load_noted, ack_due;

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

  /* time */
  arrivals arrival;
  uint32_t rtt, echo, r_frame;
  uint64_t echo_at, r_at, guest_go_us;
  int has_echo, has_rtt;
  uint32_t rtt_kept[OMC_RTT_KEPT], rtt_n; /* raw round trips, a ring; rtt_n counts them all */
  float adv, p_adv;
  uint32_t since_wait;
  pacing pace;

  /* the match */
  uint8_t match, ports[2]; /* 0 here, 1 there */
  int n_ports, row[2], row_all;
  uint8_t *rows[2], *used, *scratch; /* inputs by frame, per side and together */
  uint8_t pend[OMC_MAX_PORTS * 1024];
  uint8_t fed; /* ports with an input since the last frame ran */
  uint32_t cur, next[2], acked, fin, wrong, result_end;
  check mine[CHECKS], theirs[CHECKS];
  int ready, p_ready, started, finishing, sent_result, has_p_result;
  int accepted; /* guest: past picking for this match (omc_accept or omc_ready). Host: the guest said so */
  uint64_t l1, p_l1;
  omc_result result, p_result;
  char left[32]; /* they left, and why; reported once their last messages had time to arrive */
  uint64_t left_us;
  omc_record* rec;
  omc_stats st;
  omc_evidence* evidence;
  omc_writer* retired;
  resim work;
  int barrier; /* the complete setup has been sent, or has arrived */
  int stuck;   /* no new frame can run until they send something */
  uint64_t stalled; /* how long it has been like that */
  uint64_t updated;
  unsigned poll_sends, logged_gaps;

  /* signed results: only when both sides showed an identity */
  omc_key me;
  uint8_t* ident[2]; /* 0 ours, 1 theirs */
  size_t ident_len[2];
  uint64_t born, start_time;
  uint32_t n_matches; /* SETUPs that went out, or arrived: the receipt's count, the same on both sides */
  int opened;         /* the first update was: the wait for the other side runs from there */
  int fail_type, fail_sends; /* tests: messages of this type that can't be queued */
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
  int proposed; /* OUR_PICK | THEIR_PICK in this lobby */
  uint64_t first_pick;
  int offer_shared, shared;
  int offer_suggest, suggest_agreed, external_pacing;
  uint32_t test_offer, test_end; /* HELLO 20: local offer and agreed frame */
  uint32_t features, peer_features; /* field 19, separate from the legacy v4 opt-in */
  suggestions* suggest;

  /* an equivalence group (OMC_EQUIV, HELLO field 9): fingerprints proven to play each other */
  uint8_t equiv[OMC_EQUIV_MAX][32], group[32], p_group[32];
  int n_equiv, sent_group, p_has_group;
  int via_group;   /* the agreed mode met through the group, not by equal fingerprints */
  uint8_t p_fp[32]; /* their fingerprint for the agreed mode */
};

omc_end_state omc_session_end_state(const omc_session* s) {
  if (!s) return OMC_END_NONE;
  if (s->finishing || s->sent_result || s->has_p_result) return OMC_END_RESULT;
  return s->is_void ? OMC_END_VOID : OMC_END_NONE;
}

/* ---- local evidence ---- */
omc_evidence* omc_session_evidence(const omc_session* s) { return s->evidence; }

static void begin_log(omc_session* s) {
  if (!s->evidence->begun)
    omc_evidence_begin(s->evidence, s->build, s->engine_release, s->n_modes ? s->modes[0].fp : NULL);
}

void omc_session_search_log(omc_session* s, const char* lines) {
  begin_log(s);
  omc_evidence_line(s->evidence, lines);
}

static void test_summary(omc_session* s, const omc_stats* st) {
  char lines[1024];
  omc_suggest_stats hints;
  const omc_slack* slack = &s->arrival.hist;
  omc_get_suggest(s, &hints);
  snprintf(lines, sizeof lines,
           "omc: test end at frame %u (confirmed)\n"
           "omc: test end: result not reported (test)\n"
           "omc: checkpoints: %u compared, %u equal; end: Match over\n"
           "omc: %u rollbacks, %u frames at most; round trip %u us, %u waits, %u frames replayed\n"
           "omc: pacing: %u samples, %u deadband, %u corrections, %llu us held, %u flips, %u/min\n"
           "omc: suggest: negotiated %d, sent %u, received %u, used %u, helped %u, hurt %u, judge off %u\n"
           "omc: arrival slack: %u inputs, %.1f%% late; p10 %+.1f p50 %+.1f p90 %+.1f ms\n",
           s->test_end, s->evidence->compared, st->checks_equal, st->rollbacks, st->longest_rollback,
           st->rtt_us, st->waits, st->resim_frames, st->pacing_samples, st->pacing_deadband,
           st->pacing_corrections, (unsigned long long)st->pacing_held_us, st->pacing_flips,
           st->pacing_flips_per_minute, hints.negotiated, hints.sent, hints.received, hints.used,
           hints.helped, hints.hurt, hints.judge_off, slack->n, slack->n ? 100.0 * slack->late / slack->n : 0.0,
           omc_slack_pct(slack, 10) / 1000.0, omc_slack_pct(slack, 50) / 1000.0, omc_slack_pct(slack, 90) / 1000.0);
  fputs(lines, stderr);
  omc_evidence_line(s->evidence, lines);
}

void omc_session_save(omc_session* s) {
  omc_stats st = {sizeof st};
  if (s->evidence->done) return;
  begin_log(s);
  omc_get_stats(s, &st);
  if (s->evidence->test_end) test_summary(s, &st);
  omc_evidence_save(s->evidence, s, &st);
}

/* LEAVE text is arbitrary peer input. Only protocol reasons belong in the log. */
static const char* reason_code(const char* why) {
  static const char* const known[] = {"quit", "error", "timeout", "unreachable", "load", "load-here",
    "picks", "pick-timeout", "start", "lobby", "refused", "engine-release", "contract", "profile", "mode", "fingerprint"};
  size_t i;
  for (i = 0; i < sizeof known / sizeof known[0]; i++)
    if (!strcmp(known[i], why)) return known[i];
  if (!strcmp(why, OMC_INPUT_MISMATCH) || !strcmp(why, "input-schema")) return "input-schema";
  if (!strcmp(why, OMC_ENGINE_MISMATCH) || !strcmp(why, "queued engine release differs from this game"))
    return "engine-release";
  if (!strcmp(why, "queued gameplay fingerprint differs from this game")) return "fingerprint";
  return "other";
}

/* ---- events ---- */

static omc_event* push(omc_session* s, omc_event_type t, void* own) {
  omc_event* e;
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

static void push_setup(omc_session* s, char* own, size_t len) {
  omc_event* e = push(s, OMC_SETUP, own);
  e->data = (uint8_t*)own, e->len = len, e->ports = s->ports[0], e->their_ports = s->ports[1];
}

static void push_text(omc_session* s, omc_event_type t, const char* text) {
  char* own = copy(text, strlen(text));
  push(s, t, own)->text = own ? own : "";
  if (t == OMC_CONNECTED) s->evidence->hello = "accepted";
  if (t == OMC_REJECTED) s->evidence->hello = "rejected";
  if ((t == OMC_LEFT || t == OMC_REJECTED) && !s->evidence->reason)
    s->evidence->reason = reason_code(text);
}

/* ---- packets ---- */

static void packet(omc_session* s, int type, int flags, const uint8_t* body, size_t len) {
  uint8_t b[PACKET], mac[32];
  memcpy(b, "OMC0", 4);
  b[4] = s->ident[0] != NULL, b[5] = (uint8_t)type, b[6] = (uint8_t)(flags | (s->c.host ? 0 : F_GUEST));
  b[7] = s->match;
  memcpy(b + 8, s->id, 8);
  put32(b + 16, ++s->tx_seq), put32(b + 20, s->ctl_in);
  if (len) memcpy(b + HEAD, body, len);
  omc_hmac_sha256(s->key, 32, b, HEAD + len, mac);
  memcpy(b + HEAD + len, mac, MAC);
  s->last_tx = s->now;
  s->ack_due = 0;
  s->c.send(s->c.ctx, b, HEAD + len + MAC);
}

static void send_sync(omc_session* s) {
  uint8_t b[16];
  put32(b, (uint32_t)s->now), put32(b + 4, s->echo);
  put32(b + 8, s->has_echo ? (uint32_t)(s->now - s->echo_at) : 0xffffffffu);
  put32(b + 12, (uint32_t)(int32_t)(s->adv * 1000));
  s->last_sync = s->now;
  packet(s, T_SYNC, 0, b, 16);
}

static void send_control(omc_session* s) {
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

/* After GO the game can run a local countdown without asking for any plans.
 * Keep reliable traffic (especially a lost GO) and acknowledgments moving
 * during that gap. Never consume events, sample pads or run play() here.
 * Regular input packets already carry the ack and suppress this heartbeat. */
void omc_session_poll_play(omc_session* s, uint64_t now) {
  if (s->state != S_PLAY || s->left_us || now <= s->last_tx || now - s->last_tx < PLAY_IDLE_US) return;
  if (now > s->now) s->now = now;
  send_control(s);
  if (s->last_tx != s->now) send_sync(s);
  s->poll_sends++;
}

/* The app may close now: everything still owed, three times over. */
static void send_all(omc_session* s) {
  int i;
  for (i = 0; i < 3; i++) {
    part* p;
    for (p = s->out; p; p = p->next) p->sent = 0;
    send_control(s);
  }
}

static int failing(omc_session* s, int type) { return s->fail_sends && type == s->fail_type && s->fail_sends--; }

/* Queues the whole message or nothing, so whoever failed may say it again. */
static int control(omc_session* s, int type, const uint8_t* body, size_t len) {
  part *first = NULL, **end = &first, *p;
  size_t at = 0;
  do {
    size_t n = len - at < sizeof p->data ? len - at : sizeof p->data;
    p = at + n == len && failing(s, type) ? NULL : (part*)calloc(1, sizeof *p);
    if (!p) {
      while ((p = first)) first = p->next, free(p);
      return 1;
    }
    if (n) memcpy(p->data, body + at, n);
    at += n;
    p->type = (uint8_t)type, p->len = (uint16_t)n;
    p->flags = at == len ? F_LAST : 0;
    *end = p, end = &p->next;
  } while (at < len);
  for (p = first; p; p = p->next) p->seq = s->ctl_out++;
  *s->out_end = first, s->out_end = end;
  return 0;
}

static int send_body(omc_session* s, int type, body* b) {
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

static uint32_t head(const omc_session* s) {
  return s->work.end > s->cur ? s->work.end : s->cur;
}

static uint32_t effective_delay(const omc_session* s) {
  return s->c.delay + (s->work.raised && s->c.delay < MAX_DELAY);
}

#include "suggest.inc"

/* ---- signed results: docs/IDENTITY.md ---- */

/* Everything both sides know about the match now that its setup is complete, written one way. */
static void match_part(omc_session* s) {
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
static int sign(omc_session* s, const char* purpose, const uint8_t* v, size_t n, uint8_t* sig) {
  uint8_t m[32 + MAX_SIGNED];
  memcpy(m, s->part_hash, 32), memcpy(m + 32, v, n);
  return omc_sign(&s->me, purpose, m, 32 + n, sig);
}
static int verify(omc_session* s, const char* purpose, const uint8_t* v, size_t n, const uint8_t* sig) {
  uint8_t m[32 + MAX_SIGNED];
  omc_identity them;
  memcpy(m, s->part_hash, 32), memcpy(m + 32, v, n);
  return omc_identity_read(&them, s->ident[1], s->ident_len[1]) ||
         omc_verify(them.session.id, purpose, m, 32 + n, sig);
}

static int new_match(omc_session* s, uint8_t here, uint8_t there, const uint8_t* setup, size_t len) {
  static const char hex[] = "0123456789abcdef";
  uint8_t list[OMC_MAX_PORTS];
  char fp[65], p_fp[65], group[65];
  int i, w = s->c.input_bytes;
  s->ports[0] = here, s->ports[1] = there, s->n_ports = 0;
  for (i = 0; i < OMC_MAX_PORTS; i++)
    if ((here | there) >> i & 1) list[s->n_ports++] = (uint8_t)i;
  s->row[0] = bits(here) * w, s->row[1] = bits(there) * w, s->row_all = s->n_ports * w;
  for (i = 0; i < 2; i++) free(s->rows[i]), s->rows[i] = (uint8_t*)calloc(RING, (size_t)s->row[i]);
  free_suggest(s->suggest);
  s->suggest = NULL;
  if (s->suggest_agreed) {
    s->suggest = (suggestions*)calloc(1, sizeof(suggestions) + 3 * RING * (size_t)s->row[1]);
    if (s->suggest) s->suggest->stats.negotiated = 1;
  }
  free(s->scratch);
  s->scratch = (uint8_t*)malloc((size_t)RING * (size_t)s->row[1]);
  omc_record_free(s->rec);
  s->rec = omc_record_new();
  if (!s->rows[0] || !s->rows[1] || !s->scratch || !s->rec) return 1;
  if (s->evidence->done) {
    /* A second SETUP on the same connection gets independent evidence. */
    omc_evidence_retire(s->evidence, &s->retired);
    while (omc_evidence_collect(&s->retired, NULL, 0)) {}
    memset(&s->evidence->writer, 0, sizeof *s->evidence - offsetof(omc_evidence, writer));
  }
  begin_log(s);
  s->poll_sends = s->logged_gaps = 0;
  s->fed = 0, s->barrier = 0, s->stuck = 0, s->stalled = 0, s->proposed = 0, s->load_noted = 0;
  memset(s->pend, 0, sizeof s->pend);
  memset(s->mine, 0, sizeof s->mine), memset(s->theirs, 0, sizeof s->theirs);
  memset(&s->st, 0, sizeof s->st);
  memset(&s->arrival, 0, sizeof s->arrival);
  memset(&s->work, 0, sizeof s->work);
  memset(&s->pace, 0, sizeof s->pace);
  s->cur = s->next[0] = s->next[1] = s->acked = s->fin = s->c.first_frame;
  s->wrong = UINT32_MAX, s->adv = s->p_adv = 0, s->since_wait = 0;
  s->r_frame = 0, s->r_at = 0;
  s->ready = s->p_ready = s->started = s->accepted = 0;
  s->finishing = s->sent_result = s->has_p_result = 0;
  s->part.n = s->receipt.n = 0, s->next_hash = 0, s->has_p_sig = s->is_void = 0;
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
  if (*s->engine_release) omc_record_set(s->rec, "engine_release", s->engine_release);
  omc_record_set(s->rec, "other-build", s->p_build);
  if (s->via_group) { /* met through an equivalence group: both real fingerprints, and the group */
    omc_record_set(s->rec, "other-fingerprint", p_fp);
    omc_record_set(s->rec, "equiv_group", group);
  }
  return omc_record_set_setup(s->rec, setup, len) ||
         omc_record_input_format(s->rec, s->c.first_frame, list, s->n_ports, s->c.input_bytes);
}

/* Everybody's input for a frame; the other side's last known one when theirs isn't here yet. */
static void inputs_for(omc_session* s, uint32_t f, uint8_t* out, int first) {
  uint8_t guess[MAX_ROW];
  static const uint8_t none[MAX_ROW] = {0};
  const uint8_t* from[2];
  uint32_t last = f < s->next[1] ? f : s->next[1] - 1;
  int i, w = s->c.input_bytes;
  from[0] = at(s->rows[0], s->row[0], f);
  from[1] = s->next[1] == s->c.first_frame ? none : at(s->rows[1], s->row[1], last);
  if (s->suggest && f >= s->next[1] && predict(s, f, from[1], guess, first)) from[1] = guess;
  for (i = 0; i < OMC_MAX_PORTS; i++) {
    int side = s->ports[0] >> i & 1 ? 0 : s->ports[1] >> i & 1 ? 1 : -1;
    if (side < 0) continue;
    memcpy(out, from[side], (size_t)w);
    out += w, from[side] += w;
  }
}

static void desync(omc_session* s, uint32_t frame, uint64_t mine, uint64_t theirs, int tell) {
  omc_event* e;
  if (s->state < S_SETUP || s->state > S_PLAY) return;
  if (tell) {
    body b = {0};
    field_u(&b, 1, frame, 4), field_u(&b, 2, mine, 8), field_u(&b, 3, theirs, 8);
    field_u(&b, 4, s->match, 1);
    send_body(s, T_DESYNC, &b);
  }
  s->evidence->reason = "desync";
  if (!tell) s->evidence->peer_end = 1, s->evidence->peer_reason = "desync";
  if (!s->evidence->mismatch) s->evidence->mismatch = 1, s->evidence->first_bad = frame;
  s->is_void = 1;
  e = push(s, OMC_DESYNC, NULL);
  e->frame = frame, e->mine = mine, e->theirs = theirs;
  s->state = S_LOBBY;
}

static void compare(omc_session* s, uint32_t frame) {
  uint32_t i = frame / s->c.hash_every % CHECKS;
  const check *a = &s->mine[i], *b = &s->theirs[i];
  if (!a->set || !a->final || !b->set || a->frame != frame || b->frame != frame) return;
  if (s->part.n && b->has_sig) { /* over the inputs we know were played, so theirs can't be others */
    uint8_t v[STATE];
    put_state(v, frame, b->l1, a->inputs);
    if (!verify(s, "omc hash1", v, STATE, b->sig)) s->held = *b, s->held_mine = *a;
  }
  s->evidence->compared++;
  if (a->l1 == b->l1) s->st.checks_equal++;
  else desync(s, frame, a->l1, b->l1, 1);
}

static void try_start(omc_session* s) {
  if (s->state != S_READY || !s->p_ready || s->started) return;
  if (!s->evidence->agreement)
    omc_evidence_line(s->evidence, s->l1 == s->p_l1 ? "start frame0=equal\n" : "start frame0=mismatch\n");
  s->evidence->agreement = s->l1 == s->p_l1 ? 1 : -1;
  if (s->l1 != s->p_l1) {
    desync(s, s->c.first_frame, s->l1, s->p_l1, 1);
    return;
  }
  if (!s->c.host) return; /* waits for GO */
  if (control(s, T_GO, NULL, 0)) return;
  s->started = 1, s->state = S_PLAY, s->stalled = 0;
  push(s, OMC_START, NULL);
}

static int same_result(const omc_session* s) {
  const omc_result *a = &s->result, *b = &s->p_result;
  int i, same = a->final_frame == b->final_frame && a->final_l1 == b->final_l1 &&
                a->input_hash == b->input_hash && a->n_ports == b->n_ports;
  for (i = 0; same && i < a->n_ports; i++)
    same = a->ports[i].port == b->ports[i].port && a->ports[i].placement == b->ports[i].placement &&
           a->ports[i].stocks == b->ports[i].stocks &&
           a->ports[i].damage_bits == b->ports[i].damage_bits;
  return same;
}

static void try_result(omc_session* s) {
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
  s->evidence->reason = "result";
  s->evidence->test_end = s->test_end && a->final_frame == s->test_end;
  push(s, OMC_RESULT, NULL);
  s->state = S_LOBBY;
}

/* Is the complete setup (or, before there is one, the setup) a match we play? */
static int unfair(omc_session* s, const void* rec, size_t len, uint8_t ports, int complete) {
  const uint8_t* first = NULL;
  size_t n = 0;
  if (!s->c.check) return 0;
  if (complete) first = omc_record_setup(s->rec, &n);
  return s->c.check(s->modes[s->peer_mode].name, rec, len, first, n, ports) != 0;
}

/* They broke the contract. */
static void refuse(omc_session* s) {
  omc_leave(s, "error");
  push_text(s, OMC_LEFT, "error");
}

/* ---- control messages ---- */

static int in_group(const omc_session* s, const uint8_t* fp) {
  int i;
  for (i = 0; i < s->n_equiv; i++)
    if (!memcmp(s->equiv[i], fp, 32)) return 1;
  return 0;
}

static void reject_engine_release(omc_session* s) {
  fprintf(stderr, "omc: " OMC_ENGINE_MISMATCH ". YouGame forks: "
                  "bump netplay_key with an engine release that can't play the previous one\n");
  push_text(s, OMC_REJECTED, OMC_ENGINE_MISMATCH);
}

/* Find's v1 seat declaration uses the existing opaque HELLO token. An empty
 * token is an older kit: keep the identical queue digests. A peer veto or
 * unrecognized declaration suppresses our vote, never play or the receipt. */
static void queue_seat(omc_session* s, const uint8_t* v, size_t len, int duplicate) {
  omc_archive* a = &s->evidence->archive;
  int peer = !!s->c.host;
  if (duplicate || (len && (len != 34 || v[0] != 1 || v[33] != 1)))
    a->share_replay[peer] = 0;
  else if (len)
    memcpy(a->declarations[peer], v + 1, 32); /* archive.c also rejects an all-zero digest */
}

void omc_session_offer_test_end(omc_session* s) {
  const char* gate = getenv("ORCA_TEST_COMMANDS");
  const char* p;
  uint32_t frame = 0;
  if (!gate || strcmp(gate, "1") || !(p = getenv("ORCA_TEST_END_AT_FRAME"))) return;
  /* Orca parses a decimal int, with no sign, whitespace or trailing bytes. */
  for (; *p; ++p) {
    if (*p < '0' || *p > '9' || frame > (INT32_MAX - (uint32_t)(*p - '0')) / 10) return;
    frame = frame * 10 + (uint32_t)(*p - '0');
  }
  if (frame && frame >= s->c.first_frame) s->test_offer = frame;
}

uint32_t omc_session_test_end(const omc_session* s) { return s ? s->test_end : 0; }

static void on_hello(omc_session* s, const uint8_t* p, size_t n) {
  const uint8_t *v, *all = p;
  char profile[64] = "";
  uint32_t len;
  size_t left = n;
  int key, i, same_name = 0, best = -1, rank = 0, group;
  int has_release = 0, has_features = 0, release_mismatch = 0, pick_fields = 0;
  int schema_fields = 0, schema_mismatch = 0, tokens = 0;
  uint32_t legacy = 0, features = 0, test_offer = 0;
  int feature_fields = 0;
  if (s->state != S_HELLO) return;
  s->window = s->c.max_prediction;
  while ((key = next_field(&p, &left, &v, &len))) {
    if (key == 2) words(profile, sizeof profile, v, len);
    if (key == 4) words(s->p_build, sizeof s->p_build, v, len);
    if (key == 5) words(s->p_name, sizeof s->p_name, v, len);
    if (key == 6 && s->evidence->queue_declaration) queue_seat(s, v, len, tokens++);
    if (key == 6 && !s->p_token) s->p_token = (uint8_t*)copy(v, len), s->p_token_len = len;
    if (key == 7) s->p_delay = (uint8_t)number(v, len);
    if (key == 8 && number(v, len) < s->window) s->window = (uint8_t)number(v, len);
    if (key == 9 && len == 32) memcpy(s->p_group, v, 32), s->p_has_group = 1;
    if (key == 10) {
      /* Orca's legacy feature mask starts with NUL, which a visible ASCII
       * release never can. Ignore unsupported bits (e.g. time sync v2).
       * Count the offer even when it does not include suggestions. */
      if (!has_release && !has_features && !s->engine_release[0] &&
          len == 4 && !v[0] && get32(v)) {
        has_features = 1;
        legacy = get32(v);
        continue;
      }
      if (has_release || !len || len != strlen(s->engine_release) || memcmp(v, s->engine_release, len))
        release_mismatch = 1;
      has_release = 1;
    }
    if (key == 11)
      s->shared = ++pick_fields == 1 && s->offer_shared && len == 1 && v[0] == 1;
    if (key == 12) {
      if (++schema_fields != 1 || len < 3 || !omc_schema_valid(v + 2, len - 2) ||
          !get16(v) || get16(v) > MAX_ROW ||
          (s->input_schema[0] && (get16(v) != s->c.input_bytes || len - 2 != strlen(s->input_schema) ||
                                  memcmp(v + 2, s->input_schema, len - 2))))
        schema_mismatch = 1;
    }
    if (key == 16 && !s->ident[1] && len <= MAX_IDENTITY)
      s->ident[1] = (uint8_t*)copy(v, len), s->ident_len[1] = len;
    if (key == 19)
      features = ++feature_fields == 1 && len == 4 ? get32(v) : 0;
    if (key == 20 && len == 4) test_offer = get32(v);
  }
  /* Never combine offers from different fields. A field-10-only peer
   * cannot know about our field 19, and vice versa. */
  s->peer_features = features;
  s->suggest_agreed = (s->features & FEAT_SUGGEST) ? (features & FEAT_SUGGEST) != 0
                                                  : s->offer_suggest && (legacy & FEAT_SUGGEST);
  if (left) { /* a malformed tail could hide a release */
    s->state = S_CLOSED;
    send_all(s);
    push_text(s, OMC_REJECTED, "contract");
    return;
  }
  if (!has_release || !s->engine_release[0])
    fprintf(stderr, "omc: unknown engine release (%s)\n",
            !has_release && !s->engine_release[0] ? "both players" : !has_release ? "peer" : "local");
  if (release_mismatch || (!has_release && s->engine_release[0])) {
    /* An old peer skips field 10. Tell it to leave instead of waiting in its lobby. */
    omc_leave(s, "engine-release");
    reject_engine_release(s);
    return;
  }
  if (schema_mismatch) {
    omc_leave(s, "input-schema");
    push_text(s, OMC_REJECTED, OMC_INPUT_MISMATCH);
    return;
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
    push_text(s, OMC_REJECTED,
              strcmp(profile, s->profile) ? "profile" : same_name ? "fingerprint" : "mode");
    return;
  }
  if (s->test_offer == test_offer) s->test_end = test_offer;
  else {
    char line[112];
    snprintf(line, sizeof line, "omc: test end frame mismatch (local %u, peer %u), early end disabled\n",
             s->test_offer, test_offer);
    fputs(line, stderr);
    omc_evidence_line(s->evidence, line);
  }
  s->state = S_LOBBY, s->has_peer = 1;
  {
    char line[64];
    snprintf(line, sizeof line, "picks mode=%s offered=%d\n",
             s->shared ? "shared" : "independent", s->offer_shared);
    omc_evidence_line(s->evidence, line);
  }
  push_text(s, OMC_CONNECTED, s->modes[best].name);
}

static void committed(omc_session* s, int seat) {
  if (s->state != S_LOBBY || (s->proposed & seat)) return;
  if (!s->proposed) s->first_pick = s->now;
  s->proposed |= seat;
  s->stalled = 0;
}

static void on_control(omc_session* s, int type, const uint8_t* p, size_t n) {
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
    omc_event* e = push(s, OMC_PROPOSAL, own);
    e->data = (uint8_t*)own, e->len = own ? rec_len : 0;
    committed(s, THEIR_PICK);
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
    s->match = (uint8_t)num[3], s->n_matches++, s->state = S_SETUP, s->start_time = time;
    push_setup(s, own, rec_len);
  } else if (type == T_BARRIER && rec && !s->c.host && s->state == S_SETUP && !s->barrier) {
    char* own;
    omc_event* e;
    if (unfair(s, rec, rec_len, s->ports[0] | s->ports[1], 1)) {
      refuse(s);
      return;
    }
    own = copy(rec, rec_len);
    e = push(s, OMC_BARRIER, own);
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
    s->guest_go_us = s->now;
    s->started = 1, s->state = S_PLAY, s->stalled = 0;
    push(s, OMC_START, NULL);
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

void omc_get_slack(const omc_session* s, omc_slack* out) {
  if (s && out) *out = s->arrival.hist;
}

/* ---- other packets ---- */

static void on_input(omc_session* s, const uint8_t* p, size_t n, uint64_t rx) {
  uint32_t frame, ack, first, count, f;
  int row = s->row[1];
  if (n < 13 || (s->state != S_PLAY && s->state != S_READY)) return;
  frame = get32(p), ack = get32(p + 4), first = get32(p + 8), count = p[12];
  if (ack > s->acked && ack <= s->next[0]) s->acked = ack;
  if ((frame > s->r_frame || !s->r_at) && frame < s->cur + RING) s->r_frame = frame, s->r_at = rx;
  if (!count || first > s->next[1] || s->next[1] - first >= count) return;
  if (s->next[1] >= s->cur + RING / 2) return;
  if (omc_unpack(p + 13, n - 13, s->scratch, (size_t)row, (size_t)row, count)) return;
  for (f = s->next[1]; f < first + count && f < s->cur + RING / 2; f++) {
    uint8_t* got = s->scratch + (size_t)(f - first) * (size_t)row;
    int i;
    for (i = 0; s->c.clean && i < row; i += s->c.input_bytes) s->c.clean(got + i);
    memcpy(at(s->rows[1], row, f), got, (size_t)row);
    s->next[1] = f + 1;
    arrived(&s->arrival, f, head(s), rx);
    if (s->suggest) judge(s, f, got);
    /* Their first frame ends the start wait: what built up before it was loading, not lag, and must not meet the
     * 7 s limit that counts from here. */
    if (f == s->c.first_frame) s->stalled = 0;
    else s->stalled -= s->stalled < FRAME_PAYS ? s->stalled : FRAME_PAYS;
    if (f < s->cur && f < s->wrong) {
      uint8_t want[OMC_MAX_PORTS * 1024];
      inputs_for(s, f, want, 0);
      if (memcmp(want, at(s->used, s->row_all, f), (size_t)s->row_all)) s->wrong = f;
    }
  }
}

static void on_sync(omc_session* s, const uint8_t* p, size_t n, uint64_t rx) {
  uint32_t hold;
  if (n < 16) return;
  s->echo = get32(p), s->echo_at = rx, s->has_echo = 1;
  s->p_adv = (float)(int32_t)get32(p + 12) / 1000;
  s->pace.peer_at = rx;
  hold = get32(p + 8);
  if (hold != 0xffffffffu) {
    uint32_t t = (uint32_t)rx - get32(p + 4) - hold;
    if (t < GONE_US) {
      s->rtt = s->has_rtt ? s->rtt + (uint32_t)(((int32_t)t - (int32_t)s->rtt) / 8) : t;
      s->has_rtt = 1;
      s->rtt_kept[s->rtt_n++ % OMC_RTT_KEPT] = t;
    }
  }
}

/* Their newest pick while they choose. Only ever shown: never binding, never recorded. */
static void on_select(omc_session* s, const uint8_t* p, size_t n) {
  uint32_t num;
  char* own;
  omc_event* e = NULL;
  int i;
  if (s->state != S_LOBBY || n < 4 || n - 4 > MAX_PICKS || (num = get32(p)) <= s->sel_top) return;
  s->sel_top = num, s->stalled = 0; /* still choosing: the lobby limit starts again */
  own = copy(p + 4, n - 4);
  if (!own) return;
  for (i = s->delivered; i < s->n_ev; i++) /* one waiting SELECT at most: the newest */
    if (s->ev[i].type == OMC_SELECT) {
      free(s->own[i]), s->own[i] = own, e = &s->ev[i];
      break;
    }
  if (!e) {
    if (s->n_ev > MAX_EVENTS / 2) {
      free(own);
      return;
    }
    e = push(s, OMC_SELECT, own);
  }
  e->data = (uint8_t*)own, e->len = n - 4;
}

static void send_select(omc_session* s) {
  uint8_t b[4 + MAX_PICKS];
  put32(b, s->sel_num), memcpy(b + 4, s->sel, s->sel_len);
  s->sel_sent = s->now, s->sel_new = 0;
  packet(s, T_SELECT, 0, b, 4 + s->sel_len);
}

static int valid_mac(const omc_session* s, const uint8_t* b, size_t n) {
  uint8_t mac[32], diff = 0;
  int i;
  omc_hmac_sha256(s->key, 32, b, n, mac);
  for (i = 0; i < MAC; i++) diff |= (uint8_t)(mac[i] ^ b[n + (size_t)i]);
  return !diff;
}

void omc_path_packet(const omc_session* s, uint8_t type, const uint8_t* nonce, uint8_t* out) {
  uint8_t mac[32];
  memcpy(out, "OMU0", 4);
  out[4] = type, out[5] = s->c.host ? 0 : F_GUEST;
  memcpy(out + 6, nonce, OMC_NONCE);
  omc_hmac_sha256(s->key, 32, out, OMC_PATH_PACKET - MAC, mac);
  memcpy(out + OMC_PATH_PACKET - MAC, mac, MAC);
}

int omc_path_valid(const omc_session* s, const uint8_t* b) {
  return s->state != S_CLOSED && s->ctl_out && !memcmp(b, "OMU0", 4) &&
         b[5] == (s->c.host ? F_GUEST : 0) && valid_mac(s, b, OMC_PATH_PACKET - MAC);
}

int omc_receive(omc_session* s, const void* packet_, size_t len, uint64_t now) {
  return omc_receive_routed(s, packet_, len, now, NULL, NULL) > 0;
}

int omc_receive_routed(omc_session* s, const void* packet_, size_t len, uint64_t now,
                       omc_route_fn route, void* ctx) {
  const uint8_t* b = (const uint8_t*)packet_;
  uint32_t seq, back, ack;
  size_t n;
  int type, flags, match, newest;
  if (s->state == S_CLOSED || len < HEAD + MAC || len > PACKET ||
      memcmp(b, "OMC", 3) || memcmp(b + 8, s->id, 8))
    return 0;
  /* The driver drains the link before its first update. Only LEAVE has
   * no later retry if all three copies arrive before our first HELLO. */
  if (!s->ctl_out && (b[3] != '0' || b[5] != T_LEAVE)) return 0;
  n = len - MAC;
  if (!!(b[6] & F_GUEST) == !s->c.host) return 0; /* our own packet, sent back at us */
  if (!valid_mac(s, b, n)) return OMC_RX_BAD_MAC;
  /* SUGGEST uses a separate serial. Even an accepted hint cannot
   * acknowledge controls, refresh liveness or prove a UDP route. */
  if (b[5] == T_SUGGEST && b[3] == '0') {
    if (s->suggest && b[7] == s->match && !(b[6] & ~F_GUEST) && !get32(b + 16) && !get32(b + 20) &&
        (!route || route(ctx, s, OMC_ROUTE_HINT, now)))
      on_suggest(s, b + HEAD, n - HEAD);
    return 0;
  }
  seq = get32(b + 16);
  /* Serial arithmetic: zero follows UINT32_MAX. Half a space apart is ambiguous. */
  back = seq - s->rx_top;
  newest = !s->has_rx_top || (back != 0 && back < 0x80000000u);
  if (newest) {
    s->rx_mask = back > 63 ? 0 : s->rx_mask << back;
    s->rx_top = seq, s->has_rx_top = 1, back = 0;
  } else {
    back = s->rx_top - seq;
  }
  if (back > 63 || s->rx_mask >> back & 1) return OMC_RX_REPLAY;
  /* A relayed copy can win the race to us. It cannot trigger another challenge
   * for this sequence, but the original may still arrive on the proven path. */
  if (route && !route(ctx, s, newest && b[3] == '0', now)) return 0;
  s->rx_mask |= 1ull << back;

  if (b[3] != '0') { /* header and mac stay the same in every version, so this is really them */
    if (s->state == S_HELLO) s->state = S_CLOSED, send_all(s), push_text(s, OMC_REJECTED, "contract");
    return 1;
  }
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
    if (match == s->match) on_input(s, b, n, now);
  } else if (type == T_SYNC) {
    on_sync(s, b, n, now);
  } else if (type == T_LEAVE) {
    /* LEAVE is unordered and may beat the peer's last copy of HELLO. */
    if (s->state == S_HELLO && n == sizeof "engine-release" - 1 && !memcmp(b, "engine-release", n)) {
      s->state = S_CLOSED;
      send_all(s);
      s->evidence->peer_end = 1, s->evidence->peer_reason = "engine-release";
      reject_engine_release(s);
    } else if (s->state == S_HELLO && n == sizeof "input-schema" - 1 && !memcmp(b, "input-schema", n)) {
      s->state = S_CLOSED;
      send_all(s);
      s->evidence->peer_end = 1, s->evidence->peer_reason = "input-schema";
      push_text(s, OMC_REJECTED, OMC_INPUT_MISMATCH);
    } else if (!s->left_us) {
      words(s->left, sizeof s->left, b, (uint32_t)n), s->left_us = s->now + LEAVE_US;
      s->evidence->peer_end = 1, s->evidence->peer_reason = reason_code(s->left);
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

/* ---- every frame ---- */

/* How long they may keep us waiting now, whatever else they send. 0 = we aren't waiting for them. */
/* Loading counts only once both are past picking: the host by its SETUP, the guest by omc_accept or READY.
 * A guest may still be choosing until the host reaches READY (SELECT.md).
 * After both proposals, a missing SETUP gets the lobby limit. The one-pick deadline is separate. */
static uint64_t patience(const omc_session* s) {
  if (s->state == S_HELLO) return s->heard ? START_US : s->c.meet_us;
  if (s->state == S_LOBBY) return s->proposed == BOTH_PICKS ? LOBBY_US : 0;
  if (s->state == S_SETUP) return s->accepted && !s->c.host && !s->barrier ? LOAD_US : 0;
  if (s->state == S_READY) return s->accepted ? LOAD_US : PICK_US;
  if (s->state != S_PLAY || !s->stuck) return 0;
  /* Before their first frame they may still be loading the match (a slow machine took 41 s past the start hash):
   * wait up to the load limit. Packets have to keep coming: 7 s of silence ends it first (GONE_US), so a side that
   * is really gone still goes within 7 s. One limit, not two, so the stall built up while packets came never
   * meets a shorter limit after a short gap. */
  return s->next[1] == s->c.first_frame ? LOAD_US : GONE_US;
}

static void send_inputs(omc_session* s) {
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
    put32(b, head(s)), put32(b + 4, s->next[1]), put32(b + 8, f), b[12] = (uint8_t)n;
    packet(s, T_INPUT, 0, b, 13 + len);
    f += n;
    if (f == s->next[0] || !n) break;
  }
}

static void pressure(omc_session* s) {
  if (!s->work.raised && s->c.delay < MAX_DELAY) s->st.delay_raises++;
  s->work.raised = s->c.delay < MAX_DELAY;
  s->work.under_since = 0;
  s->pace.ready = 0; /* even at maximum delay, an overrun cancels this step */
}

void omc_set_resim_budget(omc_session* s, uint32_t us) {
  s->c.resim_budget_us = us;
  if (!us) s->work.raised = 0, s->work.under_since = 0;
}

static uint32_t allowance(const omc_session* s) {
  uint32_t usable = s->c.frame_us - s->c.frame_us / 20;
  if (s->c.resim_budget_us != OMC_RESIM_AUTO) return s->c.resim_budget_us;
  return usable > s->work.normal ? usable - s->work.normal : 0;
}

static uint32_t smooth(uint32_t old, uint32_t sample) {
  return old ? (uint32_t)((7ull * old + sample + 4) / 8) : sample;
}

/* Both estimates cover only live samples. Recompute when one expires, even
 * when the extra delay has eliminated rollbacks altogether. */
static void replay_costs(resim* w, omc_stats* st) {
  uint32_t i, high = 0, second = 0, avg = 0;
  for (i = 0; i < w->samples; i++) {
    uint32_t v = w->costs[(w->first + i) % COST_SAMPLES];
    avg = smooth(avg, v);
    if (v >= high) second = high, high = v;
    else if (v > second) second = v;
  }
  /* Nearest-rank p95 of up to 32 samples is the largest or second largest. */
  st->resim_p95_us = w->samples < 20 ? high : second;
  st->resim_ewma_us = avg;
}

static void expire_costs(resim* w, omc_stats* st, uint64_t now) {
  uint32_t old = w->samples;
  while (w->samples && now - w->sampled_at[w->first] >= COST_WINDOW_US) {
    w->first = (w->first + 1) % COST_SAMPLES;
    w->samples--;
  }
  if (old != w->samples) replay_costs(w, st);
}

static int measure_frame(resim* w, omc_stats* st, uint64_t now, uint64_t clock) {
  uint64_t elapsed;
  uint32_t cost, i;
  int over;
  elapsed = clock >= w->stamp ? clock - w->stamp : 0;
  w->stamp = clock, w->timed++;
  cost = elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed;
  if (!w->reruns) {
    w->normal = smooth(w->normal, cost);
    return 0;
  }
  w->reruns--;
  if (w->samples == COST_SAMPLES) {
    w->first = (w->first + 1) % COST_SAMPLES;
    w->samples--;
  }
  i = (w->first + w->samples++) % COST_SAMPLES;
  w->costs[i] = cost, w->sampled_at[i] = now;
  replay_costs(w, st);
  over = w->spent <= w->limit && w->spent + cost > w->limit;
  if (over) st->budget_overruns++;
  w->spent += cost;
  if (w->spent > w->limit * 4ull / 5) w->under_since = 0;
  return over;
}

void omc_frame_done(omc_session* s, uint32_t frame) {
  resim* w = &s->work;
  uint64_t now;
  if (!s->c.resim_budget_us || !s->c.frame_clock_us || frame != w->timed || frame >= s->cur) return;
  now = s->c.frame_clock_us(s->c.frame_clock_ctx);
  if (measure_frame(w, &s->st, s->now, now)) pressure(s);
}

void omc_set_pacing(omc_session* s, int enabled) {
  s->c.pacing = !!enabled;
  s->pace.ready = s->pace.direction = 0;
  s->since_wait = 0;
}

/* A legacy peer keeps extrapolating through stalls. Even a fresh SYNC can
 * describe a lead far outside the prediction window. Use the local EWMA
 * until the estimates are plausible again. Each side samples before advancing
 * and receives the other's post-advance frame, so allow a frame on each side
 * for that offset and another for packet timing. */
static float pacing_lead(const omc_session* s) {
  float limit = s->window < 2 ? 2 : s->window;
  float error = s->adv + s->p_adv;
  if (s->c.pacing && (s->p_adv > limit || s->p_adv < -limit || error > 4 || error < -4))
    return s->adv;
  return (s->adv - s->p_adv) / 2;
}

static int32_t pace_step(pacing* p, omc_stats* st, uint64_t now, uint32_t frame_us, float lead) {
  int reverse;
  int32_t step;
  st->pacing_samples++;
  if (p->advances < 2 * PACE_WINDOW) p->advances++;
  if (p->direction * lead <= 0.30f) p->direction = 0;
  if (lead >= 0.65f) p->direction = 1;
  if (lead <= -0.65f) p->direction = -1;
  if (!p->direction) {
    st->pacing_deadband++;
    return 0;
  }
  reverse = p->last && p->direction != p->last;
  if (p->advances < (reverse ? 2 * PACE_WINDOW : PACE_WINDOW) ||
      (p->last && now - p->last_step < (reverse ? 2 : 1) * PACE_INTERVAL_US))
    return 0;
  step = frame_us / 4 < PACE_STEP_US ? (int32_t)(frame_us / 4) : PACE_STEP_US;
  if (!step) return 0;
  if (reverse) p->flips[st->pacing_flips++ % PACE_FLIPS] = now;
  p->last = p->direction, p->last_step = now, p->advances = 0;
  st->pacing_corrections++;
  if (p->direction > 0) st->pacing_held_us += step;
  return p->direction * step;
}

/* Decide at completion so even a surprise overrun in this plan takes priority.
 * Space the instructions by consumption time, including the cost of this plan. */
int32_t omc_take_pacing_us_at(omc_session* s, uint64_t now) {
  pacing* p = &s->pace;
  if (!p->ready || (s->c.resim_budget_us && s->c.frame_clock_us && s->work.timed < s->cur)) return 0;
  p->ready = 0;
  if (s->state != S_PLAY || s->work.raised) return 0;
  if (now > s->now) s->now = now;
  s->adv += (p->sample - s->adv) / 8;
  if (!p->peer_at || s->now - p->peer_at > 3 * SYNC_US) return 0;
  return pace_step(p, &s->st, s->now, s->c.frame_us, pacing_lead(s));
}

int32_t omc_take_pacing_us(omc_session* s) {
  return omc_take_pacing_us_at(s, s->now);
}

static void play(omc_session* s) {
  resim* work = &s->work;
  uint32_t lim, f, capacity = MAX_PREDICTION, window = s->window;
  uint32_t estimate = 0;
  int i, can, redo, w = s->c.input_bytes;

  /* Frames that ran with their true inputs are final: record them, send their checkpoints. */
  lim = s->next[1] < s->cur ? s->next[1] : s->cur;
  if (s->wrong < lim) lim = s->wrong;
  if (s->finishing && lim > s->result.final_frame + 1) lim = s->result.final_frame + 1;
  for (; s->fin < lim; s->fin++) {
    check* c = &s->mine[s->fin / s->c.hash_every % CHECKS];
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
  if (s->finishing && s->wrong <= s->result.final_frame) /* the match may not end there */
    work->redo = 1, s->finishing = 0;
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
    if (!send_body(s, T_RESULT, &b)) s->sent_result = 1, s->result_end = s->ctl_out; /* else the next update again */
  }
  try_result(s);
  if (s->state != S_PLAY) return;

  /* A correction can end the game earlier than the old prediction. Keep the remaining
   * frames pending only in case another correction cancels this finish. */
  if (s->finishing && s->cur < work->end) {
    s->stuck = 1;
    send_inputs(s);
    return;
  }
  if (s->wrong < s->cur) {
    push(s, OMC_LOAD, NULL)->frame = s->wrong;
    s->st.rollbacks++;
    if (s->cur - s->wrong > s->st.longest_rollback) s->st.longest_rollback = s->cur - s->wrong;
    for (i = 0; i < CHECKS; i++)
      if (s->mine[i].set && !s->mine[i].final && s->mine[i].frame >= s->wrong) s->mine[i].set = 0;
    work->end = head(s);
    s->cur = s->wrong;
  }
  /* Only cur has actually been simulated. Finalization, refresh and late corrections must
   * stop there, even when the old prediction head is several updates away. */
  work->timed = s->cur, work->reruns = 0, work->spent = 0;
  work->limit = allowance(s);
  if (s->c.resim_budget_us) {
    expire_costs(work, &s->st, s->now);
    estimate = s->st.resim_p95_us > s->st.resim_ewma_us ? s->st.resim_p95_us : s->st.resim_ewma_us;
    capacity = 0;
    if (work->samples) {
      capacity = work->limit / (estimate ? estimate : 1);
      /* A plan consumer can ask again immediately. Limit future speculation too, so it
       * rarely needs a second plan before it can show the next picture. */
      if (window > capacity) window = capacity ? capacity : 1;
      if (s->cur < work->end && work->end - s->cur > capacity) pressure(s);
    }
  }
  for (f = s->cur; f < work->end && (work->reruns < capacity || !work->reruns); f++) {
    omc_event* e;
    if (f != s->wrong) push(s, OMC_SAVE, NULL)->frame = f;
    inputs_for(s, f, at(s->used, s->row_all, f), 0);
    e = push(s, OMC_ADVANCE, NULL);
    e->frame = f, e->inputs = at(s->used, s->row_all, f), e->rolling_back = 1;
    work->reruns++, s->st.resim_frames++;
  }
  s->cur = f;
  s->wrong = UINT32_MAX;

  s->stuck = s->finishing;
  /* Probe an unknown cost alone. Always allow one indivisible replay to make progress. */
  if (s->cur < work->end) {
    work->split = 1;
    send_inputs(s);
    return;
  }
  redo = work->redo, work->redo = 0;
  if ((work->reruns && !capacity) || s->fed != s->ports[0]) {
    send_inputs(s);
    return;
  }
  if (!s->c.pacing && s->r_at) {
    float there = (float)s->r_frame +
                  (float)(s->now - s->r_at + s->rtt / 2) / (float)s->c.frame_us;
    s->adv += ((float)s->cur - there - s->adv) / 30;
  }
  if (!s->finishing && window < s->window && s->cur >= s->next[1] + window && s->cur < s->next[1] + s->window)
    pressure(s);
  can = !s->finishing && !redo && s->cur < s->next[1] + window && s->next[0] - s->acked < RING / 2;
  s->stuck |= !can && !redo;
  /* frames_ahead is half the difference. A host already trimming the
   * frame interval needs only the legacy two-frame emergency stop. */
  if (!s->c.pacing && can && ++s->since_wait >= 30 && s->adv - s->p_adv > (s->external_pacing ? 4 : 1))
    s->since_wait = 0, can = 0;
  if ((can || !s->window) && !s->finishing)
    for (; s->next[0] <= s->cur + effective_delay(s); s->next[0]++) {
      uint8_t* to = at(s->rows[0], s->row[0], s->next[0]);
      for (i = 0; i < OMC_MAX_PORTS; i++)
        if (s->ports[0] >> i & 1) memcpy(to, s->pend + i * w, (size_t)w), to += w;
    }
  if (can) {
    omc_event* e;
    push(s, OMC_SAVE, NULL)->frame = s->cur;
    inputs_for(s, s->cur, at(s->used, s->row_all, s->cur), 1);
    e = push(s, OMC_ADVANCE, NULL);
    e->frame = s->cur, e->inputs = at(s->used, s->row_all, s->cur);
    started(&s->arrival, s->cur, s->next[1], s->now);
    /* Budget recovery takes precedence, including the tail of a split plan and
     * speculative debt before the first replay has established its cost. */
    if (s->c.pacing && !work->raised && !work->split && (capacity || s->cur <= s->next[1]) &&
        s->r_at && s->now - s->r_at <= 3 * SYNC_US) {
      /* Subtract frame numbers before conversion. Bound a lone late packet's influence. */
      float sample = (float)((int64_t)s->cur - s->r_frame) -
                     (float)(s->now - s->r_at + s->rtt / 2) / (float)s->c.frame_us;
      s->pace.sample = sample > 8 ? 8 : sample < -8 ? -8 : sample;
      s->pace.ready = 1;
    }
    work->split = 0;
    s->cur++, s->fed = 0;
    /* Removing a frame of delay can add a replay to every update. Require
     * room for that replay plus 20% headroom continuously before dropping. */
    if (work->raised) {
      if (!work->limit || (uint64_t)estimate * (work->reruns + 1) > work->limit * 4ull / 5)
        work->under_since = 0;
      else if (!work->under_since)
        work->under_since = s->now;
      else if (s->now - work->under_since >= DELAY_RECOVERY_US)
        work->raised = 0, work->under_since = 0;
    }
  } else if (!s->finishing) {
    s->st.waits++;
  }
  send_inputs(s);
}

const omc_event* omc_update(omc_session* s, uint64_t now, int* n) {
  uint64_t step, most;
  int i;
  begin_log(s);
  s->pace.ready = 0;
  for (i = 0; i < s->delivered; i++) free(s->own[i]);
  memmove(s->ev, s->ev + s->delivered, (size_t)(s->n_ev - s->delivered) * sizeof *s->ev);
  memmove(s->own, s->own + s->delivered, (size_t)(s->n_ev - s->delivered) * sizeof *s->own);
  s->n_ev -= s->delivered;
  if (now > s->now) s->now = now;
  /* A network heartbeat must not hide a halted simulation in match.log.
   * Skip the intentional countdown before the first frame. The evidence
   * worker writes the line, with no player or packet data. */
  if (s->state == S_PLAY && s->cur > s->c.first_frame && s->now - s->updated > 100000 &&
      s->logged_gaps < 16) {
    char line[160];
    snprintf(line, sizeof line, "update_gap frame=%u gap_us=%llu poll_sends=%u\n",
             s->cur, (unsigned long long)(s->now - s->updated), s->poll_sends);
    omc_evidence_line(s->evidence, line);
    s->logged_gaps++;
  }
  s->poll_sends = 0;
  step = s->now - s->updated < 100000 ? s->now - s->updated : 100000; /* our own pauses don't count */
  s->updated = s->now;
  if (s->state != S_CLOSED) {
    if (!s->ctl_out && !s->left_us) {
      body b = {0};
      /* The first update starts the meet window, independent of the clock origin. A HELLO that couldn't be
       * queued is tried again on the next one, and the window goes on. */
      if (!s->opened) s->opened = 1, s->born = s->now, step = 0;
      field_u(&b, 1, s->ident[0] != NULL, 1), field(&b, 2, s->profile, strlen(s->profile));
      for (i = 0; i < s->n_modes; i++) {
        uint8_t v[32 + 64];
        size_t len = strlen(s->modes[i].name);
        memcpy(v, s->modes[i].fp, 32), memcpy(v + 32, s->modes[i].name, len);
        field(&b, 3, v, 32 + len);
      }
      field(&b, 4, s->build, strlen(s->build)), field(&b, 5, s->name, strlen(s->name));
      if (s->evidence->queue_declaration) {
        const omc_archive* a = &s->evidence->archive;
        int me = !s->c.host;
        uint8_t seat[34] = {1};
        memcpy(seat + 1, a->declarations[me], 32);
        seat[33] = a->share_replay[me];
        field(&b, 6, seat, sizeof seat);
      } else field(&b, 6, s->token, s->c.token_len);
      field_u(&b, 7, s->c.delay, 1), field_u(&b, 8, s->c.max_prediction, 1);
      for (i = 0; i < s->n_modes && !s->sent_group; i++) s->sent_group = in_group(s, s->modes[i].fp);
      if (s->sent_group) field(&b, 9, s->group, 32); /* 0.4: our group holds one of our fingerprints */
      if (s->engine_release[0]) field(&b, 10, s->engine_release, strlen(s->engine_release));
      else if (s->offer_suggest) field_u(&b, 10, FEAT_SUGGEST, 4);
      if (s->offer_shared) field_u(&b, 11, 1, 1);
      if (s->input_schema[0]) {
        uint8_t format[2 + OMC_INPUT_SCHEMA_MAX];
        size_t n = strlen(s->input_schema);
        put16(format, s->c.input_bytes), memcpy(format + 2, s->input_schema, n);
        field(&b, 12, format, n + 2);
      }
      if (s->ident[0]) field(&b, 16, s->ident[0], s->ident_len[0]);
      if (s->features) field_u(&b, 19, s->features, 4);
      if (s->test_offer) field_u(&b, 20, s->test_offer, 4);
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
      /* Either clock may expire first. Only the player still choosing sees "picks". */
      const int waiting = s->proposed == OUR_PICK && !strcmp(s->left, "picks");
      s->state = S_CLOSED;
      push_text(s, OMC_LEFT, waiting ? "pick-timeout" : s->left);
    } else if (s->heard && s->now - s->last_rx >= GONE_US) {
      s->state = S_CLOSED;
      push_text(s, OMC_LEFT, "timeout");
    } else if (s->state == S_LOBBY && (s->proposed == OUR_PICK || s->proposed == THEIR_PICK) &&
               s->now - s->first_pick >= SECOND_PICK_US) {
      if (s->proposed == OUR_PICK) s->evidence->reason = "pick-timeout";
      omc_leave(s, "picks");
      push_text(s, OMC_LEFT, s->proposed == OUR_PICK ? "pick-timeout" : "picks");
    } else if ((most = patience(s)) && (s->stalled += step) >= most) {
      const char* why = !s->heard ? "unreachable" : s->state == S_LOBBY ? "lobby"
                        : s->state == S_READY && !s->accepted ? "picks"
                        : s->state == S_SETUP || s->state == S_READY ? "load" : "timeout";
      omc_leave(s, why);
      push_text(s, OMC_LEFT, strcmp(why, "picks") ? why : "start"); /* they read "picks": stopped waiting for them */
    } else if (s->heard && !s->slow && s->now - s->last_rx >= SLOW_US) {
      s->slow = 1;
      push(s, OMC_SLOW, NULL);
    } else if (s->state == S_PLAY && s->stuck && s->next[1] == s->c.first_frame && !s->load_noted &&
               s->stalled >= SLOW_US) {
      /* Their packets come but their first frame doesn't: they are still loading. Said once, so the player waiting
       * sees why the picture stands still (it may be up to LOAD_US). */
      s->load_noted = 1;
      push_text(s, OMC_SLOW, "load");
    }
  }
  if (s->evidence->reason) omc_session_save(s);
  else omc_evidence_sample(s->evidence, s);
  s->delivered = s->n_ev;
  *n = s->n_ev;
  if (s->c.resim_budget_us && s->c.frame_clock_us && s->state == S_PLAY && s->work.timed < s->cur)
    s->work.stamp = s->c.frame_clock_us(s->c.frame_clock_ctx);
  return s->ev;
}

/* ---- calls ---- */

static int ascii(const char* t) {
  while (*t >= 32 && *t < 127) t++;
  return !*t;
}

/* Our identity, as HELLO carries it. */
static int show(omc_session* s, const omc_identity* me) {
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

size_t omc_sizeof_config_v3(void) {
  return sizeof(omc_config);
}

size_t omc_sizeof_config_v2(void) {
  return offsetof(omc_config, input_schema);
}

/* Keep the original query symbol for bindings that check it before calling v2. */
#undef omc_sizeof_config
size_t omc_sizeof_config(void) {
  return omc_sizeof_config_v2();
}

omc_session* omc_session_new_v2(const omc_config* c) {
  omc_config current = {0};
  if (!c || c->struct_size != omc_sizeof_config_v2()) return NULL;
  memcpy(&current, c, omc_sizeof_config_v2());
  current.struct_size = sizeof current;
  return omc_session_new_v3(&current);
}

size_t omc_sizeof_stats(void) {
  return sizeof(omc_stats);
}

omc_session* omc_session_new_v3(const omc_config* c) {
  omc_session* s;
  const char* env;
  if (!c || c->struct_size != omc_sizeof_config_v3()) return NULL;
  if (!c->send || !c->secret || c->secret_len < 10 || !c->profile || !c->build ||
      strlen(c->profile) >= sizeof s->profile || !c->input_bytes || c->input_bytes > MAX_ROW ||
      !c->hash_every || !c->frame_us || c->delay > MAX_DELAY ||
      c->max_prediction > MAX_PREDICTION || c->token_len > 65536 || (c->token_len && !c->token))
    return NULL;
  s = (omc_session*)calloc(1, sizeof *s);
  if (!s) return NULL;
  if (omc_release_read(s->engine_release, c->engine_release)) return free(s), NULL;
  s->c = *c;
  s->c.engine_release = s->c.input_schema = NULL;
  if (c->input_schema) {
    size_t n = strlen(c->input_schema);
    if (!omc_schema_valid((const uint8_t*)c->input_schema, n)) return free(s), NULL;
    memcpy(s->input_schema, c->input_schema, n);
  }
  s->evidence = (omc_evidence*)calloc(1, sizeof *s->evidence);
  if (!s->evidence) return free(s), NULL;
  s->evidence->host = c->host;
  omc_evidence_configure(s->evidence, getenv("OMC_DATA_DIR"), getenv("OMC_TICKET_ID"), getenv("OMC_NETPLAY_KEY"));
  if (s->c.meet_us && s->c.meet_us < OMC_MEET_US) s->c.meet_us = OMC_MEET_US;
  s->out_end = &s->out;
  s->token = (uint8_t*)copy(c->token, c->token_len);
  /* Kept for good: events hold pointers into it. */
  s->used = (uint8_t*)calloc(RING, (size_t)OMC_MAX_PORTS * c->input_bytes);
  if (!s->token || !s->used) {
    free(s->token), free(s->used), free(s->evidence), free(s);
    return NULL;
  }
  if (c->me && (!ascii(c->profile) || show(s, c->me))) {
    omc_session_free(s);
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

void omc_session_free(omc_session* s) {
  part* p;
  int i;
  if (!s) return;
  if (s->evidence->begun || s->evidence->reason) omc_session_save(s);
  omc_evidence_retire(s->evidence, &s->retired);
  while (omc_evidence_collect(&s->retired, NULL, 1)) {}
  free(s->evidence);
  while ((p = s->out)) s->out = p->next, free(p);
  for (i = 0; i < s->n_ev; i++) free(s->own[i]);
  free_suggest(s->suggest);
  free(s->rows[0]), free(s->rows[1]), free(s->used), free(s->scratch);
  free(s->token), free(s->p_token), free(s->in);
  free(s->ident[0]), free(s->ident[1]), free(s->part.p), free(s->receipt.p);
  crypto_wipe(&s->me, sizeof s->me);
  omc_record_free(s->rec);
  free(s);
}

int omc_offer_mode(omc_session* s, const char* name, const uint8_t* fp) {
  mode* m = &s->modes[s->n_modes];
  const char* session = getenv("OMC_SESSION");
  if (s->state != S_HELLO || s->n_modes == 16 || s->ctl_out || !*name || strlen(name) >= sizeof m->name ||
      (s->ident[0] && !ascii(name)))
    return 1;
  /* An external omc-client starts the game after queueing. Refuse a bad handoff before HELLO
   * even if the game ignores the return value. In-process Find already uses the driver's snapshot. */
  if (session && *session) {
    const char* release = getenv("OMC_ENGINE_RELEASE");
    const char* queued = getenv("OMC_MODE");
    const char* fingerprint = getenv("OMC_FINGERPRINT");
    if (release && strcmp(release, s->engine_release)) {
      s->state = S_CLOSED;
      push_text(s, OMC_REJECTED, "queued engine release differs from this game");
      return 1;
    }
    if (queued && strcspn(queued, ",") == strlen(name) && !strncmp(queued, name, strlen(name)) && fingerprint) {
      uint8_t expected[32];
      size_t n;
      if (omc_hex(fingerprint, expected, 32, &n) || n != 32 || memcmp(fp, expected, 32)) {
        s->state = S_CLOSED;
        push_text(s, OMC_REJECTED, "queued gameplay fingerprint differs from this game");
        return 1;
      }
    }
  }
  memcpy(m->name, name, strlen(name) + 1), memcpy(m->fp, fp, 32);
  s->n_modes++;
  return 0;
}

uint64_t omc_session_guest_go_us(const omc_session* s) {
  return s && !s->c.host && s->state == S_PLAY ? s->guest_go_us : 0;
}

const char* omc_session_local_name(const omc_session* s) { return s ? s->name : ""; }

int omc_peer(const omc_session* s, omc_peer_info* p) {
  if (!s->has_peer) return 1;
  p->build = s->p_build, p->name = s->p_name, p->mode = s->modes[s->peer_mode].name;
  p->token = s->p_token, p->token_len = s->p_token_len;
  p->delay = s->p_delay, p->max_prediction = s->window;
  p->identity = s->ident[1], p->identity_len = s->ident_len[1];
  return 0;
}

enum { FEAT_NO_PAUSE = 4, FEAT_STAGE_HAZARDS = 16 };

int omc_offer_no_pause(omc_session* s) {
  if (!s || s->state != S_HELLO || s->ctl_out) return 1;
  s->features |= FEAT_NO_PAUSE;
  return 0;
}

int omc_no_pause(const omc_session* s) {
  return s && s->has_peer && (s->features & s->peer_features & FEAT_NO_PAUSE);
}

int omc_offer_stage_hazards(omc_session* s) {
  if (!s || s->state != S_HELLO || s->ctl_out) return 1;
  s->features |= FEAT_STAGE_HAZARDS;
  return 0;
}

int omc_stage_hazards(const omc_session* s) {
  return s && s->has_peer && (s->features & s->peer_features & FEAT_STAGE_HAZARDS);
}

int omc_offer_shared_picks(omc_session* s) {
  if (!s || s->state != S_HELLO || s->ctl_out) return 1;
  s->offer_shared = 1;
  return 0;
}

int omc_shared_picks(const omc_session* s) { return s && s->has_peer && s->shared; }

int omc_select(omc_session* s, const void* picks, size_t len) {
  if ((s->state != S_HELLO && s->state != S_LOBBY) || len > MAX_PICKS || (len && !picks)) return 1;
  if (s->sel_has && len == s->sel_len && !memcmp(s->sel, picks, len)) return 0;
  if (len) memcpy(s->sel, picks, len);
  s->sel_len = len, s->sel_has = 1, s->sel_new = 1, s->sel_num++;
  if (s->state == S_LOBBY) s->stalled = 0; /* still choosing: the lobby limit starts again */
  return 0;
}

int omc_propose(omc_session* s, const void* picks, size_t len) {
  body b = {0};
  if (s->state != S_LOBBY) return 1;
  field(&b, 5, picks, len);
  if (send_body(s, T_PROPOSAL, &b)) return 1;
  committed(s, OUR_PICK);
  return 0;
}

int omc_setup(omc_session* s, const void* record, size_t len, uint8_t h, uint8_t g) {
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
  field_u(&b, 1, h, 1), field_u(&b, 2, g, 1), field_u(&b, 3, (uint8_t)(s->match + 1), 1);
  field(&b, 5, own, len);
  s->start_time = s->ident[0] && s->c.unix_time ? s->c.unix_time + (s->now - s->born) / 1000000 : 0;
  if (s->start_time) field_u(&b, 16, s->start_time, 8);
  if (send_body(s, T_SETUP, &b)) {
    free(own);
    return 1;
  }
  /* Only now does the match count: the other side counts the SETUPs that reach it. */
  s->match++, s->n_matches++, s->state = S_SETUP;
  push_setup(s, own, len);
  return 0;
}

int omc_barrier(omc_session* s, const void* record, size_t len) {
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

int omc_accept(omc_session* s) {
  body b = {0};
  if (s->c.host || (s->state != S_SETUP && s->state != S_READY)) return 1;
  if (s->accepted) return 0; /* READY said so already */
  s->accepted = 1;
  field_u(&b, 3, s->match, 1);
  return send_body(s, T_ACCEPT, &b);
}

int omc_ready(omc_session* s, uint64_t l1) {
  body b = {0};
  if (s->state != S_SETUP || !s->barrier) return 1;
  s->l1 = l1, s->ready = 1, s->accepted |= !s->c.host, s->state = S_READY;
  omc_record_set_start_l1(s->rec, l1);
  match_part(s);
  omc_evidence_ready(s->evidence, s->part.n ? s->part_hash : NULL,
                     omc_record_get(s->rec, "fingerprint"), omc_record_get(s->rec, "equiv_group"));
  field_u(&b, 1, l1, 8);
  if (send_body(s, T_READY, &b)) return 1;
  try_start(s);
  return 0;
}

int omc_add_input(omc_session* s, int port, const void* input) {
  if (port < 0 || port >= OMC_MAX_PORTS || !(s->ports[0] >> port & 1)) return 1;
  memcpy(s->pend + port * s->c.input_bytes, input, s->c.input_bytes);
  if (s->c.clean) s->c.clean(s->pend + port * s->c.input_bytes);
  if (s->suggest && (s->features & FEAT_SUGGEST)) {
    int k = bits((uint8_t)(s->ports[0] & ((1u << port) - 1)));
    memcpy(s->suggest->local + k * s->c.input_bytes, s->pend + port * s->c.input_bytes, s->c.input_bytes);
  }
  s->fed |= (uint8_t)(1 << port);
  return 0;
}

int omc_set_delay(omc_session* s, uint8_t frames) {
  if (frames > MAX_DELAY) return 1;
  s->c.delay = frames;
  return 0;
}

void omc_refresh(omc_session* s, uint32_t frame) {
  uint32_t f;
  if (s->state != S_PLAY || frame < s->fin || frame >= s->cur) return;
  for (f = frame; f < s->cur; f++) inputs_for(s, f, at(s->used, s->row_all, f), 0);
  if (s->wrong >= frame) s->wrong = UINT32_MAX;
}

int omc_add_hash(omc_session* s, uint32_t frame, uint64_t l1) {
  check* c = &s->mine[frame / s->c.hash_every % CHECKS];
  if (s->state != S_PLAY || frame % s->c.hash_every || frame < s->fin || frame >= s->cur) return 1;
  c->frame = frame, c->l1 = l1, c->set = 1, c->final = 0;
  return 0;
}

int omc_finish(omc_session* s, const omc_result* r) {
  if (s->state != S_PLAY || s->sent_result || r->final_frame < s->fin || r->final_frame >= s->cur ||
      r->n_ports > OMC_MAX_PORTS)
    return 1;
  s->result = *r, s->finishing = 1;
  return 0;
}

void omc_leave(omc_session* s, const char* why) {
  size_t n = strlen(why);
  int i;
  if (s->state == S_CLOSED) return;
  if (!s->evidence->reason) s->evidence->reason = reason_code(why);
  send_all(s);
  for (i = 0; i < 3; i++) packet(s, T_LEAVE, 0, (const uint8_t*)why, n < 31 ? n : 31);
  s->state = S_CLOSED;
}

const char* omc_left_text(const char* why) {
  static const char* const line[][2] = {
      {"engine-release", OMC_ENGINE_MISMATCH},
      {"input-schema", OMC_INPUT_MISMATCH},
      {"timeout", "The connection to the other player was lost"},
      {"unreachable", "Couldn't reach the other player. Try again"},
      {"error", "The match ended because of an error"},
      {"load", "The other player's game didn't finish loading"},
      {"load-here", "Your game didn't finish loading in time"},
      {"lobby", "The match setup never came. Try again"},
      {"pick-timeout", "The other player didn't pick in time"},
      {"picks", "The other player stopped waiting for your pick"},
      {"start", "The other player didn't get to the start in time"},
  };
  size_t i;
  for (i = 0; why && i < sizeof line / sizeof line[0]; i++)
    if (!strcmp(why, line[i][0])) return line[i][1];
  return "The other player left";
}

int omc_didnt_start(const omc_session* s, const char* why) {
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

int omc_get_stats(const omc_session* s, omc_stats* o) {
  uint32_t i, j, n, sorted[OMC_RTT_KEPT];
  if (!o || o->struct_size != omc_sizeof_stats()) return -1;
  n = s->rtt_n < OMC_RTT_KEPT ? s->rtt_n : OMC_RTT_KEPT;
  *o = s->st;
  o->struct_size = sizeof *o;
  o->rtt_us = s->rtt, o->frames_ahead = pacing_lead(s);
  o->rtt_count = n, o->rtt_median_us = 0;
  for (i = 0; i < n; i++) o->rtt_recent_us[i] = s->rtt_kept[(s->rtt_n - n + i) % OMC_RTT_KEPT];
  for (i = 0; i < n; i++) { /* insertion sort: at most 8 */
    uint32_t v = o->rtt_recent_us[i];
    for (j = i; j && sorted[j - 1] > v; j--) sorted[j] = sorted[j - 1];
    sorted[j] = v;
  }
  if (n) o->rtt_median_us = sorted[(n - 1) / 2];
  o->frame = head(s), o->confirmed = s->next[1];
  o->wrong_frames = s->state == S_PLAY ? o->frame - (s->wrong < s->cur ? s->wrong : s->cur) : 0;
  o->effective_delay = effective_delay(s);
  for (i = 0; i < PACE_FLIPS && i < o->pacing_flips; i++) {
    uint64_t at = s->pace.flips[(o->pacing_flips - 1 - i) % PACE_FLIPS];
    if (s->now - at >= 60000000u) break;
    o->pacing_flips_per_minute++;
  }
  return 0;
}

omc_record* omc_session_record(omc_session* s) { return s->rec; }

/* Each player's delegation (field 3) or vouchers (field 16). id: 0 ours, 1 theirs. */
static void seat_fields(omc_session* s, body* out, const omc_identity* id, int key) {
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
      field(&s->receipt, 16, v, 1 + t->voucher_len[k]);
    }
  }
}

int omc_live_same_match(const omc_session* s, const uint8_t match[16]) {
  return s && s->part.n && !memcmp(s->part_hash, match, 16);
}

omc_live* omc_live_open(omc_session* s, const omc_live_policy* policy, uint8_t watch_ports, int (*safe)(const uint8_t*, size_t)) {
  omc_identity id[2];
  omc_live* live;
  omc_live_manifest* m;
  body proof = {0};
  const uint8_t* setup;
  size_t n;
  int me;
  if (!s || !policy || !safe || !s->part.n || (s->ports[0] & watch_ports) != s->ports[0] ||
      omc_identity_read(&id[0], s->ident[0], s->ident_len[0]) ||
      omc_identity_read(&id[1], s->ident[1], s->ident_len[1])) return NULL;
  setup = omc_record_setup(s->rec, &n);
  if (!setup || !n || n > 65536 - 136 || safe(setup, n) != 1) return NULL;
  field(&proof, 1, s->part.p, s->part.n);
  seat_fields(s, &proof, id, 3);
  if (proof.bad || proof.n > 4096 || proof.n != 5 + s->part.n + 78u * s->n_ports) {
    free(proof.p);
    return NULL;
  }
  live = (omc_live*)calloc(1, sizeof *live);
  if (!live) { free(proof.p); return NULL; }
  omc_live_hex(live->proof, proof.p, proof.n);
  free(proof.p);
  m = &live->manifest;
  m->policy = *policy;
  me = !s->c.host;
  memcpy(m->match, s->part_hash, 16);
  memcpy(m->peers[me], id[0].session.id, 32);
  memcpy(m->peers[!me], id[1].session.id, 32);
  memcpy(m->game, s->profile, strlen(s->profile) + 1);
  memcpy(m->mode, s->modes[s->peer_mode].name, strlen(s->modes[s->peer_mode].name) + 1);
  omc_sha256(setup, n, m->setup);
  if (!omc_live_manifest_valid(m)) { free(live); return NULL; }
  live->key = s->me;
  live->me = (unsigned)me;
  return live;
}

const void* omc_session_receipt(omc_session* s, size_t* len) {
  omc_identity id[2];
  omc_receipt whole;
  body* b = &s->receipt;
  uint8_t end[MAX_SIGNED], v[2][STATE + 64], sig[64];
  int me = s->c.host ? 0 : 1, ours = 0, theirs = 0; /* me: 0 host, 1 guest */
  /* Freeze the bytes handed to the writer, independent of storage success. */
  if (s->evidence->done && s->evidence->kind) {
    *len = b->n;
    return b->p;
  }
  s->evidence->kind = 0;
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
  s->evidence->kind = whole.kind;
  *len = b->n;
  return b->p;
}

/* The next n messages of this type can't be queued, as when memory runs out. Says how many were still to come. */
int omc_session_fail_sends(omc_session*, int type, int n);
int omc_session_fail_sends(omc_session* s, int type, int n) {
  int was = s->fail_sends;
  s->fail_type = type, s->fail_sends = n;
  return was;
}

/* For the kit and the tests, so not in session.h: sends a message a proper host wouldn't. */
int omc_session_rogue_setup(omc_session*);
int omc_session_rogue_setup(omc_session* s) {
  body b = {0};
  size_t len;
  const uint8_t* rec = omc_record_setup(s->rec, &len);
  field_u(&b, 1, s->ports[0], 1), field_u(&b, 2, s->ports[1], 1), field_u(&b, 3, s->match + 1u, 1);
  field(&b, 5, rec, len);
  return send_body(s, T_SETUP, &b);
}

/* A separate handle, wire and state machine. Keep the same translation unit for
 * embedders that build a fixed source list, and share the OMC0 math and codecs. */
#include "session_v4.inc"
