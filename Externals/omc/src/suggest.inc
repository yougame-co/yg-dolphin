/* OMC0 prediction-only pad changes. Included by session.c.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */

enum { FEAT_SUGGEST = 1, SUGGEST_WINDOW = 120, SUGGEST_REST = 600 };

void omc_session_offer_suggestions(omc_session* s) {
  if (s->state == S_HELLO && !s->ctl_out && !s->offer_suggest) s->features |= FEAT_SUGGEST;
}

size_t omc_sizeof_config_omc0_v4(void) { return sizeof(omc_config_omc0_v4); }

omc_session* omc_session_new_omc0_v4(const omc_config_omc0_v4* c) {
  omc_session* s;
  if (!c || c->struct_size != sizeof *c || c->base.struct_size != sizeof c->base ||
      c->suggest > 1 || c->external_pacing > 1 || (c->external_pacing && c->base.pacing)) return NULL;
  s = omc_session_new_v3(&c->base);
  if (s) {
    s->offer_suggest = c->suggest && !s->engine_release[0];
    s->external_pacing = (int)c->external_pacing;
  }
  return s;
}

void omc_suggest_prepare(const omc_session* s, omc_suggest_ctx* x) {
  if (!x) return;
  if (!s || s->state != S_PLAY || !s->started || !s->suggest || head(s) > UINT32_MAX - effective_delay(s)) {
    x->ok = 0;
    crypto_wipe(x->key, sizeof x->key);
    return;
  }
  x->ok = 1;
  x->frame = head(s) + effective_delay(s);
  x->match = s->match, x->ports = s->ports[0], x->host = (uint8_t)!!s->c.host, x->ident = s->ident[0] != NULL;
  memcpy(x->id, s->id, 8), memcpy(x->key, s->key, 32);
  x->input_bytes = s->c.input_bytes, x->clean = s->c.clean;
}

size_t omc_suggest_build(omc_suggest_ctx* x, int port, const void* input, uint8_t* out, size_t cap) {
  size_t len;
  uint8_t mac[32];
  if (!x || !x->ok || port < 0 || port >= OMC_MAX_PORTS || !(x->ports >> port & 1) ||
      !input || !out || !x->input_bytes || x->input_bytes > MAX_ROW || x->num == UINT32_MAX) return 0;
  len = HEAD + 9 + (size_t)x->input_bytes;
  if (len + MAC > cap || len + MAC > PACKET) return 0;
  memcpy(out, "OMC0", 4);
  out[4] = x->ident, out[5] = T_SUGGEST, out[6] = (uint8_t)(x->host ? 0 : F_GUEST), out[7] = x->match;
  memcpy(out + 8, x->id, 8);
  put32(out + 16, 0), put32(out + 20, 0); /* outside the session sequence and ACK space */
  put32(out + HEAD, x->frame), put32(out + HEAD + 4, ++x->num), out[HEAD + 8] = (uint8_t)port;
  memcpy(out + HEAD + 9, input, x->input_bytes);
  if (x->clean) x->clean(out + HEAD + 9);
  omc_hmac_sha256(x->key, 32, out, len, mac);
  memcpy(out + len, mac, MAC);
  x->sent++;
  return len + MAC;
}

size_t omc_suggest_packet(omc_session* s, int port, const void* input, uint8_t* out, size_t cap) {
  if (!s || !s->suggest) return 0;
  omc_suggest_prepare(s, &s->suggest->ctx);
  return omc_suggest_build(&s->suggest->ctx, port, input, out, cap);
}

void omc_get_suggest(const omc_session* s, omc_suggest_stats* out) {
  if (!out) return;
  if (!s || !s->suggest) memset(out, 0, sizeof *out);
  else {
    *out = s->suggest->stats;
    out->sent = s->suggest->ctx.sent;
  }
}

/* One change per port, including a return to the last real pad after
 * an earlier suggestion. Neither pend nor the real input cursor moves. */
void omc_session_suggest_pads(omc_session* s, const uint8_t* pads, size_t len) {
  uint8_t packet[PACKET], pad[MAX_ROW];
  int port, offset = 0, w;
  if (!s || !s->suggest || !(s->features & FEAT_SUGGEST) || s->state != S_PLAY || s->finishing ||
      !pads || len != (size_t)s->row[0]) return;
  w = s->c.input_bytes;
  for (port = 0; port < OMC_MAX_PORTS; ++port) {
    uint8_t* last;
    size_t n;
    if (!(s->ports[0] >> port & 1)) continue;
    last = s->suggest->local + offset;
    memcpy(pad, pads + offset, (size_t)w);
    offset += w;
    if (s->c.clean) s->c.clean(pad);
    if (!memcmp(last, pad, (size_t)w)) continue;
    n = omc_suggest_packet(s, port, pad, packet, sizeof packet);
    if (!n) continue;
    memcpy(last, pad, (size_t)w);
    s->c.send(s->c.ctx, packet, n);
  }
}

static void free_suggest(suggestions* q) {
  if (q) crypto_wipe(&q->ctx, sizeof q->ctx);
  free(q);
}

/* One allocation, only after mutual opt-in. Each slot holds three remote
 * rows: latest changes, first prediction and the plain repeat it replaced. */
static uint8_t* suggestion_row(suggestions* q, uint32_t f, int width) {
  return q->rows + (f % RING) * 3u * (size_t)width;
}

static void on_suggest(omc_session* s, const uint8_t* p, size_t n) {
  suggestions* q = s->suggest;
  uint32_t f, num, slot;
  int port, k, w = s->c.input_bytes;
  uint8_t* dst;
  if (!q || s->state != S_PLAY || n != 9 + (size_t)w) return;
  f = get32(p), num = get32(p + 4), port = p[8];
  if (num <= q->received || port >= OMC_MAX_PORTS || !(s->ports[1] >> port & 1)) return;
  q->received = num, q->stats.received++;
  if (f < s->next[1] || (uint64_t)f >= (uint64_t)head(s) + RING / 2) return;
  k = bits((uint8_t)(s->ports[1] & ((1u << port) - 1)));
  slot = f % RING;
  if (q->frame[slot] != f) q->frame[slot] = f, q->mask[slot] = 0;
  dst = suggestion_row(q, f, s->row[1]) + k * w;
  memcpy(dst, p + 9, (size_t)w);
  if (s->c.clean) s->c.clean(dst);
  q->mask[slot] |= (uint8_t)(1u << k);
}

/* Only port changes since the last real row can affect a prediction.
 * Do not change the judge's baseline during refresh or resimulation. */
static int predict(omc_session* s, uint32_t f, const uint8_t* last, uint8_t* out, int first) {
  suggestions* q = s->suggest;
  int row = s->row[1], w = s->c.input_bytes, k, used = 0;
  uint32_t g;
  if (head(s) < q->off_until) return 0;
  memcpy(out, last, (size_t)row);
  for (k = 0; k < row / w; ++k) {
    for (g = f; ; --g) {
      uint32_t slot = g % RING;
      if (q->frame[slot] == g && (q->mask[slot] >> k & 1)) {
        memcpy(out + k * w, suggestion_row(q, g, row) + k * w, (size_t)w);
        used = 1;
        break;
      }
      if (g == s->next[1]) break;
    }
  }
  if (used && first) {
    uint8_t* pred = suggestion_row(q, f, row) + row;
    memcpy(pred, out, (size_t)row);
    memcpy(pred + row, last, (size_t)row);
    q->used[f % RING] = 1, q->stats.used++;
  }
  return used;
}

static void judge(omc_session* s, uint32_t f, const uint8_t* got) {
  suggestions* q = s->suggest;
  int row = s->row[1], right, plain;
  const uint8_t* pred = suggestion_row(q, f, row) + row;
  if (!q->used[f % RING]) return;
  q->used[f % RING] = 0;
  right = !memcmp(pred, got, (size_t)row);
  plain = !memcmp(pred + row, got, (size_t)row);
  if (right && !plain) q->stats.helped++, q->helped++;
  if (!right && plain) q->stats.hurt++, q->hurt++;
  if (++q->judged < SUGGEST_WINDOW) return;
  if (q->hurt > q->helped) q->off_until = (uint64_t)head(s) + SUGGEST_REST, q->stats.judge_off++;
  q->judged = q->helped = q->hurt = 0;
}
