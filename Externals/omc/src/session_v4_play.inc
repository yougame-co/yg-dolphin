/* OMC1 shared simulation and signed checkpoints. Included by session_v4.inc.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */

static uint32_t head1(const omc_session_v4* s) {
  return s->work.end > s->cursor ? s->work.end : s->cursor;
}

static uint32_t delay1(const omc_session_v4* s) {
  return s->delay + (s->work.raised && s->delay < MAX_DELAY);
}

int omc_set_delay_v4(omc_session_v4* s, uint8_t frames) {
  if (!s || s->failure || s->complete || frames > MAX_DELAY) return 1;
  s->automatic = 0, s->delay = frames;
  return 0;
}

static void clean1(omc_session_v4* s, int i, uint8_t* row) {
  int j;
  if (!s->cb.clean) return;
  for (j = 0; j < s->ticket.n_seats; ++j) {
    const omc_port_v4* o = &s->status.roster.ports[j];
    if (o->peer_id == i) s->cb.clean(s->cb.ctx, o->port, row + o->local_seat * s->width, s->width);
  }
}

int omc_add_input_v4(omc_session_v4* s, uint8_t port, const void* pad, size_t len) {
  int j;
  if (!s || !s->playing || s->failure || s->complete || !pad || len != s->width) return 1;
  for (j = 0; j < s->ticket.n_seats; ++j) {
    const omc_port_v4* o = &s->status.roster.ports[j];
    if (o->port != port || o->peer_id != s->self) continue;
    memcpy(s->pads + o->local_seat * len, pad, len);
    s->fed |= (uint8_t)(1u << port);
    return 0;
  }
  return 1;
}

/* Prediction and correction share the same port projection. An input at
 * frame zero is valid. Never borrow a row from a different stream. */
static void inputs1(omc_session_v4* s, uint32_t f, uint8_t* dst) {
  int j;
  for (j = 0; j < s->ticket.n_seats; ++j, dst += s->width) {
    const omc_port_v4* o = &s->status.roster.ports[j];
    const peer1* p = &s->peer[o->peer_id];
    uint32_t next = s->status.peers[o->peer_id].next_input;
    if (next == s->first) memset(dst, 0, s->width);
    else memcpy(dst, at(p->rows, p->width, f < next ? f : next - 1) + o->local_seat * s->width, s->width);
  }
}

static int input1(omc_session_v4* s, int i, const uint8_t* b, size_t len, uint64_t rx) {
  peer1* p = &s->peer[i];
  omc_peer_status_v4* st = &s->status.peers[i];
  uint32_t f, head, ack, first, count, end, next = st->next_input;
  size_t w = (size_t)p->width;
  if (!s->playing || len < 13) return 0;
  head = get32(b), ack = get32(b + 4), first = get32(b + 8), count = b[12];
  if (head < s->first || first < s->first || count > UINT32_MAX - first ||
      omc_unpack(b + 13, len - 13, s->scratch, w, w, count)) return 0;
  end = first + count;
  if ((uint64_t)head >= (uint64_t)head1(s) + RING ||
      (count && (uint64_t)first >= (uint64_t)s->cursor + RING / 2)) return 0;
  /* Validate retained overlaps before accepting any part, including its ACK. */
  for (f = first; f < end; ++f) {
    uint8_t* row = s->scratch + (f - first) * w;
    clean1(s, i, row);
    if (f < next && next - f <= RING && memcmp(row, at(p->rows, p->width, f), w)) {
      desync1(s, i, f, 0, 0, 1);
      return 0;
    }
  }
  if (ack > st->acked_input && ack <= p->sent_input) {
    st->acked_input = ack, p->ack_changed = 1;
  }
  if (!p->have_head || head > p->remote_head) {
    p->have_head = 1, p->remote_head = head, p->head_at = rx;
  }
  if (first > next || end <= next) return 1;
  for (f = next; f < end && (uint64_t)f < (uint64_t)s->cursor + RING / 2; ++f) {
    uint8_t* row = s->scratch + (f - first) * w;
    memcpy(at(p->rows, p->width, f), row, w);
    st->next_input = f + 1;
    arrived(&p->arrival, f, head1(s), rx);
    if (f < s->cursor && f < s->wrong) {
      uint8_t expected[OMC_MAX_PORTS * MAX_ROW];
      inputs1(s, f, expected);
      if (memcmp(expected, at(s->used, s->row, f), (size_t)s->row)) s->wrong = f;
    }
  }
  return 1;
}

static void send_inputs1(omc_session_v4* s, int i) {
  peer1* me = &s->peer[s->self];
  omc_peer_status_v4* st = &s->status.peers[i];
  uint32_t f = st->acked_input, tail = s->status.peers[s->self].next_input;
  size_t w = (size_t)me->width;
  int k;
  for (k = 0; k < 4; ++k) {
    uint8_t b[BODY1];
    uint32_t n = tail - f, wrap = RING - (f & (RING - 1));
    size_t len = 0;
    if (n > wrap) n = wrap;
    while (n && !(len = omc_pack(at(me->rows, me->width, f), w, w, n, b + 13, sizeof b - 13))) n /= 2;
    put32(b, head1(s)), put32(b + 4, st->next_input), put32(b + 8, f), b[12] = (uint8_t)n;
    f += n;
    if (f > s->peer[i].sent_input) s->peer[i].sent_input = f;
    send1(s, i, T_INPUT, 0, b, len + 13);
    if (f == tail || !n) break;
  }
}

static int sign1(omc_session_v4* s, int i, const char* purpose, const uint8_t* v, size_t n, uint8_t* sig) {
  uint8_t msg[32 + RESULT_MAX1];
  const omc_key* key = &s->peer[i].id.session;
  memcpy(msg, s->match_hash, 32);
  memcpy(msg + 32, v, n);
  return i == s->self ? omc_sign(key, purpose, msg, 32 + n, sig)
                      : omc_verify(key->id, purpose, msg, 32 + n, sig);
}

/* Number of required checkpoints strictly before the exclusive cursor. */
static uint32_t before1(const omc_session_v4* s, uint32_t cursor) {
  uint32_t first = s->first / s->every + (s->first % s->every != 0);
  return cursor / s->every + (cursor % s->every != 0) - first;
}

static int checkpoint1_add(omc_session_v4* s, int i, const uint8_t* state, uint8_t* sig) {
  uint32_t frame = get32(state);
  size_t k;
  checkpoint1* c;
  int j;
  if (frame < s->first || frame == UINT32_MAX || frame % s->every) return OMC_ADMIT_VERSION;
  k = before1(s, frame);
  if (k >= s->agreed + RING) { omc_leave_v4(s); return 0; }
  if (k >= s->allocated) {
    size_t n = s->allocated * 2 + CHECKS;
    if (n <= k) n = k + 1;
    if (n > SIZE_MAX / sizeof *c || !(c = (checkpoint1*)realloc(s->checks, n * sizeof *c))) {
      omc_leave_v4(s);
      return 0;
    }
    memset(c + s->allocated, 0, (n - s->allocated) * sizeof *c);
    s->allocated = n, s->checks = c;
  }
  c = &s->checks[k];
  if (c->present & (1u << i)) {
    if (memcmp(c->state[i], state, STATE) || memcmp(c->sig[i], sig, 64))
      desync1(s, i, frame, get64(c->state[i] + 4), get64(state + 4), 1);
    return 0;
  }
  memcpy(c->state[i], state, STATE), memcpy(c->sig[i], sig, 64);
  c->present |= (uint8_t)(1u << i);
  if (i != s->self && sign1(s, i, "omc1 hash", state, STATE, sig)) {
    desync1(s, i, frame, get64(c->state[s->self] + 4), get64(state + 4), 1);
    return 0;
  }
  if (!(c->present & (1u << s->self))) return 0;
  for (j = 0; j < s->count; ++j) {
    if (j == s->self || !(c->present & (1u << j))) continue;
    if (memcmp(c->state[j], c->state[s->self], STATE)) {
      desync1(s, j, frame, get64(c->state[s->self] + 4), get64(c->state[j] + 4), 1);
      return 0;
    }
    if (i == j || i == s->self) ++s->status.peers[j].checks_equal;
  }
  if (c->present == (1u << s->count) - 1) {
    ++s->status.stats.checks_equal;
    ++s->status.peers[s->self].checks_equal;
    while (s->agreed < s->allocated && s->checks[s->agreed].present == c->present) ++s->agreed;
  }
  return 0;
}

int omc_add_hash_v4(omc_session_v4* s, uint32_t frame, uint64_t l1) {
  unsigned k = frame % RING;
  if (!s || !s->playing || s->failure || s->complete || frame < s->finalized ||
      frame >= s->cursor || frame % s->every) return 1;
  s->hashes[k].set = 1, s->hashes[k].l1 = l1;
  return 0;
}

static size_t result_len1(const omc_session_v4* s) { return 53u + 10u * s->status.roster.n_ports; }

static int valid_result1(const omc_session_v4* s, const uint8_t* b) {
  int j, k, n = s->ticket.n_seats;
  const uint8_t* rows = s->roster + 2 + s->count;
  if (get32(b) < s->first || get32(b) == UINT32_MAX || b[52] != n) return 0;
  for (j = 0; j < n; ++j) {
    const uint8_t* row = b + 53 + 10*j;
    if (memcmp(row, rows + 4*j, 4) || !row[4] || row[4] > n) return 0;
    if (row[3] != OMC_TEAM_NONE)
      for (k = 0; k < j; ++k)
        if (row[3] == b[56 + 10*k] && row[4] != b[57 + 10*k]) return 0;
  }
  return 1;
}

int omc_finish_v4(omc_session_v4* s, const omc_result_v4* r) {
  uint8_t* b;
  int i;
  if (!s || !r || r->struct_size != sizeof *r || !s->playing || s->failure || s->complete ||
      s->finishing || r->final_frame < s->finalized || r->final_frame >= s->cursor ||
      r->n_ports != s->ticket.n_seats) return 1;
  b = s->peer[s->self].result;
  put32(b, r->final_frame), put64(b + 4, r->final_l1), b[52] = r->n_ports;
  for (i = 0; i < r->n_ports; ++i) {
    const omc_port_result_v4* q = &r->ports[i];
    uint8_t* row = b + 53 + 10*i;
    row[0] = q->owner.port, row[1] = q->owner.peer_id, row[2] = q->owner.local_seat;
    row[3] = q->owner.team_id, row[4] = q->placement, row[5] = q->stocks;
    put32(row + 6, q->damage_bits);
  }
  if (!valid_result1(s, b)) { desync1(s, s->self, r->final_frame, r->final_l1, 0, 1); return 1; }
  s->result = *r, s->finishing = 1;
  return 0;
}

static void finalize1(omc_session_v4* s) {
  uint32_t limit = confirmed1(s);
  int i;
  if (limit > s->work.timed) limit = s->work.timed; /* completed, not just planned */
  if (limit > s->wrong) limit = s->wrong;
  if (s->finishing && limit > s->result.final_frame) limit = s->result.final_frame + 1;
  for (i = 0; i < s->count; ++i)
    if (s->peer[i].got_result && limit > get32(s->peer[i].result))
      limit = get32(s->peer[i].result) + 1;
  while (s->finalized < limit && !s->failure) {
    uint32_t f = s->finalized, k = f % RING;
    uint8_t* row = at(s->used, s->row, f);
    if (f % s->every == 0 && !s->hashes[k].set) { omc_leave_v4(s); return; }
    if (omc_record_add_input(s->record, f, row)) { omc_leave_v4(s); return; }
    omc_sha256_update(&s->inputs, row, (size_t)s->row);
    if (f % s->every == 0) {
      omc_sha256_ctx sha = s->inputs;
      uint8_t state[STATE], sig[64];
      body b = {0};
      put32(state, f), put64(state + 4, s->hashes[k].l1);
      omc_sha256_final(&sha, state + 12);
      if (omc_record_add_hash(s->record, f, s->hashes[k].l1) ||
          sign1(s, s->self, "omc1 hash", state, STATE, sig)) { omc_leave_v4(s); return; }
      field(&b, 1, state, STATE), field(&b, 16, sig, 64);
      if (!broadcast1(s, T_HASH, &b)) checkpoint1_add(s, s->self, state, sig);
      free(b.p);
    }
    ++s->finalized;
  }
}

static void result1(omc_session_v4* s) {
  omc_result_v4* r = &s->result;
  peer1* me = &s->peer[s->self];
  omc_sha256_ctx sha = s->inputs;
  body b = {0};
  omc_sha256_final(&sha, r->inputs_sha256);
  r->input_hash = omc_record_input_hash(s->record, r->final_frame);
  memcpy(me->result + 12, r->inputs_sha256, 32);
  put64(me->result + 44, r->input_hash);
  field(&b, 1, me->result, result_len1(s));
  if (!broadcast1(s, T_RESULT, &b)) me->got_result = 1, s->result_end = s->pieces;
  free(b.p);
}

static void receipt1(omc_session_v4* s) {
  peer1* me = &s->peer[s->self];
  body b = {0};
  uint8_t hash[32];
  if (sign1(s, s->self, "omc1 result", me->result, result_len1(s), me->signature)) {
    omc_leave_v4(s);
    return;
  }
  omc_sha256(me->result, result_len1(s), hash);
  field(&b, 1, s->match_hash, 32), field(&b, 2, hash, 32), field(&b, 16, me->signature, 64);
  if (!broadcast1(s, T_RECEIPT, &b)) {
    s->status.peers[s->self].signed_result = 1;
    s->receipt_end = s->pieces;
  }
  free(b.p);
}

static void complete1(omc_session_v4* s) {
  body* b = &s->receipt;
  omc_result r = {0};
  int i;
  r.final_frame = s->result.final_frame, r.final_l1 = s->result.final_l1;
  r.input_hash = s->result.input_hash, r.n_ports = s->result.n_ports;
  field(b, 1, s->match.p, s->match.n), field(b, 2, s->peer[s->self].result, result_len1(s));
  for (i = 0; i < r.n_ports; ++i) {
    const omc_port_result_v4* q = &s->result.ports[i];
    const omc_seat* seat = &s->peer[q->owner.peer_id].id.seats[q->owner.local_seat];
    uint8_t d[73];
    r.ports[i].port = d[0] = q->owner.port;
    r.ports[i].placement = q->placement, r.ports[i].stocks = q->stocks;
    r.ports[i].damage_bits = q->damage_bits;
    put64(d + 1, seat->not_after), memcpy(d + 9, seat->delegation, 64);
    field(b, 3, d, sizeof d);
  }
  field(b, 4, s->raw_ticket, s->ticket_len);
  for (i = 0; i < s->count; ++i) {
    uint8_t sig[65];
    sig[0] = (uint8_t)i;
    memcpy(sig + 1, s->peer[i].signature, 64);
    field(b, 5, sig, sizeof sig);
  }
  omc_append_vouchers_v4(b, &s->vouchers);
  if (b->bad || omc_record_set_result(s->record, &r)) { omc_leave_v4(s); return; }
  s->complete = 1, s->ended = s->now, s->status.state = "over", s->status.reason = "result";
  event1(s, OMC_RESULT, OMC_NO_PEER)->result = &s->result;
}

/* A sender's result is authoritative only about what *it* observed.
 * Never adopt its end or sign while any local checkpoint is unresolved. */
static void decisions1(omc_session_v4* s) {
  int i, all = 1, signed_all = 1;
  peer1* me = &s->peer[s->self];
  if (s->finishing && s->finalized > s->result.final_frame && !me->got_result) {
    uint32_t f = s->result.final_frame;
    if (!(f % s->every) && s->hashes[f % RING].l1 != s->result.final_l1) {
      desync1(s, s->self, f, s->hashes[f % RING].l1, s->result.final_l1, 1);
      return;
    }
    result1(s);
  }
  for (i = 0; i < s->count && !s->failure; ++i) {
    peer1* p = &s->peer[i];
    const omc_peer_status_v4* st = &s->status.peers[i];
    if (i == s->self) continue;
    if (p->got_result) {
      uint32_t end = get32(p->result);
      if (me->got_result ? memcmp(me->result, p->result, result_len1(s)) != 0 : end < s->finalized)
        desync1(s, i, end, me->got_result ? s->result.final_l1 : 0, get64(p->result + 4), 1);
    }
    if (!p->got_result || st->acked_control < s->result_end) all = 0;
    if (!st->signed_result || st->acked_control < s->receipt_end) signed_all = 0;
  }
  if (s->failure || !me->got_result || !all || s->agreed != before1(s, s->finalized)) return;
  if (!s->receipt_end) receipt1(s);
  else if (signed_all) complete1(s);
}

static int play_control1(omc_session_v4* s, int i, int type, const uint8_t* b, size_t n) {
  fields1 f;
  peer1* p = &s->peer[i];
  if (type == T_HASH) {
    uint8_t sig[64];
    if (parse1(&f, b, n, KEY1(1)|KEY1(16), 0) || f.n[1] != STATE || f.n[16] != 64)
      return OMC_ADMIT_VERSION;
    memcpy(sig, f.v[16], 64);
    return checkpoint1_add(s, i, f.v[1], sig);
  }
  if (type == T_RESULT) {
    if (parse1(&f, b, n, KEY1(1), 0) || f.n[1] != result_len1(s)) return OMC_ADMIT_VERSION;
    if (!valid_result1(s, f.v[1]) || (p->got_result && memcmp(p->result, f.v[1], f.n[1])))
      desync1(s, i, get32(f.v[1]), 0, get64(f.v[1] + 4), 1);
    else if (!p->got_result) {
      memcpy(p->result, f.v[1], f.n[1]);
      p->got_result = 1, p->pending_at = s->now;
    }
  } else {
    uint8_t hash[32], sig[64];
    if (!p->got_result || parse1(&f, b, n, KEY1(1)|KEY1(2)|KEY1(16), 0) ||
        f.n[16] != 64) return OMC_ADMIT_VERSION;
    memcpy(sig, f.v[16], sizeof sig);
    omc_sha256(p->result, result_len1(s), hash);
    if (!same1(&f, 1, s->match_hash, 32) || !same1(&f, 2, hash, 32) ||
        sign1(s, i, "omc1 result", p->result, result_len1(s), sig) ||
        (s->status.peers[i].signed_result && memcmp(sig, p->signature, 64)))
      desync1(s, i, get32(p->result), s->result.final_l1, get64(p->result + 4), 1);
    else if (!s->status.peers[i].signed_result) {
      memcpy(p->signature, sig, 64);
      s->status.peers[i].signed_result = 1, p->pending_at = s->now;
    }
  }
  return 0;
}

static void pressure1(omc_session_v4* s) {
  if (!s->work.raised && s->delay < MAX_DELAY) ++s->status.stats.delay_raises;
  s->work.raised = s->delay < MAX_DELAY;
  s->work.under_since = 0;
  s->pace.ready = 0;
}

static uint64_t frame_clock1(const omc_session_v4* s) {
  return s->cb.frame_clock_us ? s->cb.frame_clock_us(s->cb.ctx) : omc_now_us();
}

void omc_frame_done_v4(omc_session_v4* s, uint32_t frame) {
  if (!s || s->failure || !s->playing || frame != s->work.timed || frame >= s->cursor) return;
  if (!s->budget) ++s->work.timed;
  else if (measure_frame(&s->work, &s->status.stats, s->now, frame_clock1(s))) pressure1(s);
}

static int fresh1(uint64_t now, uint64_t stamp) { return now - stamp <= 3 * SYNC_US; }

static float lead1(const omc_session_v4* s, int i) {
  const peer1* p = &s->peer[i];
  float limit = s->status.max_prediction < 2 ? 2 : s->status.max_prediction;
  float error = p->lead + p->other_lead;
  if (p->other_lead > limit || p->other_lead < -limit || error > 4 || error < -4) return p->lead;
  return (p->lead - p->other_lead) / 2;
}

static float slowest1(const omc_session_v4* s, uint64_t now) {
  int i, all = 1, any = 0;
  float worst = 0;
  for (i = 0; i < s->count; ++i) {
    const peer1* p = &s->peer[i];
    float lead;
    if (i == s->self) continue;
    if (!p->have_head || !p->echoed || !fresh1(now, p->head_at) || !fresh1(now, p->echo_at)) {
      all = 0;
      continue;
    }
    lead = lead1(s, i);
    if (!any || lead > worst) worst = lead;
    any = 1;
  }
  return !all && worst < 0 ? 0 : worst;
}

int32_t omc_take_pacing_us_at_v4(omc_session_v4* s, uint64_t now) {
  if (!s || !s->pace.ready || s->work.timed < s->cursor || s->complete || s->failure ||
      s->finishing || s->wrong < s->cursor) return 0;
  s->pace.ready = 0;
  if (now > s->now) s->now = now;
  return pace_step(&s->pace, &s->status.stats, s->now, s->frame_us, slowest1(s, s->now));
}

static void sample_leads1(omc_session_v4* s) {
  int i;
  for (i = 0; i < s->count; ++i) {
    peer1* p = &s->peer[i];
    float sample;
    uint32_t rtt;
    if (i == s->self || !p->have_head || !fresh1(s->now, p->head_at)) continue;
    rtt = fresh1(s->now, p->rtt_at) ? s->status.peers[i].rtt_us : 0;
    sample = (float)((int64_t)s->cursor - p->remote_head) -
             (float)(s->now - p->head_at + rtt / 2) / (float)s->frame_us;
    if (sample > 8) sample = 8;
    if (sample < -8) sample = -8;
    p->lead += (sample - p->lead) / (s->paced ? 8 : 30);
  }
}

static void advance1(omc_session_v4* s, int replay, int save) {
  uint32_t f = s->cursor++;
  uint8_t* row = at(s->used, s->row, f);
  omc_event_v4* e;
  s->hashes[f % RING].set = 0;
  if (save) event1(s, OMC_SAVE, OMC_NO_PEER)->frame = f;
  inputs1(s, f, row);
  if (!replay) {
    int i;
    for (i = 0; i < s->count; ++i)
      if (i != s->self) started(&s->peer[i].arrival, f, s->status.peers[i].next_input, s->now);
  }
  e = event1(s, OMC_ADVANCE, OMC_NO_PEER);
  e->data = row, e->len = (size_t)s->row, e->frame = f, e->rolling_back = replay;
}

/* Publish while waiting too. A stalled link can only fill half of the
 * ring, leaving the simulation and rollback horizon intact. */
static int publish1(omc_session_v4* s, uint32_t window) {
  omc_peer_status_v4* me = &s->status.peers[s->self];
  peer1* p = &s->peer[s->self];
  uint64_t target = (uint64_t)s->cursor + delay1(s);
  uint32_t low = me->next_input;
  int i, can = 1;
  if (target >= UINT32_MAX) { omc_leave_v4(s); return 0; }
  for (i = 0; i < s->count; ++i) {
    omc_peer_status_v4* st = &s->status.peers[i];
    if (i == s->self) continue;
    if (st->acked_input < low) low = st->acked_input;
    s->peer[i].blocked = s->cursor >= (uint64_t)st->next_input + window ||
                         me->next_input - st->acked_input >= RING / 2 ||
                         s->pieces - st->acked_control >= RING / 2;
    if (s->peer[i].blocked) can = 0;
  }
  if (me->next_input <= target) clean1(s, s->self, s->pads);
  while (me->next_input <= target && me->next_input - low < RING / 2) {
    memcpy(at(p->rows, p->width, me->next_input), s->pads, (size_t)p->width);
    ++me->next_input;
  }
  return can && me->next_input > s->cursor;
}

static void play1(omc_session_v4* s) {
  resim* w = &s->work;
  omc_stats* stats = &s->status.stats;
  uint32_t capacity = MAX_PREDICTION, window = s->status.max_prediction, estimate = 0;
  int i, rewind = s->wrong < s->cursor;
  s->pace.ready = 0;
  /* A driver poll may pump packets while an external plan is in flight. */
  if (w->timed != s->cursor) return;
  if (s->finishing && s->wrong <= s->result.final_frame) s->finishing = 0, w->redo = 1;
  finalize1(s);
  if (!s->failure) decisions1(s);
  if (s->failure || s->complete) return;
  for (i = 0; i < s->count; ++i)
    s->peer[i].blocked = s->finishing && s->status.peers[i].next_input <= s->result.final_frame;
  if (s->finishing) return;

  if (rewind) {
    uint32_t depth = s->cursor - s->wrong;
    event1(s, OMC_LOAD, OMC_NO_PEER)->frame = s->wrong;
    ++stats->rollbacks;
    if (depth > stats->longest_rollback) stats->longest_rollback = depth;
    w->end = head1(s);
    s->cursor = s->wrong, s->wrong = UINT32_MAX;
  }
  w->timed = s->cursor, w->reruns = 0, w->spent = 0;
  w->limit = s->budget;
  if (s->budget) {
    uint32_t usable = s->frame_us - s->frame_us / 20;
    if (s->budget == OMC_RESIM_AUTO) w->limit = usable > w->normal ? usable - w->normal : 0;
    expire_costs(w, stats, s->now);
    estimate = stats->resim_p95_us > stats->resim_ewma_us ? stats->resim_p95_us : stats->resim_ewma_us;
    capacity = w->samples ? w->limit / (estimate ? estimate : 1) : 0;
    if (w->samples && window > capacity) window = capacity ? capacity : 1;
    if (w->samples && w->end > s->cursor && w->end - s->cursor > capacity) pressure1(s);
  }
  while (s->cursor < w->end && (!w->reruns || w->reruns < capacity)) {
    advance1(s, 1, !rewind || w->reruns);
    ++w->reruns, ++stats->resim_frames;
  }
  if (s->cursor < w->end) { w->split = 1; return; }
  if (w->redo) { w->redo = 0; return; }
  if ((w->reruns && !capacity) || s->fed != s->status.roster.port_mask[s->self]) return;
  if (!publish1(s, window) || before1(s, s->cursor) >= s->agreed + RING / 2) {
    ++stats->waits;
    return;
  }
  sample_leads1(s);
  if (!s->paced && ++s->since_wait >= 30 && slowest1(s, s->now) > 0.5f) {
    s->since_wait = 0, ++stats->waits;
    return;
  }
  /* A corrected plan may end with a new frame. As in OMC0, pace only
   * after that frame completes. A replay-only plan never reaches here. */
  s->pace.ready = s->paced && !w->raised && !w->split;
  w->split = 0;
  advance1(s, 0, 1);
  s->fed = 0;
  if (w->raised) {
    if (!w->limit || (uint64_t)estimate * (w->reruns + 1) > w->limit * 4ull / 5) w->under_since = 0;
    else if (!w->under_since) w->under_since = s->now;
    else if (s->now - w->under_since >= DELAY_RECOVERY_US) w->raised = 0, w->under_since = 0;
  }
}
