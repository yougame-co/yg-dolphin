/* OMC1 admission and reliable mesh. Included by session.c.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "omc/omc1.h"
#include "receipt_v4.h"

enum {
  HEAD1 = 26, BODY1 = PACKET - HEAD1 - MAC, FRAGMENT1 = BODY1 - 4,
  T_RECEIPT = 11, SETUP_MAX1 = 524288, RESULT_MAX1 = 53 + 10 * OMC_MAX_PORTS,
  ROSTER_MAX1 = 2 + OMC_MAX_PEERS + 4 * OMC_MAX_PORTS
};

/* A complete control may still depend on a different link. Retain it in
 * order, including the minor to check once the group offer is known. */
typedef struct message1 {
  struct message1* next;
  uint8_t type, minor;
  size_t len;
  uint8_t data[];
} message1;

typedef struct {
  uint8_t tx_key[32], rx_key[32], legacy_id[8], legacy_key[32];
  uint32_t seq, top, sent;
  uint64_t seen, retry, contact, sync_at, echo_at, rtt_at, head_at;
  arrivals arrival;
  uint32_t echo, remote_head, recent[OMC_RTT_KEPT], samples;
  float lead, other_lead;
  int heard, ack_due, echoed, have_head, have_rtt, changed, ack_changed;
  uint32_t reported, sent_input;
  uint64_t stalled, accepted_at, pending_at;
  uint32_t paid, progress;
  int blocked, pending, warned;

  message1 *first, *last, *partial;
  size_t retained, cap;
  uint8_t fingerprint[32], picks[MAX_PICKS], preview[MAX_PICKS];
  uint32_t serial;
  size_t preview_len;
  int preview_new;
  char name[33], build[65];
  omc_identity id;
  int width;
  uint8_t* rows;

  uint8_t result[RESULT_MAX1], signature[64];
  int got_result;
} peer1;

/* Keep the signed bytes, including differing input digests, by frame and
 * signer. A missing entry never gets replaced by a later checkpoint. */
typedef struct {
  uint8_t state[OMC_MAX_PEERS][STATE], sig[OMC_MAX_PEERS][64], present;
} checkpoint1;

struct omc_session_v4 {
  omc_callbacks_v4 cb;
  omc_status_v4 status;
  uint8_t self, count, delay;
  uint16_t width;
  uint32_t first, every, frame_us, meet, budget;
  int paced, automatic;
  uint64_t unix_time, now, born, updated, first_pick, all_picks, setup_at, host_ready, started, ended;
  int clock_started, connected, proposed, playing, complete, terminal;
  uint8_t failure, culprit;
  omc_event_v4 desync;
  omc_event_v4 events[MAX_EVENTS], delivered[MAX_EVENTS];
  uint8_t previews[OMC_MAX_PEERS][MAX_PICKS];
  size_t n_events;
  peer1 peer[OMC_MAX_PEERS];
  part *out, *tail;
  uint32_t pieces, result_end, receipt_end;

  omc_ticket ticket;
  uint8_t *raw_ticket, roster[ROSTER_MAX1], policy[4], ticket_hash[32];
  size_t ticket_len, roster_len;
  uint8_t group[32], equiv[OMC_EQUIV_MAX][32];
  int n_equiv;
  char release[65], schema[65], picks_schema[65];
  uint8_t transcript[OMC_MAX_PEERS][64], group_hash[32], setup_digest[32], match_hash[32];
  omc_pick_v4 picks[OMC_MAX_PEERS];
  body ready, match, receipt, vouchers;
  uint8_t *initial;
  size_t initial_len;
  uint64_t start;
  uint64_t select_at;
  int select_sent;

  omc_record* record;
  omc_sha256_ctx inputs;
  uint8_t *scratch, *used, pads[MAX_ROW], fed;
  int row;
  uint32_t cursor, finalized, wrong, since_wait;
  resim work;
  pacing pace;
  struct { uint64_t l1; int set; } hashes[RING];
  checkpoint1* checks;
  size_t allocated, agreed;
  int finishing;
  omc_result_v4 result;
};

omc_end_state omc_session_end_state_v4(const omc_session_v4* s) {
  int i;
  if (!s) return OMC_END_NONE;
  if (s->finishing || s->complete) return OMC_END_RESULT;
  for (i = 0; i < s->count; ++i)
    if (s->peer[i].got_result) return OMC_END_RESULT;
  return s->failure && s->failure != 3 ? OMC_END_VOID : OMC_END_NONE;
}

size_t omc_sizeof_config_v4(void) { return sizeof(omc_config_v4); }
size_t omc_sizeof_callbacks_v4(void) { return sizeof(omc_callbacks_v4); }
size_t omc_sizeof_status_v4(void) { return sizeof(omc_status_v4); }
size_t omc_sizeof_event_v4(void) { return sizeof(omc_event_v4); }

static size_t roster1(const omc_roster_v4* r, uint8_t* dst) {
  uint8_t seats[OMC_MAX_PEERS] = {0}, masks[OMC_MAX_PEERS] = {0};
  uint8_t* p = dst;
  int i;
  if (!r || r->struct_size != sizeof *r || r->n_peers < 2 || r->n_peers > OMC_MAX_PEERS ||
      r->n_ports < r->n_peers || r->n_ports > OMC_MAX_PORTS ||
      r->policy.drop_policy != OMC_DROP_VOID_ALL || r->policy.queue > 1 ||
      r->policy.friends > 1 || r->policy.share_replay > 1 || (r->policy.friends && r->policy.queue))
    return 0;
  *p++ = r->n_peers;
  *p++ = r->n_ports;
  memcpy(p, r->port_mask, r->n_peers);
  p += r->n_peers;
  for (i = 0; i < r->n_ports; ++i) {
    const omc_port_v4* o = &r->ports[i];
    if (o->port >= OMC_MAX_PORTS || (i && o->port <= r->ports[i - 1].port) ||
        o->peer_id >= r->n_peers || o->local_seat != seats[o->peer_id]++) return 0;
    masks[o->peer_id] |= (uint8_t)(1u << o->port);
    *p++ = o->port, *p++ = o->peer_id, *p++ = o->local_seat, *p++ = o->team_id;
  }
  for (i = 0; i < r->n_peers; ++i)
    if (!seats[i] || masks[i] != r->port_mask[i]) return 0;
  return (size_t)(p - dst);
}

int omc_roster_hash_v4(const omc_roster_v4* r, uint8_t digest[32]) {
  uint8_t buf[ROSTER_MAX1];
  size_t n = roster1(r, buf);
  if (!n || !digest) return -1;
  omc_sha256(buf, n, digest);
  return 0;
}

static int allowed_fp1(const omc_session_v4* s, const uint8_t* fp, int peer) {
  int i;
  if (!s->n_equiv || !peer) return !memcmp(fp, s->ticket.fingerprint, 32);
  for (i = 0; i < s->n_equiv; ++i)
    if (!memcmp(fp, s->equiv[i], 32)) return 1;
  return 0;
}

/* omc_ticket_read checks the common ticket fields. Require the exact OMC1
 * field sequence and signature domain, including every repeated seat. */
static int ticket1(omc_session_v4* s, const omc_config_v4* c) {
  const uint8_t *p = (const uint8_t*)c->ticket, *v;
  size_t n = c->ticket_len;
  omc_ticket* t = &s->ticket;
  uint32_t len;
  int i, teams = 0;
  if (!p || n < 69 || n > MAX_IDENTITY || !c->unix_time || omc_ticket_read(t, p, n) ||
      t->not_after < c->unix_time || !c->profile || strcmp(t->profile, c->profile) ||
      !c->mode || strcmp(t->mode, c->mode) || t->n_seats != c->roster.n_ports ||
      omc_verify(c->issuer, "omc1 ticket", p, n - 69, p + n - 64)) return 1;
  s->n_equiv = omc_equiv_read(c->equiv, s->equiv, s->group);
  if ((c->equiv && *c->equiv && !s->n_equiv) || !allowed_fp1(s, t->fingerprint, 1) ||
      !allowed_fp1(s, c->fingerprint, s->self)) return 1;
  for (i = 1; i <= 4; ++i)
    if (next_field(&p, &n, &v, &len) != i) return 1;
  for (i = 0; i < t->n_seats; ++i) {
    const omc_port_v4* o = &c->roster.ports[i];
    teams += o->team_id != OMC_TEAM_NONE;
    if (next_field(&p, &n, &v, &len) != 5 || t->seats[i].machine != o->peer_id ||
        t->seats[i].seat != o->local_seat || t->seats[i].team != o->team_id) return 1;
  }
  /* Known declarations are also understood by the portable verifier.
   * Profile-specific modes are checked by check_pick and check_setup. */
  if ((!strcmp(t->mode, "teams") && teams != t->n_seats) ||
      (!strcmp(t->mode, "ffa") && teams) ||
      (!strcmp(t->mode, "1v1") && (teams || t->n_seats != 2))) return 1;
  if (next_field(&p, &n, &v, &len) != 6 ||
      next_field(&p, &n, &v, &len) != 7 || len != s->roster_len || memcmp(v, s->roster, len) ||
      next_field(&p, &n, &v, &len) != 8 || len != 4 || memcmp(v, s->policy, 4) ||
      next_field(&p, &n, &v, &len) != 9 || len != 32 || memcmp(v, c->commit_digest, 32) ||
      next_field(&p, &n, &v, &len) != 15 || len != 64 || n) return 1;
  s->raw_ticket = (uint8_t*)copy(c->ticket, c->ticket_len);
  s->ticket_len = c->ticket_len;
  omc_sha256(c->ticket, c->ticket_len, s->ticket_hash);
  return !s->raw_ticket;
}

static int seats1(const omc_session_v4* s, int i, uint64_t when) {
  const omc_identity* id = &s->peer[i].id;
  int j, k = 0;
  if (id->n_seats != bits(s->status.roster.port_mask[i])) return 1;
  for (j = 0; j < s->ticket.n_seats; ++j) {
    if (s->ticket.seats[j].machine != i) continue;
    if (memcmp(id->seats[k].player, s->ticket.seats[j].player, 32) ||
        omc_seat_check(&id->seats[k], s->ticket.profile, id->session.id, (uint8_t)k, when)) return 1;
    ++k;
  }
  return 0;
}

static uint64_t seconds1(const omc_session_v4* s) {
  uint64_t age = s->clock_started ? (s->now - s->born) / 1000000 : 0;
  return age > UINT64_MAX - s->unix_time ? UINT64_MAX : age + s->unix_time;
}

static uint32_t confirmed1(const omc_session_v4* s) {
  uint32_t f = UINT32_MAX;
  int i;
  for (i = 0; i < s->count; ++i)
    if (s->status.peers[i].next_input < f) f = s->status.peers[i].next_input;
  return f;
}

static omc_event_v4* event1(omc_session_v4* s, int type, int peer) {
  /* Protocol transitions are one-shot. Stream notifications coalesce on
   * update, and a plan contains at most MAX_PREDICTION + 1 advances. */
  omc_event_v4* e = &s->events[s->n_events++];
  memset(e, 0, sizeof *e);
  e->struct_size = sizeof *e;
  e->type = (uint32_t)type, e->peer_id = (uint8_t)peer, e->confirmed = confirmed1(s);
  memcpy(e->roster_hash, s->status.roster_hash, 32);
  memcpy(e->setup_hash, s->status.setup_hash, 32);
  return e;
}

static void fail1(omc_session_v4* s, int reason, int peer, int detail) {
  if (s->terminal || s->complete || s->failure >= reason) return;
  s->failure = (uint8_t)reason, s->culprit = (uint8_t)peer;
  s->status.admission_error = (uint8_t)detail;
  s->status.reason = reason == 3 ? "update_required" : reason == 2 ? "desync" : "void_all";
  s->status.state = "over";
}

static void reject1(omc_session_v4* s, int i, int detail) { fail1(s, 3, i, detail); }
void omc_leave_v4(omc_session_v4* s) {
  if (s) fail1(s, 1, OMC_NO_PEER, 0);
}

static int phase1(int type) {
  return type != T_HELLO && type != T_PROPOSAL && type != T_SYNC && type != T_LEAVE && type != T_SELECT;
}

static void send1(omc_session_v4* s, int i, int type, int flags, const void* data, size_t n) {
  uint8_t b[PACKET], mac[32];
  peer1* p = &s->peer[i];
  memcpy(b, "OMC1", 4);
  b[4] = type == T_HELLO || !s->connected ? 0 : s->status.minor;
  b[5] = (uint8_t)type, b[6] = (uint8_t)flags, b[7] = (uint8_t)phase1(type);
  memcpy(b + 8, s->ticket.id, 8);
  put32(b + 16, ++p->seq), put32(b + 20, s->status.peers[i].next_control);
  b[24] = s->self, b[25] = (uint8_t)i;
  memcpy(b + HEAD1, data, n);
  omc_hmac_sha256(p->tx_key, 32, b, HEAD1 + n, mac);
  memcpy(b + HEAD1 + n, mac, MAC);
  p->ack_due = 0;
  s->cb.send(s->cb.ctx, (uint8_t)i, b, HEAD1 + n + MAC);
}

/* Every destination gets the same ordered controls. Store the payload once,
 * retain through the minimum ACK, and run each send window independently. */
static int broadcast1(omc_session_v4* s, int type, const body* b) {
  size_t off = 0;
  if (b->bad || !b->n || b->n > MAX_MESSAGE) goto bad;
  while (off < b->n) {
    part* q;
    size_t len = b->n - off;
    if (len > FRAGMENT1) len = FRAGMENT1;
    if (s->pieces == UINT32_MAX || !(q = (part*)calloc(1, sizeof *q))) goto bad;
    q->seq = s->pieces++, q->type = (uint8_t)type, q->len = (uint16_t)len;
    memcpy(q->data, b->p + off, len);
    off += len;
    q->flags = off == b->n ? F_LAST : 0;
    if (s->tail) s->tail->next = q;
    else s->out = q;
    s->tail = q;
  }
  return 0;
bad:
  omc_leave_v4(s);
  return 1;
}

static void flush1(omc_session_v4* s, int i, int force) {
  peer1* p = &s->peer[i];
  omc_peer_status_v4* st = &s->status.peers[i];
  part* q;
  uint64_t wait = s->now - p->rtt_at <= 3 * SYNC_US ? st->rtt_us * 3ull / 2 : 0;
  int retry = force || s->now >= p->retry;
  for (q = s->out; q; q = q->next) {
    uint8_t buf[BODY1];
    if (q->seq < st->acked_control) continue;
    if (q->seq - st->acked_control >= 16) break;
    if (!retry && q->seq < p->sent) continue;
    if (q->seq == st->acked_control) p->retry = s->now + (wait > 50000 ? wait : 50000);
    if (q->seq == p->sent) ++p->sent;
    put32(buf, q->seq);
    memcpy(buf + 4, q->data, q->len);
    send1(s, i, q->type, q->flags, buf, q->len + 4u);
  }
}

static void acknowledge1(omc_session_v4* s, int i, uint32_t ack) {
  omc_peer_status_v4* st = &s->status.peers[i];
  uint32_t low = ack;
  int j;
  if (ack <= st->acked_control || ack > s->peer[i].sent) return;
  st->acked_control = ack;
  s->peer[i].ack_changed = 1;
  if (s->result_end || s->pieces - ack >= RING / 2) s->peer[i].pending_at = s->now;
  for (j = 0; j < s->count; ++j)
    if (j != s->self && s->status.peers[j].acked_control < low) low = s->status.peers[j].acked_control;
  while (s->out && s->out->seq < low) {
    part* q = s->out;
    s->out = q->next;
    free(q);
  }
  if (!s->out) s->tail = NULL;
}

static void desync1(omc_session_v4* s, int i, uint32_t frame, uint64_t mine, uint64_t theirs, int tell) {
  if (s->failure > 2 || s->terminal || s->complete || s->desync.type) return;
  s->desync.type = OMC_DESYNC, s->desync.peer_id = (uint8_t)i, s->desync.frame = frame;
  s->desync.mine = mine, s->desync.theirs = theirs;
  if (tell) {
    body b = {0};
    field_u(&b, 1, frame, 4), field_u(&b, 2, mine, 8), field_u(&b, 3, theirs, 8);
    field_u(&b, 4, i, 1);
    broadcast1(s, T_DESYNC, &b);
    free(b.p);
  }
  fail1(s, 2, i, 0);
}

static void farewell1(omc_session_v4* s) {
  int i, j;
  for (j = 0; j < 3; ++j)
    for (i = 0; i < s->count; ++i) {
      if (i == s->self) continue;
      if (s->failure == 2 && s->desync.type) flush1(s, i, 1);
      send1(s, i, T_LEAVE, 0, &s->failure, 1);
    }
}

/* All non-ticket control lists have unique keys. Check the order even
 * for optional extensions. Hash the original, unabridged message. */
typedef struct { const uint8_t* v[19]; uint32_t n[19]; } fields1;
#define KEY1(k) (1u << (k))
static int parse1(fields1* f, const uint8_t* b, size_t n, unsigned required, unsigned optional) {
  int k, last = 0;
  const uint8_t* v;
  uint32_t len;
  memset(f, 0, sizeof *f);
  while ((k = next_field(&b, &n, &v, &len))) {
    if (k <= last) return 1;
    last = k;
    if (optional && k >= 128) continue;
    if (k > 18 || !((required | optional) & KEY1(k))) return 1;
    required &= ~KEY1(k);
    f->v[k] = v, f->n[k] = len;
  }
  return n || required;
}
static int same1(const fields1* f, int key, const void* data, size_t len) {
  return f->n[key] == len && (!len || !memcmp(f->v[key], data, len));
}

static int offer1(omc_session_v4* s, const omc_config_v4* c) {
  peer1* me = &s->peer[s->self];
  body b = {0}, id = {0};
  uint8_t pair[96], time[12];
  int j, bad;
  field(&id, 1, me->id.session.id, 32), field(&id, 2, me->id.nonce, 16);
  for (j = 0; j < me->id.n_seats; ++j) {
    omc_seat* seat = &me->id.seats[j];
    uint8_t d[104];
    memcpy(d, seat->player, 32), put64(d + 32, seat->not_after), memcpy(d + 40, seat->delegation, 64);
    field(&id, 3, d, sizeof d);
  }
  field_u(&b, 1, OMC_WIRE_MINOR_V4, 1);
  field(&b, 2, c->profile, strlen(c->profile));
  memcpy(pair, c->fingerprint, 32), memcpy(pair + 32, c->mode, strlen(c->mode));
  field(&b, 3, pair, 32 + strlen(c->mode));
  field(&b, 4, me->build, strlen(me->build)), field(&b, 5, me->name, strlen(me->name));
  field_u(&b, 7, s->delay, 1), field_u(&b, 8, c->max_prediction, 1);
  if (s->n_equiv) field(&b, 9, s->group, 32);
  if (*s->release) field(&b, 10, s->release, strlen(s->release));
  field_u(&b, 11, c->shared_picks, 1);
  put16(pair, c->input_bytes), memcpy(pair + 2, s->schema, strlen(s->schema));
  field(&b, 12, pair, 2 + strlen(s->schema));
  field(&b, 13, s->picks_schema, strlen(s->picks_schema));
  field(&b, 14, s->status.roster_hash, 32), field(&b, 15, s->ticket_hash, 32);
  field(&b, 16, id.p, id.n);
  put32(time, s->first), put32(time + 4, s->frame_us), put32(time + 8, s->every);
  field(&b, 17, time, 12), field(&b, 18, s->policy, 4);
  bad = id.bad || broadcast1(s, T_HELLO, &b);
  if (!bad) omc_sha256(b.p, b.n, s->transcript[s->self]);
  free(id.p), free(b.p);
  return bad;
}

static int hello1(omc_session_v4* s, int i, const uint8_t* b, size_t n) {
  peer1* p = &s->peer[i];
  fields1 f;
  int j;
  const unsigned required = KEY1(1)|KEY1(2)|KEY1(3)|KEY1(4)|KEY1(5)|KEY1(7)|KEY1(8)|
      KEY1(11)|KEY1(12)|KEY1(13)|KEY1(14)|KEY1(15)|KEY1(16)|KEY1(17)|KEY1(18);
  if (parse1(&f, b, n, required, KEY1(9)|KEY1(10)) || f.n[1] != 1 ||
      f.n[4] > 64 || !f.n[5] || f.n[5] > 32 || f.n[7] != 1 || *f.v[7] > MAX_DELAY ||
      f.n[8] != 1 || *f.v[8] > MAX_PREDICTION) return OMC_ADMIT_VERSION;
  if (!same1(&f, 2, s->ticket.profile, strlen(s->ticket.profile))) return OMC_ADMIT_PROFILE;
  if (f.n[3] != 32 + strlen(s->ticket.mode) ||
      memcmp(f.v[3] + 32, s->ticket.mode, f.n[3] - 32)) return OMC_ADMIT_MODE;
  if (!allowed_fp1(s, f.v[3], i) || (s->n_equiv ? !same1(&f, 9, s->group, 32) : !!f.v[9]))
    return OMC_ADMIT_FINGERPRINT;
  if (*s->release ? !same1(&f, 10, s->release, strlen(s->release)) : !!f.v[10]) return OMC_ADMIT_RELEASE;
  if (f.n[11] != 1 || *f.v[11] != s->status.shared_picks ||
      !same1(&f, 13, s->picks_schema, strlen(s->picks_schema))) return OMC_ADMIT_PICKS;
  if (f.n[12] != 2 + strlen(s->schema) || get16(f.v[12]) != s->width ||
      memcmp(f.v[12] + 2, s->schema, f.n[12] - 2) || f.n[17] != 12 ||
      get32(f.v[17]) != s->first || get32(f.v[17] + 4) != s->frame_us ||
      get32(f.v[17] + 8) != s->every) return OMC_ADMIT_INPUT;
  if (!same1(&f, 14, s->status.roster_hash, 32)) return OMC_ADMIT_ROSTER;
  if (!same1(&f, 18, s->policy, 4)) return OMC_ADMIT_POLICY;
  if (!same1(&f, 15, s->ticket_hash, 32) ||
      f.n[16] != 58u + 109u * bits(s->status.roster.port_mask[i]) ||
      omc_identity_read(&p->id, f.v[16], f.n[16]) || seats1(s, i, seconds1(s))) return OMC_ADMIT_TICKET;
  for (j = 0; j < s->count; ++j)
    if (s->status.peers[j].connected && (!memcmp(s->peer[j].id.session.id, p->id.session.id, 32) ||
        !memcmp(s->peer[j].id.nonce, p->id.nonce, 16))) return OMC_ADMIT_TICKET;
  words(p->build, sizeof p->build, f.v[4], f.n[4]);
  words(p->name, sizeof p->name, f.v[5], f.n[5]);
  if (blank(p->name)) strcpy(p->name, "Player");
  memcpy(p->fingerprint, f.v[3], 32);
  omc_sha256(b, n, s->transcript[i]);
  if (*f.v[1] < s->status.minor) s->status.minor = *f.v[1];
  if (*f.v[8] < s->status.max_prediction) s->status.max_prediction = *f.v[8];
  s->status.peers[i].connected = 1;
  for (j = 0; j < s->count; ++j)
    if (!s->status.peers[j].connected) return 0;
  if (seconds1(s) > s->ticket.not_after) return OMC_ADMIT_TICKET;
  for (j = 0; j < s->count; ++j)
    if (seats1(s, j, seconds1(s))) return OMC_ADMIT_TICKET;
  s->connected = 1, s->status.state = "choosing";
  event1(s, OMC_CONNECTED, OMC_NO_PEER)->text = s->ticket.mode;
  return 0;
}

static int check_pick1(omc_session_v4* s, int i, const void* bytes, size_t len, int final) {
  omc_pick_v4 pick = {(uint8_t)i, (const uint8_t*)bytes, len};
  return len > MAX_PICKS || (!bytes && len) ||
         s->cb.check_pick(s->cb.ctx, &s->status.roster, &pick, final);
}

static void proposal1(omc_session_v4* s, int i, const body* b, const void* bytes, size_t len) {
  peer1* p = &s->peer[i];
  if (len) memcpy(p->picks, bytes, len);
  s->picks[i].len = len, p->preview_new = 0;
  s->status.peers[i].proposed = 1;
  omc_sha256(b->p, b->n, s->transcript[i] + 32);
  if (!s->proposed++) s->first_pick = s->now;
  if (s->proposed == s->count) {
    s->all_picks = s->now;
    omc_sha256(s->transcript, 64u * s->count, s->group_hash);
  }
  if (i != s->self) {
    omc_event_v4* e = event1(s, OMC_PROPOSAL, i);
    e->data = p->picks, e->len = len;
  }
}

int omc_select_v4(omc_session_v4* s, const void* bytes, size_t len) {
  peer1* p;
  if (!s || !s->connected || s->failure || s->status.peers[s->self].proposed ||
      check_pick1(s, s->self, bytes, len, 0)) return 1;
  p = &s->peer[s->self];
  if (p->serial && len == p->preview_len && (!len || !memcmp(p->preview, bytes, len))) return 0;
  if (p->serial == UINT32_MAX) return 1;
  if (len) memcpy(p->preview, bytes, len);
  p->preview_len = len, p->preview_new = 1, ++p->serial;
  return 0;
}

int omc_propose_v4(omc_session_v4* s, const void* bytes, size_t len) {
  body b = {0};
  if (!s || !s->connected || s->failure || s->status.peers[s->self].proposed) return 1;
  if (check_pick1(s, s->self, bytes, len, 1)) {
    reject1(s, OMC_NO_PEER, OMC_ADMIT_PICKS);
    return 1;
  }
  field(&b, 5, bytes, len);
  if (!broadcast1(s, T_PROPOSAL, &b)) proposal1(s, s->self, &b, bytes, len);
  free(b.p);
  return !!s->failure;
}

static int setup1(omc_session_v4* s, const body* b, const void* data, size_t len, uint64_t start) {
  omc_event_v4* e;
  int i;
  if (!start || start > s->ticket.not_after || seconds1(s) > s->ticket.not_after) return OMC_ADMIT_TICKET;
  for (i = 0; i < s->count; ++i)
    if (seats1(s, i, start)) return OMC_ADMIT_TICKET;
  if (b->bad || !data || !len || len > SETUP_MAX1 ||
      s->cb.check_setup(s->cb.ctx, &s->status.roster, s->picks, s->count, data, len, NULL, 0))
    return OMC_ADMIT_SETUP;
  s->initial = (uint8_t*)copy(data, len);
  if (!s->initial) return OMC_ADMIT_SETUP;
  s->initial_len = len, s->start = start;
  omc_sha256(b->p, b->n, s->setup_digest);
  s->status.state = "loading", s->status.peers[0].accepted = 1;
  s->peer[0].accepted_at = s->setup_at = s->now;
  e = event1(s, OMC_SETUP, 0);
  e->data = s->initial, e->len = len;
  return 0;
}

int omc_setup_v4(omc_session_v4* s, const void* data, size_t len) {
  body b = {0};
  int error = OMC_ADMIT_SETUP;
  if (!s || s->self || s->failure || s->initial || s->proposed != s->count) return 1;
  if (data && len && len <= SETUP_MAX1) {
    uint64_t start = seconds1(s);
    field(&b, 1, s->roster, s->roster_len), field(&b, 2, s->policy, 4);
    field(&b, 3, s->ticket_hash, 32), field(&b, 4, s->group_hash, 32);
    field(&b, 5, data, len), field_u(&b, 16, start, 8);
    error = setup1(s, &b, data, len, start);
  }
  if (error) reject1(s, OMC_NO_PEER, error);
  else broadcast1(s, T_SETUP, &b);
  free(b.p);
  return !!s->failure;
}

static void setup_hash1(const omc_session_v4* s, const void* data, size_t len, uint8_t hash[32]) {
  uint8_t buf[74];
  memcpy(buf, "omc1 setup", 10), memcpy(buf + 10, s->setup_digest, 32);
  omc_sha256(data, len, buf + 42);
  omc_sha256(buf, sizeof buf, hash);
}

static int barrier1(omc_session_v4* s, const void* data, size_t len, const uint8_t* expected) {
  uint8_t ports[OMC_MAX_PORTS], hash[32];
  char fp[65];
  int i;
  omc_record* r;
  if (!data || !len || len > SETUP_MAX1) return OMC_ADMIT_SETUP;
  setup_hash1(s, data, len, hash);
  if ((expected && memcmp(hash, expected, 32)) ||
      s->cb.check_setup(s->cb.ctx, &s->status.roster, s->picks, s->count, data, len,
                        s->initial, s->initial_len)) return OMC_ADMIT_SETUP;
  memcpy(s->status.setup_hash, hash, 32);
  for (i = 0; i < s->ticket.n_seats; ++i) ports[i] = s->status.roster.ports[i].port;
  for (i = 0; i < 32; ++i) sprintf(fp + 2*i, "%02x", s->peer[s->self].fingerprint[i]);
  s->record = r = omc_record_new();
  if (!r || omc_record_set(r, "contract", "omc-1") ||
      omc_record_set(r, "profile", s->ticket.profile) || omc_record_set(r, "mode", s->ticket.mode) ||
      omc_record_set(r, "build", s->peer[s->self].build) || omc_record_set(r, "fingerprint", fp) ||
      omc_record_set_setup(r, data, len) ||
      omc_record_input_format(r, s->first, ports, s->ticket.n_seats, s->width)) return OMC_ADMIT_SETUP;
  if (s->self) {
    omc_event_v4* e = event1(s, OMC_BARRIER, 0);
    e->data = omc_record_setup(r, &e->len);
  }
  return 0;
}

int omc_barrier_v4(omc_session_v4* s, const void* data, size_t len) {
  body b = {0};
  if (!s || s->self || s->failure || !s->initial || s->record) return 1;
  if (barrier1(s, data, len, NULL)) reject1(s, OMC_NO_PEER, OMC_ADMIT_SETUP);
  else {
    field(&b, 1, s->status.setup_hash, 32), field(&b, 5, data, len);
    broadcast1(s, T_BARRIER, &b);
    free(b.p);
  }
  return !!s->failure;
}

static void accepted1(omc_session_v4* s, int i) {
  if (!s->status.peers[i].accepted) s->peer[i].accepted_at = s->now;
  s->status.peers[i].accepted = 1;
}

int omc_accept_v4(omc_session_v4* s) {
  body b = {0};
  if (!s || !s->self || s->failure || !s->initial || s->status.peers[s->self].accepted) return 1;
  field(&b, 1, s->setup_digest, 32);
  if (!broadcast1(s, T_ACCEPT, &b)) accepted1(s, s->self);
  free(b.p);
  return !!s->failure;
}

static void ready1(omc_session_v4* s, int i) {
  accepted1(s, i);
  s->status.peers[i].ready = 1;
  if (!i) s->host_ready = s->now;
  event1(s, OMC_PEER_READY_V4, i);
}

int omc_ready_v4(omc_session_v4* s, uint64_t l1) {
  body* a;
  int i;
  if (!s || s->failure || !s->record || s->ready.n) return 1;
  a = &s->match;
  field_u(a, 1, 2, 1);
  field(a, 2, s->ticket.profile, strlen(s->ticket.profile));
  field(a, 3, s->ticket.mode, strlen(s->ticket.mode));
  field(a, 4, s->roster, s->roster_len), field(a, 5, s->policy, 4);
  field(a, 6, s->ticket_hash, 32), field(a, 7, s->group_hash, 32);
  field(a, 8, s->status.setup_hash, 32), field_u(a, 9, s->start, 8), field_u(a, 10, l1, 8);
  for (i = 0; i < s->count; ++i) {
    uint8_t peer[81];
    peer[0] = (uint8_t)i;
    memcpy(peer + 1, s->peer[i].id.session.id, 32);
    memcpy(peer + 33, s->peer[i].id.nonce, 16);
    memcpy(peer + 49, s->peer[i].fingerprint, 32);
    field(a, 11, peer, sizeof peer);
  }
  field_u(a, 12, s->status.minor, 1);
  if (s->n_equiv) field(a, 13, s->group, 32);
  if (a->bad) { omc_leave_v4(s); return 1; }
  omc_sha256(a->p, a->n, s->match_hash);
  omc_record_set_start_l1(s->record, l1);
  field_u(&s->ready, 1, l1, 8), field(&s->ready, 2, s->status.setup_hash, 32);
  field(&s->ready, 3, s->match_hash, 32);
  if (!broadcast1(s, T_READY, &s->ready)) ready1(s, s->self);
  return !!s->failure;
}

static int unanimous1(const omc_session_v4* s) {
  int j;
  for (j = 0; j < s->count; ++j)
    if (!s->status.peers[j].ready) return 0;
  return 1;
}

static void start1(omc_session_v4* s) {
  if (!s->self && broadcast1(s, T_GO, &s->ready)) return;
  s->status.state = "playing", s->playing = 1, s->started = s->now;
  event1(s, OMC_GO_V4, 0);
  event1(s, OMC_START, OMC_NO_PEER);
}

#include "session_v4_play.inc"

static int report1(omc_session_v4* s, int i, const uint8_t* b, size_t n) {
  fields1 f;
  if (parse1(&f, b, n, KEY1(1)|KEY1(2)|KEY1(3)|KEY1(4), 0) ||
      f.n[1] != 4 || f.n[2] != 8 || f.n[3] != 8 || f.n[4] != 1 || *f.v[4] >= s->count)
    return OMC_ADMIT_VERSION;
  if (*f.v[4] == s->self) desync1(s, i, get32(f.v[1]), get64(f.v[3]), get64(f.v[2]), 0);
  else desync1(s, *f.v[4], get32(f.v[1]), get64(f.v[2]), get64(f.v[3]), 0);
  return 0;
}

/* A negative return defers the head of this link. Only a different peer
 * (or a local action) can satisfy a missing prerequisite. */
static int dispatch1(omc_session_v4* s, int i, message1* m) {
  omc_peer_status_v4* p = &s->status.peers[i];
  fields1 f;
  body b = {m->data, m->len, m->len, 0};
  if (m->type == T_HELLO) {
    if (p->connected || m->minor) return OMC_ADMIT_VERSION;
    return hello1(s, i, b.p, b.n);
  }
  if (!p->connected) return OMC_ADMIT_VERSION;
  if (!s->connected) return -1;
  if (m->minor != s->status.minor) return OMC_ADMIT_VERSION;
  switch (m->type) {
  case T_PROPOSAL:
    if (p->proposed || parse1(&f, b.p, b.n, KEY1(5), 0) ||
        check_pick1(s, i, f.v[5], f.n[5], 1)) return OMC_ADMIT_PICKS;
    proposal1(s, i, &b, f.v[5], f.n[5]);
    return 0;
  case T_SETUP:
    if (i || s->initial || !p->proposed) return OMC_ADMIT_SETUP;
    if (s->proposed != s->count) return -1;
    if (parse1(&f, b.p, b.n, KEY1(1)|KEY1(2)|KEY1(3)|KEY1(4)|KEY1(5)|KEY1(16), 0) ||
        f.n[16] != 8 || !same1(&f, 4, s->group_hash, 32)) return OMC_ADMIT_SETUP;
    if (!same1(&f, 1, s->roster, s->roster_len)) return OMC_ADMIT_ROSTER;
    if (!same1(&f, 2, s->policy, 4)) return OMC_ADMIT_POLICY;
    if (!same1(&f, 3, s->ticket_hash, 32)) return OMC_ADMIT_TICKET;
    return setup1(s, &b, f.v[5], f.n[5], get64(f.v[16]));
  case T_ACCEPT:
    if (!i || !p->proposed || p->accepted) return OMC_ADMIT_SETUP;
    if (!s->initial) return -1;
    if (parse1(&f, b.p, b.n, KEY1(1), 0) || !same1(&f, 1, s->setup_digest, 32)) return OMC_ADMIT_SETUP;
    accepted1(s, i);
    return 0;
  case T_BARRIER:
    if (i || !s->initial || s->record || parse1(&f, b.p, b.n, KEY1(1)|KEY1(5), 0) ||
        f.n[1] != 32) return OMC_ADMIT_SETUP;
    return barrier1(s, f.v[5], f.n[5], f.v[1]);
  case T_READY:
  case T_GO:
    if (!p->proposed || (!i && !s->record) || (m->type == T_GO && (i || !p->ready || s->playing)) ||
        (m->type == T_READY && p->ready)) return OMC_ADMIT_SETUP;
    if (!s->ready.n) return -1;
    if (parse1(&f, b.p, b.n, KEY1(1)|KEY1(2)|KEY1(3), 0) || f.n[1] != 8 ||
        !same1(&f, 2, s->status.setup_hash, 32) || f.n[3] != 32) return OMC_ADMIT_SETUP;
    if (get64(f.v[1]) != get64(s->ready.p + 5)) {
      desync1(s, i, s->first, get64(s->ready.p + 5), get64(f.v[1]), 1);
      return 0;
    }
    if (!same1(&f, 3, s->match_hash, 32)) return OMC_ADMIT_SETUP;
    if (m->type == T_READY) ready1(s, i);
    else if (!unanimous1(s)) return -1;
    else start1(s);
    return 0;
  case T_DESYNC: return report1(s, i, b.p, b.n);
  default: /* HASH, RESULT, RECEIPT */
    if (!p->ready || (!i && !s->playing)) return OMC_ADMIT_VERSION;
    if (!s->playing) return -1;
    return play_control1(s, i, m->type, b.p, b.n);
  }
}

static void drain1(omc_session_v4* s) {
  int progress, i;
  do {
    progress = 0;
    for (i = 0; i < s->count && !s->failure; ++i) {
      peer1* p = &s->peer[i];
      message1* m = p->first;
      int err;
      if (!m || (err = dispatch1(s, i, m)) < 0) continue;
      if (err) reject1(s, i, err);
      p->first = m->next;
      if (!p->first) p->last = NULL;
      p->retained -= m->len;
      free(m);
      progress = 1;
    }
    if (!s->failure && !s->self && !s->playing && unanimous1(s)) {
      start1(s);
      progress = 1;
    }
  } while (progress && !s->failure);
}

static void piece1(omc_session_v4* s, int i, int type, int minor, int last, const uint8_t* b, size_t n) {
  peer1* p = &s->peer[i];
  omc_peer_status_v4* st = &s->status.peers[i];
  message1* m = p->partial;
  size_t len = m ? m->len : 0;
  if (n <= 4 || (!last && n != BODY1)) goto bad;
  p->ack_due = 1;
  if (get32(b) != st->next_control) return;
  n -= 4;
  if (st->next_control == UINT32_MAX || len + n > MAX_MESSAGE ||
      (m && (m->type != type || m->minor != minor))) goto bad;
  if (p->retained + n > MAX_MESSAGE) return; /* backpressure, no ACK advance */
  if (!m || len + n > p->cap) {
    size_t cap = last ? len + n : 2 * (len + n);
    if (cap > MAX_MESSAGE) cap = MAX_MESSAGE;
    m = (message1*)realloc(m, sizeof *m + cap);
    if (!m) { omc_leave_v4(s); return; }
    p->partial = m, p->cap = cap;
    m->type = (uint8_t)type, m->minor = (uint8_t)minor, m->next = NULL;
  }
  memcpy(m->data + len, b + 4, n);
  m->len = len + n, p->retained += n;
  ++st->next_control;
  if (last) {
    if (p->last) p->last->next = m;
    else p->first = m;
    p->last = m, p->partial = NULL, p->cap = 0;
    drain1(s);
  }
  return;
bad:
  reject1(s, i, OMC_ADMIT_VERSION);
}

int omc_get_slack_v4(const omc_session_v4* s, uint8_t i, omc_slack* out) {
  if (!s || !out || i >= s->count || i == s->self) return -1;
  *out = s->peer[i].arrival.hist;
  return 0;
}

static void sync1(omc_session_v4* s, int i, const uint8_t* b, uint64_t rx) {
  peer1* p = &s->peer[i];
  omc_peer_status_v4* st = &s->status.peers[i];
  uint32_t hold = get32(b + 8);
  p->echo = get32(b), p->echoed = 1, p->echo_at = rx;
  p->other_lead = (float)(int32_t)get32(b + 12) / 1000;
  if (hold != UINT32_MAX) {
    uint32_t t = (uint32_t)rx - get32(b + 4) - hold;
    if (t >= GONE_US) return;
    st->rtt_us = p->have_rtt && fresh1(rx, p->rtt_at)
        ? st->rtt_us + (uint32_t)(((int32_t)t - (int32_t)st->rtt_us) / 8) : t;
    p->have_rtt = 1, p->rtt_at = rx;
    p->recent[p->samples++ % OMC_RTT_KEPT] = t;
  }
}

static void link1(omc_session_v4* s, int i, uint8_t path, uint8_t state) {
  omc_peer_status_v4* st = &s->status.peers[i];
  if (st->path != path || st->link_state != state) s->peer[i].changed = 1;
  st->path = path, st->link_state = state;
}

int omc_receive_v4(omc_session_v4* s, uint8_t i, uint8_t path, const void* packet, size_t len, uint64_t now) {
  const uint8_t *h = (const uint8_t*)packet, *b;
  peer1* p;
  omc_peer_status_v4* st;
  uint8_t mac[32], diff = 0;
  uint32_t seq, back;
  int type, minor, flags, j;
  size_t n;
  int legacy;
  if (!s || s->terminal || i >= s->count || i == s->self || !h || len < HEAD + MAC ||
      len > PACKET || memcmp(h, "OMC", 3)) return 0;
  p = &s->peer[i], st = &s->status.peers[i];
  /* A forced old-pool offer has a 24-byte header. Authenticate it with
   * the pair's legacy derivation only to reject, never to select a link. */
  legacy = !s->connected && h[3] == '0' && h[5] == T_HELLO && !memcmp(h + 8, p->legacy_id, 8);
  if (!legacy && (len < HEAD1 + MAC || memcmp(h + 8, s->ticket.id, 8) ||
                  h[24] != i || h[25] != s->self)) return 0;
  omc_hmac_sha256(legacy ? p->legacy_key : p->rx_key, 32, h, len - MAC, mac);
  for (j = 0; j < MAC; ++j) diff |= mac[j] ^ h[len - MAC + j];
  if (diff) return 0;
  if (legacy) { reject1(s, i, OMC_ADMIT_VERSION); return 1; }
  seq = get32(h + 16), back = seq - p->top;
  if (!p->seen || (back && back < 0x80000000u)) {
    p->seen = back >= 64 ? 0 : p->seen << back;
    p->top = seq, back = 0;
  } else {
    back = p->top - seq;
    if (back >= 64 || (p->seen >> back & 1)) return 0;
  }
  p->seen |= 1ull << back;
  if (now > s->now) s->now = now;
  if (!p->heard) p->contact = s->now;
  p->heard = 1, st->last_rx_us = s->now;
  link1(s, i, path, OMC_LINK_UP);
  minor = h[4], type = h[5], flags = h[6], b = h + HEAD1, n = len - HEAD1 - MAC;
  if (h[3] != '1' || h[7] != phase1(type) || (type == T_HELLO && minor) ||
      (s->connected && type != T_HELLO && minor != s->status.minor &&
       !(!minor && (type == T_SYNC || type == T_LEAVE))) ||
      (flags && (flags != F_LAST || type > T_RECEIPT)) ||
      (type < 1 || (type > T_RECEIPT && (type < T_INPUT || type > T_SELECT)))) {
    reject1(s, i, OMC_ADMIT_VERSION);
    return 1;
  }
  if (type == T_LEAVE) {
    if (n != 1 || !*b || *b > 3) reject1(s, i, OMC_ADMIT_VERSION);
    else fail1(s, *b, i, *b == 3 ? OMC_ADMIT_VERSION : 0);
    return 1;
  }
  if (s->complete) {
    if (type <= T_RECEIPT && s->now - s->ended <= GONE_US) p->ack_due = 1;
    return 1;
  }
  if (s->failure) {
    if (type == T_DESYNC && flags == F_LAST && n > 4 && get32(b) == st->next_control &&
        s->failure <= 2) report1(s, i, b + 4, n - 4);
    return 1;
  }
  if (type <= T_RECEIPT) piece1(s, i, type, minor, flags, b, n);
  else if (type == T_INPUT) {
    if (!input1(s, i, b, n, now)) return 0;
  } else if (type == T_SYNC) {
    if (n != 16) return 0;
    sync1(s, i, b, now);
  } else {
    if (!s->connected || s->initial || st->proposed || n < 4 || get32(b) <= p->serial ||
        check_pick1(s, i, b + 4, n - 4, 0)) return 0;
    p->serial = get32(b), p->preview_len = n - 4, p->preview_new = 1;
    memcpy(p->preview, b + 4, n - 4);
  }
  if (!s->failure) acknowledge1(s, i, get32(h + 20));
  return 1;
}

/* Per-link deadlines. A SYNC renews contact but cannot pay off a blocked
 * stream, supply a checkpoint, or acknowledge a different destination. */
static int timeout1(omc_session_v4* s, int i, uint64_t step) {
  peer1* p = &s->peer[i];
  omc_peer_status_v4* st = &s->status.peers[i];
  int pending;
  if (!p->heard) return s->now - s->born >= s->meet;
  if (s->now - st->last_rx_us >= GONE_US) return 1;
  if (s->now - st->last_rx_us >= SLOW_US && st->link_state != OMC_LINK_SLOW) {
    link1(s, i, st->path, OMC_LINK_SLOW);
    event1(s, OMC_SLOW, i);
  }
  if (!st->connected) return s->now - p->contact >= START_US;
  if (!s->initial) return 0;
  if (!s->playing) {
    if (!st->accepted) return s->status.peers[0].ready && s->now - s->host_ready >= PICK_US;
    if (!st->ready) return s->now - p->accepted_at >= LOAD_US;
    return s->now - s->setup_at >= LOAD_US && unanimous1(s);
  }
  if (st->next_input == s->first) {
    if (!p->warned && s->now - s->started >= SLOW_US) {
      p->warned = 1;
      event1(s, OMC_SLOW, i)->text = "load";
    }
    if (s->now - s->started >= LOAD_US) return 1;
  } else {
    /* Credit only new contiguous rows on this link, after charging the
     * interval they ended. The first row cancels the entire load debt. */
    uint64_t credit = (uint64_t)(st->next_input - p->paid) * FRAME_PAYS;
    if (p->blocked && p->paid != s->first) {
      if (step >= GONE_US + credit - p->stalled) return 1;
      p->stalled += step;
    }
    p->stalled = credit < p->stalled ? p->stalled - credit : 0;
    p->paid = st->next_input;
  }
  /* A later signed checkpoint is retained, but cannot buy more time
   * for a hole in this sender's checkpoint sequence. */
  while (p->progress < s->allocated && (s->checks[p->progress].present & (1u << i))) {
    ++p->progress;
    p->pending_at = s->now;
  }
  pending = p->progress < before1(s, s->finalized) ||
            (s->result_end && (!p->got_result || st->acked_control < s->result_end)) ||
            (s->receipt_end && (!st->signed_result || st->acked_control < s->receipt_end)) ||
            s->pieces - st->acked_control >= RING / 2;
  if (pending && !p->pending) p->pending_at = s->now;
  p->pending = pending;
  return pending && s->now - p->pending_at >= GONE_US;
}

static void notices1(omc_session_v4* s, int i) {
  peer1* p = &s->peer[i];
  omc_peer_status_v4* st = &s->status.peers[i];
  omc_event_v4* e;
  if (p->changed) {
    e = event1(s, OMC_PEER_LINK_V4, i);
    e->path = st->path, e->link_state = st->link_state, p->changed = 0;
  }
  if (p->preview_new && !st->proposed && !s->initial) {
    e = event1(s, OMC_SELECT, i);
    memcpy(s->previews[i], p->preview, p->preview_len);
    e->data = s->previews[i], e->len = p->preview_len, p->preview_new = 0;
  }
  if (p->reported != st->next_input) {
    e = event1(s, OMC_PEER_INPUT_V4, i);
    e->frame = p->reported, e->next_input = p->reported = st->next_input;
  }
  if (p->ack_changed) {
    e = event1(s, OMC_PEER_ACK_V4, i);
    e->acked_control = st->acked_control, e->acked_input = st->acked_input, p->ack_changed = 0;
  }
}

static void transmit1(omc_session_v4* s) {
  peer1* me = &s->peer[s->self];
  int i, preview = !s->status.peers[s->self].proposed && me->serial &&
      (!s->select_sent || s->now - s->select_at >= (me->preview_new ? SELECT_US : SYNC_US));
  for (i = 0; i < s->count; ++i) {
    peer1* p = &s->peer[i];
    if (i == s->self) continue;
    if (!s->complete) {
      flush1(s, i, 0);
      if (s->playing) send_inputs1(s, i);
      if (preview) {
        uint8_t b[4 + MAX_PICKS];
        put32(b, me->serial);
        memcpy(b + 4, me->preview, me->preview_len);
        send1(s, i, T_SELECT, 0, b, me->preview_len + 4);
      }
    }
    if (p->ack_due || (!s->complete && p->heard && s->now - p->sync_at >= SYNC_US)) {
      uint8_t b[16];
      put32(b, (uint32_t)s->now), put32(b + 4, p->echo);
      put32(b + 8, p->echoed ? (uint32_t)(s->now - p->echo_at) : UINT32_MAX);
      put32(b + 12, (uint32_t)(int32_t)(p->lead * 1000));
      p->sync_at = s->now;
      send1(s, i, T_SYNC, 0, b, 16);
    }
  }
  if (preview) me->preview_new = 0, s->select_sent = 1, s->select_at = s->now;
}

static void terminal1(omc_session_v4* s) {
  omc_event_v4* e;
  s->terminal = 1;
  farewell1(s);
  if (s->failure == 2) {
    e = event1(s, OMC_DESYNC, s->desync.type ? s->desync.peer_id : s->culprit);
    e->frame = s->desync.type ? s->desync.frame : s->finalized;
    e->mine = s->desync.mine, e->theirs = s->desync.theirs;
  }
  e = event1(s, s->failure == 3 ? OMC_REJECTED : OMC_VOID_ALL_V4, s->culprit);
  e->admission_error = s->status.admission_error;
  e->text = s->status.reason;
}

static const omc_event_v4* update1(omc_session_v4* s, uint64_t now, size_t* n, int poll) {
  int i;
  uint64_t step;
  if (!n) return NULL;
  *n = 0;
  if (!s || s->terminal) return NULL;
  if (now > s->now) s->now = now;
  if (!s->clock_started) s->clock_started = 1, s->born = s->updated = s->now;
  step = s->now - s->updated, s->updated = s->now;
  if (!s->complete && !s->failure) {
    drain1(s);
    for (i = 0; i < s->count; ++i) {
      if (i == s->self) continue;
      if (timeout1(s, i, step)) {
        link1(s, i, s->status.peers[i].path, OMC_LINK_DOWN);
        fail1(s, 1, i, 0);
      }
      notices1(s, i);
    }
    if (!s->initial && s->proposed && (s->proposed == s->count ?
        s->now - s->all_picks >= LOBBY_US : s->now - s->first_pick >= SECOND_PICK_US)) omc_leave_v4(s);
    if (!s->failure && s->playing) {
      if (!poll) play1(s);
      else if (s->work.timed == s->cursor && s->wrong >= s->cursor) {
        finalize1(s);
        if (!s->failure) decisions1(s);
      }
    }
  }
  if (s->failure) terminal1(s);
  else transmit1(s);
  *n = s->n_events;
  memcpy(s->delivered, s->events, s->n_events * sizeof *s->events);
  s->n_events = 0;
  if (!poll && s->budget && s->work.timed < s->cursor) s->work.stamp = frame_clock1(s);
  return s->delivered;
}

int omc_get_status_v4(const omc_session_v4* s, omc_status_v4* out) {
  omc_stats* st;
  uint32_t k;
  int i;
  if (!out || out->struct_size != sizeof *out || !s) return -1;
  *out = s->status;
  st = &out->stats;
  st->frame = head1(s), st->confirmed = confirmed1(s);
  st->wrong_frames = st->frame - (s->wrong < s->cursor ? s->wrong : s->cursor);
  st->effective_delay = delay1(s);
  st->frames_ahead = slowest1(s, s->now);
  for (k = 0; k < PACE_FLIPS && k < st->pacing_flips; ++k)
    if (s->now - s->pace.flips[(st->pacing_flips - 1 - k) % PACE_FLIPS] < 60000000u)
      ++st->pacing_flips_per_minute;
  for (i = 0; i < s->count; ++i) {
    const peer1* p = &s->peer[i];
    omc_peer_status_v4* q = &out->peers[i];
    uint32_t sorted[OMC_RTT_KEPT], count = p->samples < OMC_RTT_KEPT ? p->samples : OMC_RTT_KEPT;
    if (p->have_head && fresh1(s->now, p->head_at) && p->echoed && fresh1(s->now, p->echo_at))
      q->frames_ahead = lead1(s, i);
    if (!p->have_rtt || !fresh1(s->now, p->rtt_at)) { q->rtt_us = 0; continue; }
    for (k = 0; k < count; ++k) {
      uint32_t j, t = p->recent[(p->samples - count + k) % OMC_RTT_KEPT];
      for (j = k; j && sorted[j - 1] > t; --j) sorted[j] = sorted[j - 1];
      sorted[j] = t;
    }
    if (count) q->rtt_median_us = sorted[(count - 1) / 2];
    if (st->rtt_us >= q->rtt_us && st->rtt_count) continue;
    st->rtt_us = q->rtt_us, st->rtt_count = count, st->rtt_median_us = q->rtt_median_us;
    for (k = 0; k < count; ++k) st->rtt_recent_us[k] = p->recent[(p->samples - count + k) % OMC_RTT_KEPT];
  }
  return 0;
}

const omc_record* omc_session_record_v4(const omc_session_v4* s) { return s ? s->record : NULL; }
const void* omc_session_receipt_v4(const omc_session_v4* s, size_t* len) {
  if (len) *len = s && s->complete ? s->receipt.n : 0;
  return s && s->complete ? s->receipt.p : NULL;
}

void omc_session_free_v4(omc_session_v4* s) {
  int i;
  if (!s) return;
  /* Closing a live session is an intentional departure. A failed
   * constructor or a session never used on the wire has no I/O to drain. */
  if (s->clock_started || s->connected) omc_leave_v4(s);
  if (s->cb.send && s->failure && !s->terminal) farewell1(s);
  if (s->cb.done) s->cb.done(s->cb.ctx);
  for (i = 0; i < s->count; ++i) {
    peer1* p = &s->peer[i];
    while (p->first) {
      message1* m = p->first;
      p->first = m->next;
      free(m);
    }
    free(p->partial), free(p->rows);
  }
  while (s->out) {
    part* q = s->out;
    s->out = q->next;
    free(q);
  }
  free(s->vouchers.p);
  free(s->ready.p), free(s->match.p), free(s->receipt.p), free(s->raw_ticket), free(s->initial);
  free(s->scratch), free(s->used), free(s->checks);
  omc_record_free(s->record);
  crypto_wipe(s, sizeof *s);
  free(s);
}

static int pairs1(omc_session_v4* s, const omc_config_v4* c) {
  uint8_t material[27], mask = (uint8_t)(1u << s->self);
  size_t j;
  if (!c->pairs || c->n_pairs != s->count - 1u) return 1;
  memcpy(material, "omc1 link", 9), memcpy(material + 9, s->ticket.id, 16);
  for (j = 0; j < c->n_pairs; ++j) {
    const omc_pair_v4* pair = c->pairs + j;
    uint8_t id[32], i = pair->peer_id;
    size_t k;
    if (i >= s->count || (mask & (1u << i))) return 1;
    for (k = 0; k < j; ++k)
      if (!crypto_verify32(pair->pair_secret, c->pairs[k].pair_secret)) return 1;
    mask |= (uint8_t)(1u << i);
    omc_hmac_sha256(pair->pair_secret, 32, "omc id", 6, id);
    memcpy(s->peer[i].legacy_id, id, 8);
    omc_hmac_sha256(pair->pair_secret, 32, "omc key", 7, s->peer[i].legacy_key);
    material[25] = s->self, material[26] = i;
    omc_hmac_sha256(pair->pair_secret, 32, material, sizeof material, s->peer[i].tx_key);
    material[25] = i, material[26] = s->self;
    omc_hmac_sha256(pair->pair_secret, 32, material, sizeof material, s->peer[i].rx_key);
  }
  return 0;
}

omc_session_v4* omc_session_new_v4(const omc_config_v4* c, const omc_callbacks_v4* cb) {
  omc_session_v4* s;
  int i;
  peer1* me;
  const omc_policy_v4* policy;
  const char *name, *build;
  if (!c || c->struct_size != sizeof *c || c->roster.struct_size != sizeof c->roster ||
      !cb || cb->struct_size != sizeof *cb || !cb->send || !cb->check_pick || !cb->check_setup ||
      !c->me || c->local_peer >= c->roster.n_peers || !c->input_bytes || !c->frame_us ||
      !c->hash_every || c->first_frame == UINT32_MAX || c->max_prediction > MAX_PREDICTION ||
      c->delay > MAX_DELAY || c->shared_picks > 1 || c->pacing > 1 ||
      !c->input_schema || !omc_schema_valid((const uint8_t*)c->input_schema, strlen(c->input_schema)) ||
      !c->picks_schema || !omc_schema_valid((const uint8_t*)c->picks_schema, strlen(c->picks_schema)) ||
      (c->engine_release && *c->engine_release &&
       !omc_schema_valid((const uint8_t*)c->engine_release, strlen(c->engine_release)))) return NULL;
  s = (omc_session_v4*)calloc(1, sizeof *s);
  if (!s) return NULL;
  s->roster_len = roster1(&c->roster, s->roster);
  if (!s->roster_len) goto bad;
  policy = &c->roster.policy;
  s->policy[0] = policy->drop_policy, s->policy[1] = policy->queue;
  s->policy[2] = policy->friends, s->policy[3] = policy->share_replay;
  s->self = s->status.local_peer = c->local_peer, s->count = c->roster.n_peers;
  s->status.roster = c->roster;
  s->status.struct_size = sizeof s->status, s->status.stats.struct_size = sizeof(omc_stats);
  s->status.major = OMC_WIRE_MAJOR_V4, s->status.minor = OMC_WIRE_MINOR_V4;
  s->status.max_prediction = c->max_prediction, s->status.shared_picks = c->shared_picks;
  s->status.state = "meeting";
  omc_sha256(s->roster, s->roster_len, s->status.roster_hash);
  if (ticket1(s, c) || pairs1(s, c)) goto bad;
  s->automatic = !c->delay;
  s->width = c->input_bytes, s->delay = c->delay, s->every = c->hash_every;
  s->frame_us = c->frame_us, s->meet = c->meet_us < OMC_MEET_US ? OMC_MEET_US : c->meet_us;
  s->unix_time = c->unix_time, s->paced = c->pacing, s->budget = c->resim_budget_us;
  s->cursor = s->finalized = s->first = s->work.timed = c->first_frame;
  s->wrong = UINT32_MAX;
  strcpy(s->schema, c->input_schema), strcpy(s->picks_schema, c->picks_schema);
  if (c->engine_release) strcpy(s->release, c->engine_release);
  for (i = 0; i < OMC_MAX_PEERS; ++i) {
    peer1* p = &s->peer[i];
    omc_peer_status_v4* q = &s->status.peers[i];
    q->struct_size = sizeof *q;
    if (i >= s->count) continue;
    q->peer_id = s->picks[i].peer_id = (uint8_t)i, q->port_mask = c->roster.port_mask[i];
    q->connected = i == s->self, q->name = p->name, q->build = p->build;
    q->next_input = q->acked_input = p->sent_input = p->reported = p->paid = s->first;
    s->picks[i].data = p->picks;
    p->width = bits(q->port_mask) * s->width;
    if (p->width > MAX_ROW || !(p->rows = (uint8_t*)calloc(RING, (size_t)p->width))) goto bad;
    s->row += p->width;
  }
  s->used = (uint8_t*)malloc(RING * (size_t)s->row);
  s->scratch = (uint8_t*)malloc(RING * MAX_ROW);
  if (!s->used || !s->scratch) goto bad;
  omc_sha256_init(&s->inputs);
  me = &s->peer[s->self];
  omc_key_load(&me->id.session, c->me->session.secret);
  if (memcmp(me->id.session.id, c->me->session.id, 32)) goto bad;
  memcpy(me->id.nonce, c->me->nonce, 16);
  me->id.n_seats = c->me->n_seats;
  if (me->id.n_seats != bits(c->roster.port_mask[s->self]) ||
      omc_local_vouchers_v4(&s->vouchers, c->me, &c->roster, s->self)) goto bad;
  for (i = 0; i < me->id.n_seats; ++i) {
    omc_seat* seat = &me->id.seats[i];
    memcpy(seat->player, c->me->seats[i].player, 32);
    memcpy(seat->delegation, c->me->seats[i].delegation, 64);
    seat->not_after = c->me->seats[i].not_after;
  }
  if (seats1(s, s->self, s->unix_time)) goto bad;
  memcpy(me->fingerprint, c->fingerprint, 32);
  name = c->name ? c->name : "Player", build = c->build ? c->build : "";
  words(me->name, sizeof me->name, (const uint8_t*)name, (uint32_t)strlen(name));
  words(me->build, sizeof me->build, (const uint8_t*)build, (uint32_t)strlen(build));
  if (blank(me->name)) strcpy(me->name, "Player");
  if (offer1(s, c)) goto bad;
  s->cb = *cb;
  return s;
bad:
  omc_session_free_v4(s);
  return NULL;
}

const omc_event_v4* omc_session_poll_v4(omc_session_v4* s, uint64_t now, size_t* n) {
  return update1(s, now, n, 1);
}

const omc_event_v4* omc_update_v4(omc_session_v4* s, uint64_t now, size_t* n) {
  return update1(s, now, n, 0);
}

void omc_session_auto_delay_v4(omc_session_v4* s, uint8_t delay) {
  if (s->automatic && (!s->playing || delay > s->delay)) s->delay = delay;
}

void omc_session_refuse_v4(omc_session_v4* s, int detail) { reject1(s, OMC_NO_PEER, detail); }
