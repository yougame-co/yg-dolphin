/* Execute the reference encoder's fixtures through the public v4 driver.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "omc/timing.h"

enum {
  NORMAL, UNCAPPED, LATE, MISMATCH, BAD_START, BAD_HASH, BAD_RESULT, EARLY_END,
  LOST_HASH, LOST_RECEIPT, LOST_ACK, DROP, EARLY_GO, FRAGMENTED, PACED
};
enum { LONG_GAME = 300 };
typedef struct machine {
  const fixture* v;
  const body* expected;
  struct machine* all;
  omc_drv_v4* driver;
  int id, scenario, tick, started, terminal, got_receipt, desync, closed;
  int ran, pending, read, replays, restored, held_ready, saw_go, holds, advances;
  uint32_t receipt_ack;
  int copies, withheld;
  uint64_t clock;
  int clock_calls;
  uint8_t rows[FRAMES * ROW], packets[128][1200];
  size_t lengths[128];
} machine;

static void mesh_send(void* ctx, uint8_t to, const void* data, size_t n) {
  machine* m = (machine*)ctx;
  machine* t = &m->all[to];
  const uint8_t* p = (const uint8_t*)data;
  unsigned idx = (unsigned)(t->read + t->pending) % 128;
  CHECK(n <= 1200 && n >= 34 && !memcmp(p, "OMC1", 4));
  CHECK(p[24] == m->id && p[25] == to && to != m->id);
  if (m->scenario == UNCAPPED && p[5] == 32 && to == 0 && m->tick < 17) return;
  if (m->scenario == LATE && p[5] == 32 && to == 0 && m->tick < 17 + m->id) return;
  if (m->scenario == LOST_HASH && m->id == 3 && p[5] == 6 && !to && get32(p + 35) == FIRST+1) return;
  if (m->scenario == FRAGMENTED && p[5] == 3 && to == 2 && get32(p+26) == 3 && !t->held_ready) {
    t->held_ready = 1; /* gap in the first 16-piece window */
    return;
  }
  if (m->scenario == LOST_RECEIPT && m->id == 3 && p[5] == 11 && !to) return;
  if (m->scenario == LOST_ACK) {
    /* Drop every ACK of the first receipt from peer 3 to the host. The
     * host must still answer a fresh retry after its own completion. */
    if (m->id == 3 && !to && p[5] == 11) {
      CHECK(!m->terminal);
      t->receipt_ack = get32(p + 26) + 1;
      ++t->copies;
    }
    if (!m->id && to == 3 && m->copies == 1 && get32(p + 20) == m->receipt_ack) {
      ++m->withheld;
      return;
    }
  }
  if (m->scenario == EARLY_GO && p[5] == 4 && m->id == 2 && to == 1 && m->tick < 18) {
    t->held_ready = 1;
    return;
  }
  if (p[5] == 5 && t->held_ready) t->saw_go = 1;
  CHECK(t->pending < 128);
  memcpy(t->packets[idx], data, n);
  t->lengths[idx] = n;
  ++t->pending;
}

static size_t mesh_read(void* ctx, uint8_t* from, uint8_t* path, void* dst, size_t cap) {
  machine* m = (machine*)ctx;
  int idx = m->read % 128;
  if (!m->pending) return 0;
  --m->pending, ++m->read;
  CHECK(m->lengths[idx] <= cap);
  *from = m->packets[idx][24], *path = *from & 1 ? OMC_PATH_RELAY : OMC_PATH_DIRECT;
  memcpy(dst, m->packets[idx], m->lengths[idx]);
  return m->lengths[idx];
}

static uint64_t network_clock(const void* ctx) {
  machine* m = (machine*)ctx;
  ++m->clock_calls;
  return 16683ull * m->tick;
}

static void mesh_done(void* ctx) { ++((machine*)ctx)->closed; }
static uint64_t mesh_clock(void* ctx) { return ((machine*)ctx)->clock; }

static int mesh_pick(void* ctx, const omc_roster_v4* r, const omc_pick_v4* p, int final) {
  (void)ctx;
  return !final || p->peer_id >= r->n_peers || p->len;
}
static size_t setup_length(const machine* m) {
  return m->scenario == FRAGMENTED ? 32000 : 8;
}
static int mesh_check(void* ctx, const omc_roster_v4* r, const omc_pick_v4* picks, size_t n,
                      const void* bytes, size_t len, const void* initial, size_t ilen) {
  const fixture* v = ((machine*)ctx)->v;
  size_t i;
  CHECK(n == r->n_peers && r->n_ports == v->r.n_ports);
  for (i = 0; i < n; ++i) CHECK(picks[i].peer_id == i && picks[i].len == 0);
  if (initial) CHECK(ilen == len && !memcmp(initial, bytes, len));
  return len != setup_length((machine*)ctx) || memcmp(bytes, v->setup, 8);
}
static size_t mesh_setup(void* ctx, const omc_roster_v4* r, const omc_pick_v4* picks, size_t n,
                         uint8_t* data, size_t cap) {
  size_t len = setup_length((machine*)ctx);
  CHECK(cap >= len);
  memset(data, 0x56, len);
  memcpy(data, ((machine*)ctx)->v->setup, 8);
  CHECK(!mesh_check(ctx, r, picks, n, data, len, NULL, 0));
  return len;
}
static int mesh_load(void* ctx, const uint8_t* data, size_t len) {
  return len != setup_length((machine*)ctx) || memcmp(data, ((machine*)ctx)->v->setup, 8);
}
static uint64_t mesh_hash(void* ctx) {
  machine* m = (machine*)ctx;
  if (m->scenario == BAD_START && m->id == 2 && !m->ran) return state(m->v, m->rows, 0) ^ 1;
  if (m->scenario == PACED) return m->ran ? omc_xxh3(m->rows, m->v->width) : 0;
  return state(m->v, m->rows, m->ran) ^ (m->scenario == BAD_HASH && m->id == 2 && m->ran == 2);
}
static int mesh_over(void* ctx, uint32_t frame, omc_result_v4* out) {
  machine* m = (machine*)ctx;
  const fixture* v = m->v;
  int i, length = m->scenario == PACED ? LONG_GAME : FRAMES;
  CHECK(out->struct_size == sizeof *out);
  if (m->scenario == EARLY_END && m->id == 2) --length;
  if (frame != FIRST + (uint32_t)length - 1) return 0;
  out->n_ports = v->r.n_ports;
  for (i = 0; i < out->n_ports; ++i) {
    out->ports[i].owner = v->r.ports[i];
    out->ports[i].placement = v->projection.ports[i].placement;
    out->ports[i].stocks = v->projection.ports[i].stocks;
    out->ports[i].damage_bits = v->projection.ports[i].damage_bits;
  }
  if (m->scenario == BAD_RESULT && m->id == 2) out->ports[0].stocks ^= 1;
  return 1;
}
static void mesh_save(void* ctx, uint32_t f) { CHECK(f == FIRST + ((machine*)ctx)->ran); }
static void mesh_restore(void* ctx, uint32_t f) {
  machine* m = (machine*)ctx;
  CHECK(f >= FIRST && f < (uint32_t)(FIRST + m->ran));
  m->ran = (int)(f - FIRST), ++m->restored;
}
static void mesh_run(void* ctx, uint32_t f, const uint8_t* data, size_t len, int replay) {
  machine* m = (machine*)ctx;
  CHECK(m->ran < (m->scenario == PACED ? LONG_GAME : FRAMES) && m->started && !m->terminal && len == m->v->width);
  CHECK(f == (uint32_t)(FIRST + m->ran));
  memcpy(m->rows + (m->scenario == PACED ? 0 : m->ran * len), data, len);
  ++m->ran;
  m->advances += !replay, m->replays += replay, m->clock += 1000;
}
static void mesh_event(void* ctx, const omc_event_v4* e) {
  machine* m = (machine*)ctx;
  CHECK(e->struct_size == sizeof *e && !memcmp(e->roster_hash, m->v->D, 32));
  if (e->type == OMC_START) {
    CHECK(!m->started && m->scenario != MISMATCH);
    if (m->scenario == EARLY_GO && m->id == 1) CHECK(m->saw_go && m->tick >= 18);
    ++m->started;
  }
  if (e->type == OMC_DESYNC) ++m->desync;
  if (e->type == OMC_REJECTED || e->type == OMC_VOID_ALL_V4 || e->type == OMC_RESULT) {
    CHECK(!m->terminal);
    m->terminal = (int)e->type;
    if (e->type == OMC_REJECTED) CHECK(!strcmp(e->text, "update_required") && e->admission_error);
    if (e->type == OMC_RESULT && m->scenario != PACED) CHECK(e->result->input_hash == m->v->projection.input_hash);
  }
}
static void mesh_receipt(void* ctx, const void* data, size_t n) {
  machine* m = (machine*)ctx;
  CHECK(data && n && !m->got_receipt++);
  if (m->scenario == LATE) {
    int i, count = 0, port = -1;
    size_t size;
    omc_key issuer = test_key(90);
    omc_receipt_v4 r = {0};
    r.struct_size = sizeof r;
    CHECK(!omc_receipt_read_v4(&r, data, n, issuer.id));
    for (i = 0; i < r.roster.n_ports; ++i) {
      const omc_port_v4* o = &r.roster.ports[i];
      const uint8_t* v;
      if (o->peer_id != m->id) continue;
      v = omc_receipt_voucher(data, n, count++, &port, &size);
      CHECK(v && size == 1 && port == o->port && *v == o->local_seat);
    }
    CHECK(!omc_receipt_voucher(data, n, count, &port, &size));
  }
  if (m->scenario == NORMAL || m->scenario == EARLY_GO) CHECK(n == m->expected->n && !memcmp(data, m->expected->p, n));
}

static void mesh_create(machine* all, const fixture* v, const body* receipt, int i, int scenario) {
  omc_callbacks_v4 cb = {0};
  omc_drv_host_v4 h = {0};
  omc_config_v4 c = {0};
  omc_pair_v4 pairs[MAX];
  omc_identity me = {0};
  omc_key issuer = test_key(90);
  machine* m = &all[i];
  char display[2] = {(char)('A' + i), 0};
  int j;
  m->v = v, m->all = all, m->expected = receipt, m->id = i, m->scenario = scenario;
  c.struct_size = sizeof c, c.roster = v->r, c.local_peer = (uint8_t)i;
  c.pairs = pairs, c.ticket = v->ticket.p, c.ticket_len = v->ticket.n;
  memcpy(c.issuer, issuer.id, 32), memcpy(c.fingerprint, v->fp, 32);
  omc_sha256(name, strlen(name), c.commit_digest);
  for (j = 0; j < v->r.n_peers; ++j) {
    omc_pair_v4* pair;
    if (j == i) continue;
    pair = &pairs[c.n_pairs++];
    pair->peer_id = (uint8_t)j;
    memset(pair->pair_secret, j < i ? 16*j + i : 16*i + j, 32);
  }
  me.session = v->session[i];
  memcpy(me.nonce, v->nonce[i], 16);
  for (j = 0; j < v->r.n_ports; ++j) {
    if (v->r.ports[j].peer_id == i) {
      omc_seat* seat = &me.seats[me.n_seats++];
      memcpy(seat->player, v->deleg[j], 32);
      seat->not_after = get64(v->deleg[j] + 32);
      memcpy(seat->delegation, v->deleg[j] + 40, 64);
      if (scenario == LATE) {
        seat->n_vouchers = 1;
        seat->voucher[0] = &c.roster.ports[j].local_seat;
        seat->voucher_len[0] = 1;
      }
    }
  }
  c.me = &me, c.unix_time = NOW, c.profile = v->profile, c.mode = v->mode;
  c.name = display, c.build = "test", c.engine_release = scenario == MISMATCH && i == 2 ? "other" : "test-1";
  c.input_bytes = WIDTH, c.input_schema = v->r.n_ports == 2 ? TOY_INPUT_SCHEMA : "pad-v1";
  c.picks_schema = "no-picks", c.hash_every = 1, c.frame_us = 16683, c.first_frame = FIRST;
  if (scenario == UNCAPPED || scenario == LATE) c.max_prediction = FRAMES;
  if (scenario == LATE) c.resim_budget_us = 1200;
  if (scenario == PACED) c.pacing = 1, c.hash_every = 60, c.max_prediction = i == 3 ? 4 : 8;
  cb.struct_size = sizeof cb, cb.ctx = m, cb.send = mesh_send, cb.read = mesh_read, cb.done = mesh_done;
  cb.check_setup = mesh_check, cb.check_pick = mesh_pick, cb.frame_clock_us = mesh_clock;
  h.struct_size = sizeof h, h.ctx = m, h.setup = mesh_setup, h.load = mesh_load;
  h.over = mesh_over, h.hash = mesh_hash, h.event = mesh_event, h.receipt = mesh_receipt;
  if (i % 2 == 0) h.run = mesh_run, h.save = mesh_save, h.restore = mesh_restore;
  if (!i && scenario == NORMAL) {
    omc_status_v4 st = {0};
    uint8_t digest[32];
    CHECK(sizeof c == omc_sizeof_config_v4() && sizeof cb == omc_sizeof_callbacks_v4());
    CHECK(sizeof h == omc_sizeof_drv_host_v4() && sizeof st == omc_sizeof_status_v4());
    CHECK(sizeof(omc_event_v4) == omc_sizeof_event_v4());
    --c.roster.struct_size;
    CHECK(!omc_drv_new_v4(&c, &cb, &h));
    ++c.roster.struct_size;
    c.commit_digest[0] ^= 1;
    CHECK(!omc_drv_new_v4(&c, &cb, &h));
    c.commit_digest[0] ^= 1;
    CHECK(!omc_roster_hash_v4(&c.roster, digest) && !memcmp(digest, v->D, 32));
    c.roster.port_mask[0] ^= 1;
    CHECK(omc_roster_hash_v4(&c.roster, digest) && !memcmp(digest, v->D, 32));
    c.roster.port_mask[0] ^= 1;
  }
  m->driver = omc_drv_new_v4(&c, &cb, &h);
  CHECK(m->driver && !m->closed);
  CHECK(!omc_set_delay_v4(omc_drv_session_v4(m->driver), 0));
}

/* Remote HELLOs before our first update. A future minor and unknown
 * extension are admissible. Invalid tags, wrong sources, duplicate path
 * copies and ACKs beyond our unsent tail cannot affect the group. */
static void mixed_offers(const fixture* v, const body* expected) {
  machine* all = (machine*)calloc(MAX, sizeof *all);
  omc_session_v4* s;
  omc_status_v4 st = {0};
  int i;
  CHECK(all);
  for (i = 0; i < MAX; ++i) mesh_create(all, v, expected, i, NORMAL);
  s = omc_drv_session_v4(all->driver);
  for (i = 1; i < MAX; ++i) {
    uint8_t from, path, packet[1200], pair[32], material[27], key[32], mac[32];
    size_t n;
    omc_drv_poll_v4(all[i].driver, 0);
    n = mesh_read(all, &from, &path, packet, sizeof packet);
    CHECK(n && from == i && packet[5] == 1);
    packet[35] = (uint8_t)i; /* first field, maximum minor */
    put32(packet + 20, 44);
    packet[n-8] = 128;
    put32(packet+n-7, 1);
    packet[n-3] = 42;
    n += 6;
    CHECK(!omc_receive_v4(s, from, path, packet, n, 70000000));
    memset(pair, i, sizeof pair);
    memcpy(material, "omc1 link", 9), memcpy(material+9, v->id, 16);
    material[25] = from, material[26] = 0;
    omc_hmac_sha256(pair, 32, material, sizeof material, key);
    omc_hmac_sha256(key, 32, packet, n-8, mac);
    memcpy(packet+n-8, mac, 8);
    CHECK(!omc_receive_v4(s, i == 1 ? 2 : 1, path, packet, n, 1));
    CHECK(omc_receive_v4(s, from, path, packet, n, 1));
    CHECK(!omc_receive_v4(s, from, OMC_PATH_RELAY, packet, n, 2));
    st.struct_size = sizeof st;
    CHECK(!omc_get_status_v4(s, &st) && !st.peers[i].acked_control && st.peers[i].last_rx_us == 1);
    CHECK(!strcmp(st.state, i == MAX-1 ? "choosing" : "meeting") && st.minor == 0);
  }
  for (i = 0; i < MAX; ++i) omc_drv_free_v4(all[i].driver);
  free(all);
}

/* Force a real v3 HELLO into one link before the group has met. Only
 * an authenticated offer can reject the group, including absent peers. */
static void incompatible_offer(const fixture* v, const body* expected) {
  machine* all = (machine*)calloc(MAX, sizeof *all);
  legacy old = {0};
  omc_config c = {0};
  omc_session_v4* s;
  uint8_t pair[32];
  int i, n;
  CHECK(all);
  for (i = 0; i < MAX; ++i) mesh_create(all, v, expected, i, NORMAL);
  s = omc_drv_session_v4(all->driver);
  memset(pair, 1, sizeof pair);
  c.struct_size = sizeof c, c.secret = pair, c.secret_len = sizeof pair;
  c.profile = v->profile, c.build = "test", c.name = "B", c.send = send_legacy, c.ctx = &old;
  c.first_frame = FIRST, c.frame_us = 16683, c.hash_every = 1, c.input_bytes = WIDTH;
  old.s = omc_session_new(&c);
  CHECK(old.s && !omc_offer_mode(old.s, v->mode, v->fp));
  omc_update(old.s, 0, &n);
  CHECK(old.pending && old.box[0][5] == 1);
  old.box[0][old.lens[0]-1] ^= 1;
  CHECK(!omc_receive_v4(s, 1, OMC_PATH_DIRECT, old.box[0], old.lens[0], 0));
  old.box[0][old.lens[0]-1] ^= 1;
  CHECK(omc_receive_v4(s, 1, OMC_PATH_DIRECT, old.box[0], old.lens[0], 0));
  omc_session_free(old.s);
  omc_drv_poll_v4(all->driver, 1);
  for (i = 1; i < MAX; ++i) CHECK(all[i].pending == 3);
  for (i = 0; i < MAX; ++i) {
    omc_drv_poll_v4(all[i].driver, 2);
    CHECK(!all[i].started && all[i].terminal == OMC_REJECTED);
  }
  for (i = 0; i < MAX; ++i) omc_drv_free_v4(all[i].driver);
  free(all);
}

static void run_mesh(const fixture* v, const body* expected) {
  int scenario;
  if (v->r.n_peers == MAX) {
    mixed_offers(v, expected);
    incompatible_offer(v, expected);
  }
  for (scenario = NORMAL; scenario <= (v->r.n_peers == MAX ? PACED : LATE); ++scenario) {
    machine* all = (machine*)calloc(MAX, sizeof *all);
    int i, tick, done = 0;
    CHECK(all);
    for (i = 0; i < v->r.n_peers; ++i) mesh_create(all, v, expected, i, scenario);
    for (tick = 0; tick < 520 && !done; ++tick) {
      done = 1;
      for (i = 0; i < v->r.n_peers; ++i) {
        machine* m = &all[i];
        omc_session_v4* s = omc_drv_session_v4(m->driver);
        omc_status_v4 st = {0};
        uint8_t pads[ROW];
        const omc_drv_plan* plan;
        int j, replays = m->replays, advances = m->advances;
        size_t len = 0;
        uint64_t now = 16683ull * tick;
        m->tick = tick;
        st.struct_size = sizeof st;
        CHECK(!omc_get_status_v4(s, &st) && st.stats.struct_size == sizeof st.stats);
        if (scenario == DROP && i == 3 && m->started && !m->terminal) omc_leave_v4(s);
        if (scenario == PACED && i == 3 && m->started && !m->terminal && !(tick % 4)) {
          omc_clock clock = {network_clock, m};
          int reads = m->read, calls = m->clock_calls;
          omc_drv_poll_clock_v4(m->driver, clock);
          CHECK(m->clock_calls - calls == m->read - reads + 1);
          done = 0;
          continue;
        }
        if (m->started && st.stats.frame < FIRST + (scenario == PACED ? LONG_GAME : FRAMES))
          for (j = 0; j < v->r.n_ports; ++j)
            if (v->r.ports[j].peer_id == i) {
              memcpy(pads + len, v->input + (st.stats.frame - FIRST)%FRAMES*v->width + j*WIDTH, WIDTH);
              len += WIDTH;
            }
        if (scenario == LATE) {
          omc_clock clock = {network_clock, m};
          int reads = m->read, calls = m->clock_calls;
          plan = omc_drv_frame_clock_v4(m->driver, clock, len ? pads : NULL, len);
          CHECK(m->clock_calls - calls == m->read - reads + 1);
        } else plan = omc_drv_frame_v4(m->driver, now, len ? pads : NULL, len);
        if (plan->load >= 0) mesh_restore(m, (uint32_t)plan->load);
        for (j = 0; j < plan->n; ++j) {
          const omc_drv_run* r = &plan->run[j];
          if (r->save) mesh_save(m, r->frame);
          mesh_run(m, r->frame, r->inputs, v->width, r->rolling_back);
          omc_drv_after_v4(m->driver, r->frame);
        }
        if (scenario == LATE) CHECK(m->replays - replays <= 1);
        if (scenario == PACED) {
          int32_t adjustment = omc_take_pacing_us_at_v4(s, now);
          CHECK(!omc_take_pacing_us_at_v4(s, now));
          if (m->advances == advances) CHECK(!adjustment);
          if (adjustment > 0) ++m->holds;
        }
        if (!m->terminal) done = 0;
      }
    }
    for (i = 0; i < v->r.n_peers; ++i) {
      machine* m = &all[i];
      omc_status_v4 st = {0};
      const omc_record* r = omc_session_record_v4(omc_drv_session_v4(m->driver));
      int f;
      st.struct_size = sizeof st;
      CHECK(!omc_drv_get_status_v4(m->driver, &st));
      if (scenario <= LATE || scenario == PACED) {
        omc_slack slack = {0};
        int j;
        for (j = 0; j < v->r.n_peers; ++j) {
          if (j == i) continue;
          CHECK(!omc_get_slack_v4(omc_drv_session_v4(m->driver), (uint8_t)j, &slack));
          CHECK(slack.n == (scenario == PACED ? LONG_GAME : FRAMES));
          if (scenario == NORMAL) CHECK(!slack.late);
          if (scenario == LATE && !i) CHECK(slack.late == FRAMES);
        }
        slack.n = 77;
        CHECK(omc_get_slack_v4(omc_drv_session_v4(m->driver), (uint8_t)i, &slack) == -1);
        CHECK(omc_get_slack_v4(omc_drv_session_v4(m->driver), MAX, &slack) == -1 && slack.n == 77);
      }
      if (!m->terminal || (m->terminal != OMC_RESULT && (scenario <= LATE || scenario == EARLY_GO)))
        fprintf(stderr, "%s case %d peer %d tick %d: %s (%s) %u frame %u confirmed %u checks %u\n",
                name, scenario, i, tick, st.state, st.reason ? st.reason : "-", st.admission_error,
                st.stats.frame, st.stats.confirmed, st.stats.checks_equal);
      if (scenario == PACED) {
        CHECK(m->terminal == OMC_RESULT && m->got_receipt && r && st.max_prediction == 4);
        CHECK(st.stats.checks_equal == 5 && st.stats.confirmed == FIRST + LONG_GAME);
        CHECK(st.stats.longest_rollback <= 4);
        if (!i) CHECK(m->holds && m->replays && st.stats.waits);
        for (f = 0; f < LONG_GAME; ++f)
          CHECK(!memcmp(omc_record_input(r, FIRST+f), v->decoded + (f%FRAMES)*v->width, v->width));
      } else if (scenario == MISMATCH) CHECK(m->terminal == OMC_REJECTED);
      else if (scenario >= BAD_START && scenario <= EARLY_END) {
        CHECK(m->terminal == OMC_VOID_ALL_V4 && !m->got_receipt && m->desync == 1);
        if (scenario == BAD_START) CHECK(!m->started);
      } else if (scenario == DROP || scenario == LOST_HASH || scenario == LOST_RECEIPT) {
        if (scenario != LOST_RECEIPT || !i || i == 3) CHECK(m->terminal == OMC_VOID_ALL_V4 && !m->got_receipt);
      } else {
        CHECK(m->terminal == OMC_RESULT && m->got_receipt && r);
        if (scenario == LOST_ACK && !i) CHECK(m->copies >= 2 && m->withheld);
        CHECK(st.stats.checks_equal == FRAMES && st.stats.confirmed == FIRST + FRAMES);
        CHECK(omc_record_hash_count(r) == FRAMES);
        {
          omc_result result;
          uint64_t start;
          size_t len;
          CHECK(!memcmp(omc_record_setup(r, &len), v->setup, 8) && len == setup_length(m));
          CHECK(!omc_record_start_l1(r, &start) && start == v->l1[0]);
          CHECK(!omc_record_result(r, &result) && result.final_frame == v->projection.final_frame &&
                result.final_l1 == v->projection.final_l1 && result.input_hash == v->projection.input_hash &&
                result.n_ports == v->projection.n_ports);
          for (f = 0; f < result.n_ports; ++f) {
            const omc_port_result *a = &result.ports[f], *b = &v->projection.ports[f];
            CHECK(a->port == b->port && a->placement == b->placement && a->stocks == b->stocks &&
                  a->damage_bits == b->damage_bits);
          }
        }
        if (!i && scenario == LATE) CHECK(m->restored && m->replays >= FRAMES);
        if (!i && scenario == UNCAPPED) CHECK(m->restored == 1 && m->replays == FRAMES);
        for (f = 0; f < FRAMES; ++f) {
          uint32_t frame;
          uint64_t l1;
          CHECK(!omc_record_hash_at(r, f, &frame, &l1) && frame == FIRST + (uint32_t)f && l1 == v->l1[f+1]);
          CHECK(!memcmp(omc_record_input(r, frame), v->decoded + f*v->width, v->width));
        }
      }
      omc_drv_free_v4(m->driver);
      CHECK(m->closed == 1);
    }
    free(all);
  }
}
