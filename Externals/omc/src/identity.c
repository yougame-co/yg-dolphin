/* Player keys, vouchers, tickets, receipts. Layouts: docs/IDENTITY.md. SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "omc/identity.h"

#include <stdlib.h>
#include <string.h>

#include "crypto.h"
#include "fields.h"
#include "omc/hash.h"
#include "receipt_v4.h"

#define STATE 44 /* frame, L1, inputs */

/* ---- keys ---- */

void omc_key_load(omc_key* k, const uint8_t secret[32]) {
  uint8_t seed[32], both[64];
  memcpy(seed, secret, 32);
  crypto_ed25519_key_pair(both, k->id, seed); /* wipes the seed */
  memcpy(k->secret, both, 32);
  crypto_wipe(both, sizeof both);
}

int omc_key_new(omc_key* k) {
  uint8_t secret[32];
  if (omc_random(secret, 32)) return 1;
  omc_key_load(k, secret);
  crypto_wipe(secret, sizeof secret);
  return 0;
}

static uint8_t* joined(const char* purpose, const void* data, size_t len, size_t* n) {
  size_t head = strlen(purpose);
  uint8_t* b = (uint8_t*)malloc(head + len + 1);
  if (!b) return NULL;
  memcpy(b, purpose, head);
  if (len) memcpy(b + head, data, len);
  *n = head + len;
  return b;
}

int omc_sign(const omc_key* k, const char* purpose, const void* data, size_t len, uint8_t sig[64]) {
  size_t n;
  uint8_t both[64], *b = joined(purpose, data, len, &n);
  if (!b) return 1;
  memcpy(both, k->secret, 32), memcpy(both + 32, k->id, 32);
  crypto_ed25519_sign(sig, both, b, n);
  crypto_wipe(both, sizeof both);
  free(b);
  return 0;
}

/* A point where signatures mean nothing, or a second way to write one. Some libraries refuse these and some
 * don't, so we do: what we accept, everybody must. */
static int weak(const uint8_t k[32]) {
  static const uint8_t order8[2][31] = {
      {0x26, 0xe8, 0x95, 0x8f, 0xc2, 0xb2, 0x27, 0xb0, 0x45, 0xc3, 0xf4, 0x89, 0xf2, 0xef, 0x98, 0xf0,
       0xd5, 0xdf, 0xac, 0x05, 0xd3, 0xc6, 0x33, 0x39, 0xb1, 0x38, 0x02, 0x88, 0x6d, 0x53, 0xfc},
      {0xc7, 0x17, 0x6a, 0x70, 0x3d, 0x4d, 0xd8, 0x4f, 0xba, 0x3c, 0x0b, 0x76, 0x0d, 0x10, 0x67, 0x0f,
       0x2a, 0x20, 0x53, 0xfa, 0x2c, 0x39, 0xcc, 0xc6, 0x4e, 0xc7, 0xfd, 0x77, 0x92, 0xac, 0x03}};
  int top = k[31] & 127;
  if (!memcmp(k, order8[0], 31) || !memcmp(k, order8[1], 31)) return 1;
  if (memcmp(k + 1, k + 2, 29)) return 0;
  return k[1] ? k[1] == 255 && top == 127 && k[0] >= 0xEC : !top && k[0] < 2; /* y: p - 1 and up, 0, 1 */
}

int omc_verify(const uint8_t id[32], const char* purpose, const void* data, size_t len,
               const uint8_t sig[64]) {
  size_t n;
  uint8_t* b = joined(purpose, data, len, &n);
  int r = !b || weak(id) || weak(sig) || omc_ed25519_check(sig, id, b, n);
  free(b);
  return r;
}

/* ---- lists of fields that are signed, hashed or kept: one way to write each ---- */

/* Ascending keys, nothing after the last; only the keys in `repeats` (bit n = key n) more than once. */
static int tidy(const uint8_t* p, size_t n, uint32_t repeats) {
  const uint8_t* v;
  uint32_t len;
  int key, last = 0;
  while ((key = next_field(&p, &n, &v, &len))) {
    if (key < last || (key == last && (key > 31 || !(repeats >> key & 1)))) return 0;
    last = key;
  }
  return !n;
}

static const uint8_t* find(const uint8_t* p, size_t n, int want, uint32_t* len) {
  const uint8_t* v;
  int key;
  while ((key = next_field(&p, &n, &v, len)))
    if (key == want) return v;
  *len = 0;
  return NULL;
}

/* Printable ASCII, at most cap - 1 bytes and not empty. */
static int id_text(char* to, size_t cap, const uint8_t* v, uint32_t len) {
  uint32_t i;
  if (!v || !len || len >= cap) return 1;
  for (i = 0; i < len; i++)
    if (v[i] < 32 || v[i] > 126) return 1;
  memcpy(to, v, len), to[len] = 0;
  return 0;
}
static int bad_text(const char* s, size_t cap) {
  char to[128];
  return id_text(to, cap, (const uint8_t*)s, (uint32_t)strlen(s));
}
static int bytes_of(void* to, size_t want, const uint8_t* v, uint32_t len) {
  if (!v || len != want) return 1;
  memcpy(to, v, want);
  return 0;
}

/* Field 15, the last one, signs everything before it. */
static int sealed(const char* purpose, const void* bytes, size_t len, const uint8_t id[32]) {
  const uint8_t* p = (const uint8_t*)bytes;
  if (len < 69 || p[len - 69] != 15 || get32(p + len - 68) != 64) return 1;
  return omc_verify(id, purpose, p, len - 69, p + len - 64);
}
static size_t seal(const char* purpose, body* b, const omc_key* k, void* out, size_t cap) {
  uint8_t sig[64];
  size_t n = 0;
  if (!b->bad && !omc_sign(k, purpose, b->p, b->n, sig)) {
    field(b, 15, sig, 64);
    if (!b->bad && b->n <= cap) n = b->n, memcpy(out, b->p, n);
  }
  free(b->p);
  return n;
}

/* ---- a player's session key ---- */

/* profile, session key, seat, not after */
static size_t delegation(uint8_t* m, const char* profile, const uint8_t* session, uint8_t seat, uint64_t t) {
  size_t n = strlen(profile);
  if (!n || n > 63) return 0;
  memcpy(m, profile, n), memcpy(m + n, session, 32), m[n + 32] = seat, put64(m + n + 33, t);
  return n + 41;
}

int omc_seat_sign(omc_seat* s, const omc_key* player, const char* profile, const uint8_t session[32],
                  uint8_t seat, uint64_t not_after) {
  uint8_t m[128];
  size_t n = delegation(m, profile, session, seat, not_after);
  memcpy(s->player, player->id, 32), s->not_after = not_after;
  return !n || omc_sign(player, "omc deleg1", m, n, s->delegation);
}

int omc_seat_check(const omc_seat* s, const char* profile, const uint8_t session[32], uint8_t seat,
                   uint64_t now) {
  uint8_t m[128];
  size_t n = delegation(m, profile, session, seat, s->not_after);
  if (!n || (now && (now > s->not_after || s->not_after - now > OMC_DAY))) return 1;
  return omc_verify(s->player, "omc deleg1", m, n, s->delegation);
}

/* ---- what a machine shows ---- */

int omc_identity_new(omc_identity* me, const omc_key* session) {
  omc_key k;
  if (session) k = *session;
  else if (omc_key_new(&k)) return 1;
  memset(me, 0, sizeof *me);
  me->session = k;
  return omc_random(me->nonce, sizeof me->nonce);
}

static int nibble(char c) {
  return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

int omc_identity_handed(omc_identity* me, const char* profile) {
  return omc_identity_from_hex(me, getenv("OMC_IDENTITY"), profile);
}

int omc_identity_from_hex(omc_identity* me, const char* h, const char* profile) {
  uint8_t b[32 + 104 * OMC_MAX_PORTS];
  omc_key k;
  size_t i;
  int r = -1;
  if (!h || !*h) return 1;
  size_t len = strlen(h);
  if (len < 272 || len > 2 * sizeof b || (len - 64) % 208) return -1;
  for (i = 0; i < len / 2; i++) {
    int hi = nibble(h[2 * i]), lo = nibble(h[2 * i + 1]);
    if (hi < 0 || lo < 0) goto out;
    b[i] = (uint8_t)(hi << 4 | lo);
  }
  omc_key_load(&k, b);
  if (omc_identity_new(me, &k)) goto out;
  for (i = 32; i < len / 2; i += 104) {
    omc_seat* seat = &me->seats[me->n_seats];
    memcpy(seat->player, b + i, 32);
    seat->not_after = get64(b + i + 32);
    memcpy(seat->delegation, b + i + 40, 64);
    if (omc_seat_check(seat, profile, k.id, (uint8_t)me->n_seats, 0)) {
      crypto_wipe(me, sizeof *me);
      goto out;
    }
    me->n_seats++;
  }
  r = 0;
out:
  crypto_wipe(b, sizeof b), crypto_wipe(&k, sizeof k);
  return r;
}

int omc_identity_read(omc_identity* me, const void* bytes, size_t n) {
  const uint8_t *p = (const uint8_t*)bytes, *v;
  uint32_t len;
  int key, got = 0;
  memset(me, 0, sizeof *me);
  if (!tidy(p, n, 1u << 3)) return 1;
  while ((key = next_field(&p, &n, &v, &len))) {
    if (key == 1 && !bytes_of(me->session.id, 32, v, len)) got |= 1;
    if (key == 2 && !bytes_of(me->nonce, 16, v, len)) got |= 2;
    if (key == 7) me->ticket = v, me->ticket_len = len;
    if (key == 3) {
      omc_seat* s = &me->seats[me->n_seats];
      if (me->n_seats++ == OMC_MAX_PORTS || len < 104) return 1;
      memcpy(s->player, v, 32), s->not_after = get64(v + 32), memcpy(s->delegation, v + 40, 64);
      for (v += 104, len -= 104; len; v += 2 + get16(v)) {
        if (len < 2 || len - 2 < get16(v) || s->n_vouchers == OMC_MAX_VOUCHERS) return 1;
        s->voucher[s->n_vouchers] = v + 2, s->voucher_len[s->n_vouchers++] = get16(v);
        len -= 2u + get16(v);
      }
    }
  }
  return got != 3;
}

/* ---- vouchers ---- */

size_t omc_voucher_write(const omc_voucher* o, const omc_key* k, void* out, size_t cap) {
  body b = {0};
  if (bad_text(o->issuer, sizeof o->issuer) || bad_text(o->subject, sizeof o->subject) ||
      bad_text(o->profile, sizeof o->profile) || o->not_after < o->not_before ||
      o->not_after - o->not_before > 30 * OMC_DAY)
    return 0;
  field(&b, 1, o->issuer, strlen(o->issuer)), field(&b, 2, o->key_id, 8), field(&b, 3, o->player, 32);
  field(&b, 4, o->subject, strlen(o->subject)), field(&b, 5, o->profile, strlen(o->profile));
  field_u(&b, 6, o->not_before, 8), field_u(&b, 7, o->not_after, 8);
  return seal("omc vouch1", &b, k, out, cap);
}

int omc_voucher_read(omc_voucher* o, const void* bytes, size_t n) {
  const uint8_t* p = (const uint8_t*)bytes;
  const uint8_t* v[16];
  uint32_t len[16];
  int i;
  memset(o, 0, sizeof *o);
  if (!tidy(p, n, 0)) return 1;
  for (i = 1; i < 16; i++) v[i] = find(p, n, i, &len[i]);
  if (id_text(o->issuer, sizeof o->issuer, v[1], len[1]) || bytes_of(o->key_id, 8, v[2], len[2]) ||
      bytes_of(o->player, 32, v[3], len[3]) || id_text(o->subject, sizeof o->subject, v[4], len[4]) ||
      id_text(o->profile, sizeof o->profile, v[5], len[5]) || len[6] != 8 || len[7] != 8)
    return 1;
  o->not_before = get64(v[6]), o->not_after = get64(v[7]);
  return o->not_after < o->not_before || o->not_after - o->not_before > 30 * OMC_DAY;
}

int omc_voucher_check(const void* bytes, size_t n, const uint8_t issuer[32], uint64_t now) {
  omc_voucher o;
  return omc_voucher_read(&o, bytes, n) || now < o.not_before || now > o.not_after ||
         sealed("omc vouch1", bytes, n, issuer);
}

/* ---- tickets ---- */

size_t omc_ticket_write(const omc_ticket* t, const omc_key* k, void* out, size_t cap) {
  body b = {0};
  uint8_t pool[32 + 128];
  size_t n = strlen(t->profile), m = strlen(t->mode);
  int i;
  if (bad_text(t->matchmaker, sizeof t->matchmaker) || bad_text(t->profile, sizeof t->profile) ||
      bad_text(t->mode, sizeof t->mode) || t->n_seats < 1 || t->n_seats > OMC_MAX_PORTS)
    return 0;
  memcpy(pool, t->fingerprint, 32), memcpy(pool + 32, t->profile, n + 1);
  memcpy(pool + 33 + n, t->mode, m);
  field(&b, 1, t->matchmaker, strlen(t->matchmaker)), field(&b, 2, t->key_id, 8), field(&b, 3, t->id, 16);
  field(&b, 4, pool, 33 + n + m);
  for (i = 0; i < t->n_seats; i++) {
    uint8_t v[35];
    v[0] = t->seats[i].machine, v[1] = t->seats[i].seat, v[2] = t->seats[i].team;
    memcpy(v + 3, t->seats[i].player, 32), field(&b, 5, v, 35);
  }
  field_u(&b, 6, t->not_after, 8);
  return seal("omc ticket1", &b, k, out, cap);
}

int omc_ticket_read(omc_ticket* t, const void* bytes, size_t n) {
  const uint8_t *p = (const uint8_t*)bytes, *v, *zero;
  uint32_t len;
  int key, got = 0;
  memset(t, 0, sizeof *t);
  if (!tidy(p, n, 1u << 5)) return 1;
  while ((key = next_field(&p, &n, &v, &len))) {
    int bad = 0;
    if (key == 1) bad = id_text(t->matchmaker, sizeof t->matchmaker, v, len);
    if (key == 2) bad = bytes_of(t->key_id, 8, v, len);
    if (key == 3) bad = bytes_of(t->id, 16, v, len);
    if (key == 4) {
      if (len < 35 || !(zero = (const uint8_t*)memchr(v + 32, 0, len - 32))) return 1;
      memcpy(t->fingerprint, v, 32);
      bad = id_text(t->profile, sizeof t->profile, v + 32, (uint32_t)(zero - v) - 32) ||
            id_text(t->mode, sizeof t->mode, zero + 1, len - (uint32_t)(zero - v) - 1);
    }
    if (key == 5) {
      if (len != 35 || t->n_seats == OMC_MAX_PORTS) return 1;
      t->seats[t->n_seats].machine = v[0], t->seats[t->n_seats].seat = v[1];
      t->seats[t->n_seats].team = v[2], memcpy(t->seats[t->n_seats++].player, v + 3, 32);
    }
    if (key == 6) bad = len != 8, t->not_after = bad ? 0 : get64(v);
    if (bad) return 1;
    if (key < 7) got |= 1 << key;
  }
  return got != 126;
}

int omc_ticket_check(const void* bytes, size_t n, const uint8_t matchmaker[32], uint64_t now) {
  omc_ticket t;
  return omc_ticket_read(&t, bytes, n) || now > t.not_after || sealed("omc ticket1", bytes, n, matchmaker);
}

/* ---- receipts ---- */

/* The match part: what both machines know about the match once it is ready to start. */
static int read_part(omc_receipt* r, const uint8_t* p, size_t n, uint8_t key_of[2][32], uint8_t ticket[32],
                     int* has_ticket) {
  const uint8_t* v;
  uint32_t len;
  int key, got = 0, i;
  if (!tidy(p, n, 1u << 10)) return 1;
  while ((key = next_field(&p, &n, &v, &len))) {
    int bad = 0;
    if (key == 1) bad = len != 1 || *v != 1;
    if (key == 2) bad = id_text(r->profile, sizeof r->profile, v, len);
    if (key == 3) bad = bytes_of(r->fingerprint, 32, v, len);
    if (key == 4) bad = id_text(r->mode, sizeof r->mode, v, len);
    if (key == 5 || key == 6) bad = bytes_of(key_of[key - 5], 32, v, len);
    if (key == 7 || key == 8) bad = len != 16;
    if (key == 9) bad = len != 4, r->count = bad ? 0 : get32(v);
    if (key == 10) {
      i = r->n_ports;
      if (len != 34 || i == OMC_MAX_PORTS || v[0] >= OMC_MAX_PORTS || v[1] > 1 ||
          (i && v[0] <= r->ports[i - 1].port))
        return 1;
      r->ports[i].port = v[0], r->ports[i].machine = v[1], memcpy(r->ports[i].player, v + 2, 32);
      r->n_ports++;
    }
    if (key == 11) bad = bytes_of(r->setup, 32, v, len);
    if (key == 12) bad = len != 8, r->start = bad ? 0 : get64(v);
    if (key == 13) bad = bytes_of(ticket, 32, v, len), *has_ticket = 1;
    if (key == 14) bad = bytes_of(r->guest_fingerprint, 32, v, len), r->equiv |= 1;
    if (key == 15) bad = bytes_of(r->equiv_group, 32, v, len), r->equiv |= 2;
    if (bad) return 1;
    if (key < 13) got |= 1 << key;
  }
  if (r->equiv && (r->equiv != 3 || !memcmp(r->fingerprint, r->guest_fingerprint, 32))) return 1; /* both, or neither */
  r->equiv = r->equiv != 0;
  return got != 0x1FFE;
}

/* A signed state or result: "in this match, this is what I had". */
static int signed_state(const uint8_t id[32], const char* purpose, const uint8_t part[32], const uint8_t* v,
                        size_t len, const uint8_t* sig) {
  uint8_t m[32 + STATE + 7 * OMC_MAX_PORTS];
  if (len > sizeof m - 32) return 1;
  memcpy(m, part, 32), memcpy(m + 32, v, len);
  return omc_verify(id, purpose, m, 32 + len, sig);
}

int omc_signatures_cover(int peers, int results, int checkpoints) {
  return peers >= 2 && peers <= OMC_MAX_PEERS && !(results & checkpoints) &&
         (results | checkpoints) == (1 << peers) - 1;
}

int omc_receipt_read(omc_receipt* r, const void* bytes, size_t total) {
  static const uint8_t nobody[32] = {0};
  const uint8_t *all = (const uint8_t*)bytes, *p = all, *part, *result, *v, *hash[2] = {NULL, NULL};
  uint8_t key_of[2][32], ticket[32], part_hash[32], h[32];
  uint32_t part_len, result_len, len;
  size_t n = total;
  int i, k, key, hashes, has_ticket = 0, seen = 0, seat[2] = {0, 0};
  memset(r, 0, sizeof *r);
  if (!tidy(all, total, 1u << 3 | 1u << 16) || !(part = find(all, total, 1, &part_len)) ||
      read_part(r, part, part_len, key_of, ticket, &has_ticket))
    return 1;
  if (!memcmp(key_of[0], key_of[1], 32)) return 1; /* one machine, signing for both */
  r->in_time = r->start != 0;
  omc_sha256(part, part_len, part_hash), memcpy(r->match, part_hash, 16);
  result = find(all, total, 2, &result_len);

  if (result) {
    if (result_len < STATE || (result_len - STATE) % 7 || result_len > STATE + 7 * OMC_MAX_PORTS) return 1;
    r->result.final_frame = get32(result), r->result.final_l1 = get64(result + 4);
    memcpy(r->inputs, result + 12, 32);
    for (v = result + STATE; v < result + result_len; v += 7) {
      omc_port_result* q = &r->result.ports[r->result.n_ports++];
      q->port = v[0], q->placement = v[1], q->stocks = v[2], q->damage_bits = get32(v + 3);
    }
  }
  while ((key = next_field(&p, &n, &v, &len))) {
    if (key > 8 && key != 16) return 1;
    if (key < 16) omc_sha256(all, (size_t)(p - all), r->id); /* everything but the vouchers */
    if (key == 3) { /* a player's delegation, one for each player, in port order */
      omc_seat s;
      int nth = 0;
      if (len != 73) return 1;
      for (i = 0; i < r->n_ports && r->ports[i].port != v[0]; i++) {}
      if (i == r->n_ports || seen >> i) return 1;
      for (k = 0; k < i; k++) nth += r->ports[k].machine == r->ports[i].machine;
      memcpy(s.player, r->ports[i].player, 32), s.not_after = get64(v + 1), memcpy(s.delegation, v + 9, 64);
      if (omc_seat_check(&s, r->profile, key_of[r->ports[i].machine], (uint8_t)nth, 0)) return 1;
      if (s.not_after < r->start || s.not_after - r->start > OMC_DAY) r->in_time = 0;
      seen |= 1 << i;
    }
    if (key == 4) {
      omc_sha256(v, len, h);
      if (!has_ticket || memcmp(h, ticket, 32)) return 1;
      r->ticket = v, r->ticket_len = len;
    }
    if (key == 5 || key == 6) {
      if (!result || len != 64 || signed_state(key_of[key - 5], "omc result1", part_hash, result, result_len, v))
        return 1;
      r->signed_by |= 1 << (key - 5);
    }
    if (key == 7 || key == 8) {
      if (len != STATE + 64 || signed_state(key_of[key - 7], "omc hash1", part_hash, v, STATE, v + STATE))
        return 1;
      hash[key - 7] = v, r->last[key - 7] = get32(v);
    }
  }
  for (i = 0; i < r->n_ports; i++) {
    seat[r->ports[i].machine]++;
    if (memcmp(r->ports[i].player, nobody, 32) && !(seen >> i & 1)) return 1;
  }
  if (!seat[0] || !seat[1] || (has_ticket && !r->ticket)) return 1;

  /* A signature from each machine, or anybody could make it alone. No more than that, so that there is
   * one way to write it. */
  hashes = 0;
  for (i = 0; i < (int)(sizeof hash / sizeof *hash); ++i)
    if (hash[i]) hashes |= 1 << i;
  if (!omc_signatures_cover(sizeof key_of / sizeof *key_of, r->signed_by, hashes)) return 1;
  if (!hashes) r->kind = OMC_COMPLETE;
  else if (r->signed_by && r->last[hashes - 1] <= r->result.final_frame) r->kind = OMC_ONE_SIDED;
  else if (result) return 1;
  else if (memcmp(hash[0], hash[1], 4) || memcmp(hash[0] + 12, hash[1] + 12, 32)) return 1;
  else r->kind = memcmp(hash[0] + 4, hash[1] + 4, 8) ? OMC_VOID : OMC_UNFINISHED;
  return 0;
}

const void* omc_receipt_voucher(const void* bytes, size_t n, int want, int* port, size_t* voucher_len) {
  const uint8_t *p = (const uint8_t*)bytes, *v;
  uint32_t len;
  int key;
  while ((key = next_field(&p, &n, &v, &len)))
    if (key == 16 && len && !want--) {
      *port = v[0], *voucher_len = len - 1;
      return v + 1;
    }
  return NULL;
}
