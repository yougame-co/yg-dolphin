/* OMC1 reference encoder, golden reader and runtime verification.
 *   test_omc1 [--write] vectors/omc1
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifdef _MSC_VER
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include "omc/omc1.h"
#include "../src/fields.h"
#include "../src/receipt_v4.h"
#include "../src/launch.h"
#include "toy.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", name, __LINE__, #x); exit(1); } } while (0)
#define NOW 1800000000u
#define FRAMES 3
#define WIDTH 4
#define FIRST 120
#define ROW (OMC_MAX_PORTS * WIDTH)
#define MAX OMC_MAX_PEERS

static const char* name;
static FILE* file;
static int writing;

/* Parse the checked-in bytes. All subsequent packet and signature checks
 * operate on bytes equal to the fixture, never a regenerated file on disk. */
static void golden(const char* label, const void* data, size_t n) {
  const uint8_t* p = (const uint8_t*)data;
  static const char digits[] = "0123456789abcdef";
  size_t i;
  if (writing) {
    fprintf(file, "%s ", label);
    for (i = 0; i < n; i++) fprintf(file, "%02x", p[i]);
    fputc('\n', file);
    return;
  }
  for (i = 0; label[i]; i++) CHECK(fgetc(file) == label[i]);
  CHECK(fgetc(file) == ' ');
  for (i = 0; i < n; i++) {
    int hi = fgetc(file), lo = fgetc(file);
    if (hi != digits[p[i] >> 4] || lo != digits[p[i] & 15]) {
      fprintf(stderr, "%s: %s differs at byte %zu\n", name, label, i);
      exit(1);
    }
  }
  CHECK(fgetc(file) == '\n');
}

static void digest(const body* b, uint8_t out[32]) {
  CHECK(!b->bad);
  omc_sha256(b->p, b->n, out);
}

static void clear(body* b) {
  free(b->p);
  memset(b, 0, sizeof *b);
}

static void text_field(body* b, int key, const char* s) { field(b, key, s, strlen(s)); }

/* Public deterministic fixtures, using the same Ed25519 code as OMC0. */
static omc_key test_key(uint8_t value) {
  uint8_t seed[32];
  omc_key k;
  memset(seed, value, 32);
  omc_key_load(&k, seed);
  return k;
}

typedef struct {
  uint32_t seq, piece;
} direction;

enum { TRACE, ROOM, FRIENDS_RANKED, UNTRUSTED, EXPIRED };

typedef struct {
  int variant;
  const char *profile, *mode;
  omc_roster_v4 r;
  uint8_t roster[2 + MAX + 4 * OMC_MAX_PORTS], policy[4], id[16], fp[32];
  size_t roster_len, width;
  uint8_t commit[32], D[32], T[32], G[32], S[32], A[32];
  omc_key session[MAX];
  uint8_t nonce[MAX][16], deleg[OMC_MAX_PORTS][104];
  direction links[MAX][MAX];
  body ticket, part;
  uint8_t setup[8], input[FRAMES * ROW], decoded[FRAMES * ROW];
  uint64_t l1[FRAMES + 1]; /* start, then after each frame */
  omc_result projection;
} fixture;

/* Simulate serialized delivery for the examples. All controls here fit one
 * fragment. Packet and piece numbers continue independently on each edge. */
static void packet(fixture* v, int i, int j, const char* label, int type, const void* data, size_t len) {
  direction* d = &v->links[i][j];
  uint8_t b[1200], material[27], pair[32], key[32], tag[32];
  size_t at = type < 32 ? 30 : 26;
  CHECK(i != j && len <= sizeof b - at - 8);
  memcpy(b, "OMC1", 4);
  b[4] = 0, b[5] = (uint8_t)type, b[6] = type < 32 ? 2 : 0;
  b[7] = type == 1 || type == 2 || type == 33 ? 0 : 1;
  memcpy(b + 8, v->id, 8);
  put32(b + 16, ++d->seq);
  put32(b + 20, v->links[j][i].piece);
  b[24] = (uint8_t)i, b[25] = (uint8_t)j;
  if (type < 32) put32(b + 26, d->piece++);
  memcpy(b + at, data, len);
  memset(pair, 16 * (i < j ? i : j) + (i < j ? j : i), sizeof pair);
  memcpy(material, "omc1 link", 9);
  memcpy(material + 9, v->id, 16);
  memcpy(material + 25, b + 24, 2);
  omc_hmac_sha256(pair, 32, material, sizeof material, key);
  omc_hmac_sha256(key, 32, b, at + len, tag);
  memcpy(b + at + len, tag, 8);
  if (v->variant == TRACE) golden(label, b, at + len + 8);
  if (type < 32) {
    const uint8_t *p = b + at, *value;
    uint32_t size;
    int k, last = 0;
    while ((k = next_field(&p, &len, &value, &size))) {
      CHECK(k > last);
      last = k;
    }
    CHECK(!len && last);
  }
}

static void broadcast(fixture* v, int from, const char* label, int type, const body* b) {
  int to;
  CHECK(!b->bad);
  for (to = 0; to < v->r.n_peers; to++)
    if (from != to) packet(v, from, to, label, type, b->p, b->n);
}

static void ticket(fixture* v) {
  body* b = &v->ticket;
  omc_key issuer = test_key(v->variant == TRACE ? 90 : v->variant == UNTRUSTED ? 92 : 91);
  uint8_t game[160], hash[32], sig[64], seats[MAX] = {0};
  int i;
  size_t p = strlen(v->profile);
  uint8_t* row = v->roster;
  *row++ = v->r.n_peers;
  *row++ = v->r.n_ports;
  memcpy(row, v->r.port_mask, v->r.n_peers);
  row += v->r.n_peers;
  for (i = 0; i < v->r.n_peers; i++) {
    v->session[i] = test_key((uint8_t)(40 + i));
    memset(v->nonce[i], 60 + i, 16);
  }
  text_field(b, 1, v->variant == TRACE ? "pool.example" : "rooms.example");
  field(b, 2, issuer.id, 8);
  field(b, 3, v->id, 16);
  memcpy(game, v->fp, 32);
  memcpy(game + 32, v->profile, p + 1);
  memcpy(game + 33 + p, v->mode, strlen(v->mode));
  field(b, 4, game, 33 + p + strlen(v->mode));
  for (i = 0; i < v->r.n_ports; i++) {
    omc_port_v4* o = &v->r.ports[i];
    omc_key player = test_key((uint8_t)(10 + o->port));
    omc_seat seat = {0};
    uint8_t info[35], *deleg = v->deleg[i];
    CHECK(o->peer_id < v->r.n_peers);
    o->local_seat = seats[o->peer_id]++;
    *row++ = o->port;
    *row++ = info[0] = o->peer_id;
    *row++ = info[1] = o->local_seat;
    *row++ = info[2] = o->team_id;
    memcpy(info + 3, player.id, 32);
    field(b, 5, info, sizeof info);
    CHECK(!omc_seat_sign(&seat, &player, v->profile, v->session[o->peer_id].id,
                         o->local_seat, v->variant == EXPIRED && i == 0 ? NOW - 1 : NOW + 3600));
    memcpy(deleg, player.id, 32);
    put64(deleg + 32, seat.not_after);
    memcpy(deleg + 40, seat.delegation, 64);
  }
  v->roster_len = (size_t)(row - v->roster);
  omc_sha256(v->roster, v->roster_len, v->D);
  field_u(b, 6, NOW + 3600, 8);
  field(b, 7, v->roster, v->roster_len);
  field(b, 8, v->policy, 4);
  if (v->variant == TRACE) {
    omc_sha256(name, strlen(name), hash); /* stand-in for the opaque offer */
  } else {
    char offer[256];
    int n = snprintf(offer, sizeof offer,
                     "{\"room\":\"test\",\"attempt\":6,\"mode\":\"teams\",\"owners\":\"0123\","
                     "\"teams\":\"0101\",\"friends\":1,\"queue\":%u,\"share_replay\":0}",
                     (unsigned)v->policy[1]);
    CHECK(n > 0 && n < (int)sizeof offer);
    omc_sha256(offer, (size_t)n, hash);
    if (v->variant == ROOM) golden("OFFER private_room", offer, (size_t)n);
    if (v->variant == FRIENDS_RANKED) golden("OFFER friends_ranked", offer, (size_t)n);
  }
  memcpy(v->commit, hash, 32);
  field(b, 9, hash, 32);
  CHECK(!b->bad && !omc_sign(&issuer, "omc1 ticket", b->p, b->n, sig));
  field(b, 15, sig, 64);
  digest(b, v->T);
  CHECK(!omc_verify(issuer.id, "omc1 ticket", b->p, b->n - 69, b->p + b->n - 64));
  if (v->variant == TRACE) golden("TICKET", b->p, b->n);
  else {
    omc_key trusted = test_key(91);
    CHECK(!!omc_verify(trusted.id, "omc1 ticket", b->p, b->n - 69, b->p + b->n - 64) ==
          (v->variant == UNTRUSTED));
  }
}

static void admission(fixture* v) {
  uint8_t mode[96], format[66], timing[12], transcript[64 * MAX];
  body b = {0}, identity = {0};
  int i, p;
  const char* schema = v->r.n_ports == 2 ? TOY_INPUT_SCHEMA : "pad-v1";
  memcpy(mode, v->fp, 32);
  memcpy(mode + 32, v->mode, strlen(v->mode));
  put16(format, WIDTH);
  memcpy(format + 2, schema, strlen(schema));
  put32(timing, FIRST), put32(timing + 4, 16683), put32(timing + 8, 1);
  for (i = 0; i < v->r.n_peers; i++) {
    omc_identity parsed;
    char player = (char)('A' + i);
    field(&identity, 1, v->session[i].id, 32);
    field(&identity, 2, v->nonce[i], 16);
    for (p = 0; p < v->r.n_ports; p++)
      if (v->r.ports[p].peer_id == i) field(&identity, 3, v->deleg[p], 104);
    CHECK(!identity.bad && !omc_identity_read(&parsed, identity.p, identity.n));
    for (p = 0; p < parsed.n_seats; p++)
      CHECK(!!omc_seat_check(&parsed.seats[p], v->profile, parsed.session.id, (uint8_t)p, NOW) ==
            (v->variant == EXPIRED && i == 0 && p == 0));
    field_u(&b, 1, OMC_WIRE_MINOR_V4, 1);
    text_field(&b, 2, v->profile);
    field(&b, 3, mode, 32 + strlen(v->mode));
    text_field(&b, 4, "test");
    field(&b, 5, &player, 1);
    field_u(&b, 7, 0, 1);
    field_u(&b, 8, 0, 1);
    text_field(&b, 10, "test-1");
    field_u(&b, 11, 0, 1);
    field(&b, 12, format, 2 + strlen(schema));
    text_field(&b, 13, "no-picks");
    field(&b, 14, v->D, 32);
    field(&b, 15, v->T, 32);
    field(&b, 16, identity.p, identity.n);
    field(&b, 17, timing, sizeof timing);
    field(&b, 18, v->policy, 4);
    digest(&b, transcript + 64 * i);
    broadcast(v, i, "HELLO", 1, &b);
    clear(&b), clear(&identity);
  }
  field(&b, 5, NULL, 0);
  for (i = 0; i < v->r.n_peers; i++) {
    digest(&b, transcript + 64 * i + 32);
    broadcast(v, i, "PROPOSAL", 2, &b);
  }
  clear(&b);
  omc_sha256(transcript, 64 * v->r.n_peers, v->G);
}

static void start(fixture* v) {
  body b = {0}, *a = &v->part;
  uint8_t setup[32], preimage[74], peer[81];
  int i;
  field(&b, 1, v->roster, v->roster_len);
  field(&b, 2, v->policy, 4);
  field(&b, 3, v->T, 32);
  field(&b, 4, v->G, 32);
  field(&b, 5, v->setup, 8);
  field_u(&b, 16, NOW, 8);
  digest(&b, setup);
  broadcast(v, 0, "SETUP", 3, &b);
  clear(&b);
  field(&b, 1, setup, 32);
  for (i = 1; i < v->r.n_peers; i++) broadcast(v, i, "ACCEPT", 10, &b);
  clear(&b);
  memcpy(preimage, "omc1 setup", 10);
  memcpy(preimage + 10, setup, 32);
  omc_sha256(v->setup, 8, preimage + 42);
  omc_sha256(preimage, sizeof preimage, v->S);
  field(&b, 1, v->S, 32);
  field(&b, 5, v->setup, 8);
  broadcast(v, 0, "BARRIER", 9, &b);
  clear(&b);

  field_u(a, 1, 2, 1);
  text_field(a, 2, v->profile);
  text_field(a, 3, v->mode);
  field(a, 4, v->roster, v->roster_len);
  field(a, 5, v->policy, 4);
  field(a, 6, v->T, 32);
  field(a, 7, v->G, 32);
  field(a, 8, v->S, 32);
  field_u(a, 9, NOW, 8);
  field_u(a, 10, v->l1[0], 8);
  for (i = 0; i < v->r.n_peers; i++) {
    peer[0] = (uint8_t)i;
    memcpy(peer + 1, v->session[i].id, 32);
    memcpy(peer + 33, v->nonce[i], 16);
    memcpy(peer + 49, v->fp, 32);
    field(a, 11, peer, sizeof peer);
  }
  field_u(a, 12, OMC_WIRE_MINOR_V4, 1);
  digest(a, v->A);
  field_u(&b, 1, v->l1[0], 8);
  field(&b, 2, v->S, 32);
  field(&b, 3, v->A, 32);
  for (i = 0; i < v->r.n_peers; i++) broadcast(v, i, "READY", 4, &b);
  broadcast(v, 0, "GO", 5, &b);
  clear(&b);
}

/* Merge streams by game port, including nonadjacent seats on the same machine. */
static void inputs(fixture* v, int f) {
  int i, j, p;
  uint8_t b[64], row[ROW], unpacked[ROW];
  for (i = 0; i < v->r.n_peers; i++) {
    size_t width = 0, packed;
    for (p = 0; p < v->r.n_ports; p++) {
      if (v->r.ports[p].peer_id != i) continue;
      memcpy(row + width, v->input + f * v->width + p * WIDTH, WIDTH);
      width += WIDTH;
    }
    CHECK(width);
    put32(b, FIRST + f), put32(b + 4, FIRST + f), put32(b + 8, FIRST + f);
    b[12] = 1;
    packed = omc_pack(row, width, width, 1, b + 13, sizeof b - 13);
    CHECK(packed);
    for (j = 0; j < v->r.n_peers; j++)
      if (i != j) packet(v, i, j, "INPUT", 32, b, 13 + packed);
    CHECK(!omc_unpack(b + 13, packed, unpacked, width, width, b[12]));
    for (p = 0; p < v->r.n_ports; p++) {
      const omc_port_v4* o = &v->r.ports[p];
      if (o->peer_id == i)
        memcpy(v->decoded + f * v->width + p * WIDTH, unpacked + o->local_seat * WIDTH, WIDTH);
    }
  }
  CHECK(!memcmp(v->decoded, v->input, (f + 1) * v->width));
}

/* ACK-only packets can acknowledge control pieces even with no new input. */
static void acks(fixture* v) {
  int i, j;
  uint8_t b[13] = {0};
  put32(b, FIRST + FRAMES), put32(b + 4, FIRST + FRAMES), put32(b + 8, FIRST + FRAMES);
  for (i = 0; i < v->r.n_peers; i++)
    for (j = 0; j < v->r.n_peers; j++)
      if (i != j) packet(v, i, j, "ACK", 32, b, sizeof b);
}

/* A signed group digest is only useful with the independently saved group. */
static void verify_group(const fixture* v, const body* receipt, const uint8_t issuer[32]) {
  omc_attempt_v4 attempt = {v->commit, "pool.example", issuer, v->fp, 1};
  const uint8_t *p = receipt->p, *value;
  size_t left = receipt->n;
  uint32_t len;
  int key;
  body a = {0}, b = {0};
  uint8_t hash[32], msg[32 + 53 + 10 * OMC_MAX_PORTS], sig[65];
  size_t signed_len = 0;
  omc_receipt_v4 r = {0};
  r.struct_size = sizeof r;
  while ((key = next_field(&p, &left, &value, &len))) {
    if (key == 1) {
      a.p = malloc(len), a.n = a.cap = len;
      CHECK(a.p);
      memcpy(a.p, value, len);
      omc_sha256(v->fp, 32, hash);
      field(&a, 13, hash, 32);
      digest(&a, msg);
      field(&b, 1, a.p, a.n);
    } else if (key == 5) {
      sig[0] = value[0];
      CHECK(!omc_sign(&v->session[sig[0]], "omc1 result", msg, signed_len, sig + 1));
      field(&b, 5, sig, sizeof sig);
    } else {
      if (key == 2) {
        CHECK(len <= sizeof msg - 32);
        memcpy(msg + 32, value, len);
        signed_len = len + 32;
      }
      field(&b, key, value, len);
    }
  }
  CHECK(!left && !b.bad && !omc_receipt_check_v4(&r, b.p, b.n, issuer, &attempt));
  attempt.group = hash;
  CHECK(!strcmp(omc_receipt_check_v4(&r, b.p, b.n, issuer, &attempt), "group"));
  CHECK(omc_receipt_read_v4(&r, b.p, b.n, issuer) == -1);
  clear(&a);
  clear(&b);
}

static void verify(const fixture* v, const body* b, const char* reason) {
  omc_receipt_v4 r = {0}, old;
  omc_key issuer = test_key(v->variant == TRACE ? 90 : 91);
  omc_attempt_v4 attempt = {v->commit, v->variant == TRACE ? "pool.example" : "rooms.example", issuer.id};
  const char* error;
  uint8_t hash[32];
  int i;
  CHECK(omc_receipt_read_v4(&r, b->p, b->n, issuer.id) == -1);
  r.struct_size = sizeof r;
  old = r;
  error = omc_receipt_check_v4(&r, b->p, b->n, issuer.id, &attempt);
  if (reason) {
    CHECK(error && !strcmp(reason, error));
    CHECK(omc_receipt_read_v4(&r, b->p, b->n, issuer.id) == -1 && !memcmp(&r, &old, sizeof r));
    return;
  }
  CHECK(!error && !omc_receipt_read_v4(&r, b->p, b->n, issuer.id));
  CHECK(!memcmp(r.match_id, v->A, 16) && !memcmp(r.ticket_hash, v->T, 32));
  CHECK(!memcmp(r.roster_hash, v->D, 32) && !memcmp(r.setup_hash, v->S, 32));
  CHECK(r.roster.struct_size == sizeof r.roster && r.result.struct_size == sizeof r.result);
  CHECK(r.roster.n_peers == v->r.n_peers && r.result.n_ports == v->r.n_ports);
  CHECK(r.result.final_l1 == v->l1[FRAMES] && r.result.input_hash == v->projection.input_hash);
  for (i = 0; i < v->r.n_peers; i++)
    CHECK(!memcmp(r.signers[i].session_key, v->session[i].id, 32) && r.signers[i].peer_id == i);
  for (i = 0; i < v->r.n_ports; i++)
    CHECK(!memcmp(r.players[i], v->deleg[i], 32) &&
          r.result.ports[i].placement == v->projection.ports[i].placement);
  if (v->variant == ROOM) {
    size_t signed_len = b->n;
    CHECK(r.roster.policy.friends && !r.roster.policy.queue && !r.roster.policy.share_replay);
    for (i = 0; i < 2; i++) {
      omc_voucher info;
      size_t n;
      int port;
      const void* bytes = omc_receipt_voucher(b->p, b->n, i, &port, &n);
      CHECK(bytes && port == i && !omc_voucher_read(&info, bytes, n));
      CHECK(!omc_voucher_check(bytes, n, issuer.id, NOW) && !strcmp(info.issuer, attempt.issuer) &&
            !memcmp(info.key_id, issuer.id, 8) && !strcmp(info.subject, i ? "seat-b" : "seat-a") &&
            !strcmp(info.profile, r.profile) && !memcmp(info.player, r.players[i], 32));
      signed_len -= 6 + n;
    }
    omc_sha256(b->p, signed_len, hash);
    CHECK(!memcmp(r.id, hash, 32) && !omc_receipt_read_v4(&r, b->p, signed_len, issuer.id));
  } else {
    digest(b, hash);
    CHECK(!memcmp(r.id, hash, 32));
  }
  if (v->r.n_ports == 2) verify_group(v, b, issuer.id);
  attempt.commit_digest = hash;
  CHECK(omc_receipt_check_v4(&r, b->p, b->n, issuer.id, &attempt));
  CHECK(omc_receipt_read_v4(&r, b->p, b->n - 1, issuer.id) == -1);
}

/* The site consumes these objects directly. For semantic failures, sign
 * the changed payload so the specific policy or coverage check has to run. */
static void receipt_examples(const fixture* v, const uint8_t* result, size_t len) {
  static const struct {
    const char *label, *signers, *vouchers;
    int bad_domain, short_result;
  } cases[] = {
    {"ACCEPT private_room", "0123", "01", 0, 0},
    {"PARTIAL missing_peer_signature", "012", "01", 0, 0},
    {"INVALID peer_signature_order", "0213", "01", 0, 0},
    {"INVALID duplicate_peer", "0113", "01", 0, 0},
    {"INVALID wrong_signature_domain", "0123", "01", 1, 0},
    {"INVALID voucher_order", "0123", "10", 0, 0},
    {"INVALID duplicate_voucher", "0123", "001", 0, 0},
    {"INVALID result_coverage", "0123", "01", 0, 1}
  };
  uint8_t vouchers[2][512], message[32 + 53 + 10 * OMC_MAX_PORTS], sig[65];
  size_t sizes[2], k;
  omc_key issuer = test_key(91);
  int i;
  CHECK(v->r.n_peers == 4 && v->r.n_ports == 4 && len == 93);
  for (i = 0; i < 2; i++) {
    omc_voucher voucher = {0};
    strcpy(voucher.issuer, "rooms.example");
    memcpy(voucher.key_id, issuer.id, 8);
    memcpy(voucher.player, v->deleg[i], 32);
    strcpy(voucher.subject, i ? "seat-b" : "seat-a");
    strcpy(voucher.profile, v->profile);
    voucher.not_before = NOW - 60, voucher.not_after = NOW + 3600;
    vouchers[i][0] = (uint8_t)i;
    sizes[i] = omc_voucher_write(&voucher, &issuer, vouchers[i] + 1, sizeof vouchers[i] - 1);
    CHECK(sizes[i] && !omc_voucher_check(vouchers[i] + 1, sizes[i], issuer.id, NOW));
  }
  for (k = 0; k < sizeof cases / sizeof cases[0]; k++) {
    body b = {0};
    const char* label = cases[k].label;
    size_t n = len;
    if (v->variant == FRIENDS_RANKED) label = "INVALID friends_ranked";
    if (v->variant == UNTRUSTED) label = "INVALID untrusted_issuer";
    if (v->variant == EXPIRED) label = "INVALID expired_delegation";
    memcpy(message, v->A, 32);
    memcpy(message + 32, result, len);
    if (cases[k].short_result) message[32 + 52]--, n -= 10;
    field(&b, 1, v->part.p, v->part.n);
    field(&b, 2, message + 32, n);
    for (i = 0; i < v->r.n_ports; i++) {
      uint8_t delegation[73];
      delegation[0] = v->r.ports[i].port;
      memcpy(delegation + 1, v->deleg[i] + 32, 72);
      field(&b, 3, delegation, sizeof delegation);
    }
    field(&b, 4, v->ticket.p, v->ticket.n);
    for (i = 0; cases[k].signers[i]; i++) {
      int peer = cases[k].signers[i] - '0';
      int wrong = cases[k].bad_domain && peer == 1;
      const omc_key* key = &v->session[peer];
      sig[0] = (uint8_t)peer;
      CHECK(!omc_sign(key, wrong ? "omc result1" : "omc1 result", message, n + 32, sig + 1));
      CHECK(!!omc_verify(key->id, "omc1 result", message, n + 32, sig + 1) == wrong);
      field(&b, 5, sig, sizeof sig);
    }
    for (i = 0; cases[k].vouchers[i]; i++) {
      int index = cases[k].vouchers[i] - '0';
      field(&b, 16, vouchers[index], 1 + sizes[index]);
    }
    CHECK(!b.bad);
    golden(label, b.p, b.n);
    verify(v, &b, !strncmp(label, "ACCEPT", 6) ? NULL : cases[k].bad_domain ?
           "signature" : strchr(label, ' ') + 1);
    clear(&b);
    if (v->variant != ROOM) break; /* only the first row with this contextual change */
  }
}

static void run_mesh(const fixture* v, const body* expected);

static void play(fixture* v) {
  uint8_t result[53 + 10 * OMC_MAX_PORTS], msg[32 + sizeof result], sig[65], hash[32];
  size_t len = 53 + 10 * v->r.n_ports;
  omc_result* r = &v->projection;
  body b = {0}, receipt = {0};
  int i, f;
  memcpy(msg, v->A, 32);
  for (f = 0; f < FRAMES; f++) {
    inputs(v, f);
    put32(result, FIRST + f);
    put64(result + 4, v->l1[f + 1]);
    omc_sha256(v->decoded, (f + 1) * v->width, result + 12);
    memcpy(msg + 32, result, 44);
    for (i = 0; i < v->r.n_peers; i++) {
      CHECK(!omc_sign(&v->session[i], "omc1 hash", msg, 76, sig));
      CHECK(!omc_verify(v->session[i].id, "omc1 hash", msg, 76, sig));
      field(&b, 1, result, 44);
      field(&b, 16, sig, 64);
      broadcast(v, i, "HASH", 6, &b);
      clear(&b);
    }
  }
  r->final_frame = get32(result), r->final_l1 = get64(result + 4);
  r->input_hash = omc_xxh3(v->decoded, FRAMES * v->width);
  put64(result + 44, r->input_hash);
  result[52] = r->n_ports = v->r.n_ports;
  for (i = 0; i < r->n_ports; i++) {
    const omc_port_v4* o = &v->r.ports[i];
    uint8_t* out = result + 53 + 10 * i;
    omc_port_result* q = &r->ports[i];
    out[0] = q->port = o->port;
    out[1] = o->peer_id, out[2] = o->local_seat, out[3] = o->team_id;
    out[4] = q->placement = (uint8_t)(1 + (o->team_id == OMC_TEAM_NONE ? i : o->team_id));
    out[5] = q->stocks = (uint8_t)(q->placement == 1);
    put32(out + 6, q->damage_bits = 0x42280000u + i);
  }
  if (v->variant != TRACE) {
    receipt_examples(v, result, len);
    return;
  }
  field(&b, 1, result, len);
  for (i = 0; i < v->r.n_peers; i++) broadcast(v, i, "RESULT", 8, &b);
  clear(&b);
  acks(v);

  field(&receipt, 1, v->part.p, v->part.n);
  field(&receipt, 2, result, len);
  for (i = 0; i < r->n_ports; i++) {
    uint8_t d[73];
    d[0] = r->ports[i].port;
    memcpy(d + 1, v->deleg[i] + 32, 72);
    field(&receipt, 3, d, sizeof d);
  }
  field(&receipt, 4, v->ticket.p, v->ticket.n);
  omc_sha256(result, len, hash);
  memcpy(msg + 32, result, len);
  for (i = 0; i < v->r.n_peers; i++) {
    sig[0] = (uint8_t)i;
    CHECK(!omc_sign(&v->session[i], "omc1 result", msg, len + 32, sig + 1));
    field(&b, 1, v->A, 32);
    field(&b, 2, hash, 32);
    field(&b, 16, sig + 1, 64);
    broadcast(v, i, "RECEIPT", 11, &b);
    clear(&b);
    field(&receipt, 5, sig, sizeof sig);
  }
  acks(v);
  digest(&receipt, hash);
  verify(v, &receipt, NULL);
  golden("COMPLETE", receipt.p, receipt.n);
  golden("RECEIPT_ID", hash, 32);
  {
    const uint8_t *p = receipt.p, *value;
    size_t left = receipt.n;
    uint32_t n;
    int key, signed_by = 0;
    while ((key = next_field(&p, &left, &value, &n))) {
      if (key == 1) omc_sha256(value, n, msg);
      if (key == 2) {
        CHECK(n == len);
        memcpy(msg + 32, value, n);
      }
      if (key != 5) continue;
      CHECK(n == 65 && value[0] == signed_by && signed_by < v->r.n_peers);
      CHECK(!omc_verify(v->session[signed_by].id, "omc1 result", msg, len + 32, value + 1));
      msg[32 + 53 + 3] ^= 1; /* a different team invalidates every signature */
      CHECK(omc_verify(v->session[signed_by].id, "omc1 result", msg, len + 32, value + 1));
      msg[32 + 53 + 3] ^= 1;
      signed_by++;
    }
    CHECK(left == 0 && signed_by == v->r.n_peers);
  }
  if (!writing) run_mesh(v, &receipt);
  clear(&receipt);
}

/* The singles case uses the actual toy. The multi-seat test profile's
 * entire state is the setup followed by the rows that have run so far. */
static uint64_t state(const fixture* v, const uint8_t* rows, int frames) {
  int i;
  if (v->r.n_ports == 2) {
    toy t;
    toy_start(&t, v->setup);
    for (i = 0; i < frames; i++) toy_run(&t, rows + i * v->width);
    return toy_l1(&t);
  } else {
    uint8_t bytes[8 + FRAMES * ROW];
    memcpy(bytes, v->setup, 8);
    memcpy(bytes + 8, rows, frames * v->width);
    return omc_xxh3(bytes, 8 + frames * v->width);
  }
}

typedef struct {
  omc_session* s;
  uint8_t box[32][1200], rows[FRAMES * ROW];
  size_t lens[32];
  int pending, started, ran, done;
} legacy;

static void send_legacy(void* ctx, const void* data, size_t len) {
  legacy* to = (legacy*)ctx;
  CHECK(to->pending < 32 && len <= 1200 && !memcmp(data, "OMC0", 4));
  memcpy(to->box[to->pending], data, len);
  to->lens[to->pending++] = len;
}

/* Exercise the installed v3 path with exactly the setup and samples used in
 * the frozen 1.0 examples. A v4 runtime loopback is a separate L1 test. */
static void identity(const fixture* v) {
  legacy sides[2] = {0};
  int i, tick;
  uint8_t wire[8 * (FRAMES + 1)];
  for (i = 0; i < 2; i++) {
    omc_config c = {0};
    c.struct_size = sizeof c;
    c.host = i == 0, c.secret = "conformance", c.secret_len = 11;
    c.profile = v->profile, c.build = "test", c.name = i ? "B" : "A";
    c.engine_release = "test-1", c.input_schema = v->r.n_ports == 2 ? TOY_INPUT_SCHEMA : "pad-v1";
    c.first_frame = FIRST, c.frame_us = 16683, c.hash_every = 1, c.input_bytes = WIDTH;
    c.send = send_legacy, c.ctx = &sides[1 - i];
    sides[i].s = omc_session_new(&c);
    CHECK(sides[i].s && !omc_offer_mode(sides[i].s, v->mode, v->fp));
  }
  for (tick = 0; tick < 100 && !(sides[0].done && sides[1].done); tick++) {
    uint64_t now = tick * 16683u;
    for (i = 0; i < 2; i++) {
      legacy* d = &sides[i];
      const omc_event* e;
      int j, n;
      for (j = 0; j < d->pending; j++) omc_receive(d->s, d->box[j], d->lens[j], now);
      d->pending = 0;
      if (d->started && d->ran < FRAMES)
        for (j = 0; j < v->r.n_ports; j++)
          if (v->r.ports[j].peer_id == i)
            CHECK(!omc_add_input(d->s, v->r.ports[j].port, v->input + d->ran * v->width + j * WIDTH));
      for (e = omc_update(d->s, now, &n); n--; e++) {
        switch (e->type) {
          case OMC_CONNECTED:
            if (!i) CHECK(!omc_setup(d->s, v->setup, 8, v->r.port_mask[0], v->r.port_mask[1]));
            break;
          case OMC_SETUP:
            if (i) break;
            CHECK(!omc_barrier(d->s, e->data, e->len));
            /* fall through */
          case OMC_BARRIER:
            CHECK(e->len == 8 && !memcmp(e->data, v->setup, 8));
            CHECK(!omc_ready(d->s, state(v, d->rows, 0)));
            break;
          case OMC_START: d->started = 1; break;
          case OMC_ADVANCE:
            CHECK(d->ran < FRAMES && e->frame == FIRST + d->ran && !e->rolling_back);
            memcpy(d->rows + d->ran * v->width, e->inputs, v->width);
            d->ran++;
            CHECK(!memcmp(d->rows, v->decoded, d->ran * v->width));
            CHECK(state(v, d->rows, d->ran) == v->l1[d->ran]);
            CHECK(!omc_add_hash(d->s, e->frame, v->l1[d->ran]));
            if (d->ran == FRAMES) CHECK(!omc_finish(d->s, &v->projection));
            break;
          case OMC_RESULT: d->done = 1; break;
          case OMC_DESYNC: case OMC_LEFT: case OMC_REJECTED: CHECK(0); break;
          default: break;
        }
      }
    }
  }
  for (i = 0; i < 2; i++) {
    omc_record* rec = omc_session_record(sides[i].s);
    omc_result result;
    uint64_t l1;
    int f;
    CHECK(sides[i].done && rec && !omc_record_start_l1(rec, &l1) && l1 == v->l1[0]);
    put64(wire, l1);
    CHECK(omc_record_hash_count(rec) == FRAMES);
    for (f = 0; f < FRAMES; f++) {
      uint32_t frame;
      CHECK(!omc_record_hash_at(rec, f, &frame, &l1) && frame == FIRST + f && l1 == v->l1[f + 1]);
      CHECK(!memcmp(omc_record_input(rec, frame), v->decoded + f * v->width, v->width));
      put64(wire + 8 + 8 * f, l1);
    }
    CHECK(!omc_record_result(rec, &result) && result.final_frame == v->projection.final_frame &&
          result.final_l1 == v->projection.final_l1 && result.input_hash == v->projection.input_hash &&
          result.n_ports == v->r.n_ports);
    for (f = 0; f < result.n_ports; f++) {
      const omc_port_result *a = &result.ports[f], *b = &v->projection.ports[f];
      CHECK(a->port == b->port && a->placement == b->placement && a->stocks == b->stocks &&
            a->damage_bits == b->damage_bits);
    }
    omc_session_free(sides[i].s);
  }
  golden("OMC0_INPUTS", v->decoded, FRAMES * v->width);
  golden("OMC0_L1", wire, sizeof wire);
}

static void open_vectors(const char* dir, const char* split) {
  char path[1024];
  name = split;
  CHECK(snprintf(path, sizeof path, "%s/%s.txt", dir, split) < (int)sizeof path);
  file = fopen(path, writing ? "wb" : "rb");
  CHECK(file);
}

static void close_vectors(void) {
  CHECK(writing || fgetc(file) == EOF);
  CHECK(!ferror(file) && !fclose(file));
}

#include "session_v4.inc"

static void example(const char* dir, const char* split, uint8_t number, const char* owners,
                    const char* teams, uint8_t queue, uint8_t friends, uint8_t share, int variant) {
  fixture v = {0};
  int i, f;
  v.variant = variant;
  if (variant == TRACE) open_vectors(dir, split);
  v.r.struct_size = sizeof v.r;
  v.r.policy.drop_policy = v.policy[0] = OMC_DROP_VOID_ALL;
  v.r.policy.queue = v.policy[1] = queue;
  v.r.policy.friends = v.policy[2] = friends;
  v.r.policy.share_replay = v.policy[3] = share;
  v.r.n_ports = (uint8_t)strlen(owners);
  v.width = WIDTH * v.r.n_ports;
  v.profile = v.r.n_ports == 2 ? TOY_PROFILE : "ports-test@1";
  v.mode = v.r.n_ports == 2 ? "1v1" : teams ? "teams" : "ffa";
  memset(v.id, number, 16);
  omc_sha256(v.mode, strlen(v.mode), v.fp);
  put32(v.setup, 7), put32(v.setup + 4, FRAMES);
  for (i = 0; i < v.r.n_ports; i++) {
    omc_port_v4* o = &v.r.ports[i];
    o->port = (uint8_t)i;
    o->peer_id = (uint8_t)(owners[i] - '0');
    o->team_id = (uint8_t)(teams ? teams[i] - '0' : OMC_TEAM_NONE);
    CHECK(o->peer_id < MAX);
    if (v.r.n_peers <= o->peer_id) v.r.n_peers = o->peer_id + 1;
    v.r.port_mask[o->peer_id] |= (uint8_t)(1 << o->port);
    for (f = 0; f < FRAMES; f++) {
      uint8_t* pad = v.input + f * v.width + i * WIDTH;
      pad[0] = (uint8_t)(1 + i + f);
      pad[1] = (uint8_t)(i - f);
      pad[2] = (uint8_t)((i + f) % 3);
    }
  }
  for (f = 0; f <= FRAMES; f++) v.l1[f] = state(&v, v.input, f);
  ticket(&v);
  if (v.r.port_mask[0] == 5) {
    uint8_t row[32 + 2*104], vouchers[8];
    char hand[sizeof row * 2 + 1];
    omc_identity me;
    size_t j, n;
    memcpy(row, v.session[0].secret, 32);
    memcpy(row + 32, v.deleg[0], 104);
    memcpy(row + 136, v.deleg[2], 104);
    for (j = 0; j < sizeof row; j++) snprintf(hand + 2*j, 3, "%02x", row[j]);
    CHECK(!omc_identity_with_voucher(&me, hand, "01,0203", v.profile, vouchers, sizeof vouchers, &n));
    CHECK(me.n_seats == 2 && n == 3 && me.seats[1].voucher_len[0] == 2 &&
          !memcmp(me.seats[1].voucher[0], vouchers + 1, 2) && me.seats[0].voucher_len[0] == 1);
    {
      body attachments = {0}, copy = {0};
      static const uint8_t want[] = {16,0,0,0,2,0,0, 16,0,0,0,2,0,1, 16,0,0,0,3,2,2,3};
      me.seats[0].voucher[1] = "\0";
      me.seats[0].voucher_len[1] = 1;
      me.seats[0].n_vouchers = 2;
      CHECK(!omc_local_vouchers_v4(&attachments, &me, &v.r, 0));
      omc_append_vouchers_v4(&copy, &attachments);
      CHECK(copy.n == sizeof want && !memcmp(copy.p, want, sizeof want));
      clear(&attachments);
      clear(&copy);
      me.seats[0].voucher[1] = me.seats[0].voucher[0];
      CHECK(omc_local_vouchers_v4(&attachments, &me, &v.r, 0));
      clear(&attachments);
    }
    memcpy(hand + 272, hand + 64, 208);
    CHECK(omc_identity_from_hex(&me, hand, v.profile) == -1);
  }
  admission(&v);
  start(&v);
  play(&v);
  if (v.r.n_peers == 2) identity(&v);
  clear(&v.ticket), clear(&v.part);
  if (variant != TRACE) return;
  close_vectors();
  printf("%s: %u peers, %u ports%s\n", name, v.r.n_peers, v.r.n_ports,
         v.r.n_peers == 2 ? ", identical OMC0 gameplay" : "");
}

int main(int argc, char** argv) {
  const char* dir = argv[argc - 1];
  writing = argc == 3 && !strcmp(argv[1], "--write");
  if (argc != 2 && !writing) return 2;
  example(dir, "1+1", 1, "01", NULL, OMC_QUEUE_UNRANKED, 0, 1, TRACE);
  example(dir, "2+1", 2, "010", NULL, OMC_QUEUE_UNRANKED, 1, 0, TRACE);
  example(dir, "2+2", 3, "0101", "0101", OMC_QUEUE_UNRANKED, 1, 1, TRACE);
  example(dir, "2+1+1", 4, "0120", "0011", OMC_QUEUE_UNRANKED, 0, 0, TRACE);
  example(dir, "4x1", 5, "0123", "0101", OMC_QUEUE_RANKED, 0, 1, TRACE);
  open_vectors(dir, "receipt-cases");
  example(dir, NULL, 6, "0123", "0101", OMC_QUEUE_UNRANKED, 1, 0, ROOM);
  example(dir, NULL, 6, "0123", "0101", OMC_QUEUE_RANKED, 1, 0, FRIENDS_RANKED);
  example(dir, NULL, 6, "0123", "0101", OMC_QUEUE_UNRANKED, 1, 0, UNTRUSTED);
  example(dir, NULL, 6, "0123", "0101", OMC_QUEUE_UNRANKED, 1, 0, EXPIRED);
  close_vectors();
  puts("receipt cases: private room, 1 partial and 9 invalid");
  return 0;
}
