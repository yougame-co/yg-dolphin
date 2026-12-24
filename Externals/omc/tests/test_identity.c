/* Keys, vouchers, tickets, and the receipt of every way a match can end.
 *   test_identity vectors/receipts.txt           compare
 *   test_identity --write vectors/receipts.txt   after a deliberate change
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#endif
#include <stdio.h>
#include <stdlib.h>

#include "omc/session.h"
#include "toy.h"
#include "omc/archive.h"
#include "../src/bytes.h"

#define LAST (TOY_FIRST + 99)
#define NOW 1800000000u
static int failed;
#define CHECK(x) \
  do { \
    if (!(x)) failed++, printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); \
  } while (0)

static omc_key key_of(int n) { /* the test keys: 32 times the same byte */
  omc_key k;
  uint8_t secret[32];
  memset(secret, n, 32), omc_key_load(&k, secret);
  return k;
}

/* ---- the vectors file ---- */

static char* text;
static size_t text_len;
static void hex(const uint8_t* p, size_t n) {
  while (n--) text_len += (size_t)sprintf(text + text_len, "%02x", *p++);
}
static void line(const char* name, const char* what, const uint8_t* id, const uint8_t* match, const void* p,
                 size_t n) {
  text_len += (size_t)sprintf(text + text_len, "%s %s ", name, what);
  if (id) hex(id, 32);
  else text[text_len++] = '-';
  text[text_len++] = ' ';
  if (match) hex(match, 16);
  else text[text_len++] = '-';
  text[text_len++] = ' ';
  hex((const uint8_t*)p, n), text[text_len++] = '\n', text[text_len] = 0;
}

/* ---- a match ---- */

typedef struct {
  const char* name;
  int quits;   /* 1 + the side that leaves instead of sending its result */
  int early;   /* and it leaves in the middle */
  int differs; /* the guest's game goes wrong */
  int wins;    /* who won, says whoever finishes */
  int plain;   /* 1 + a side without an identity */
  int forged;  /* the guest: 1 its player key never allowed its session key, 2 it shows the host's key */
  int start;   /* what the host's clock says, seconds from now */
} way;

typedef struct side {
  omc_session* s;
  struct side* peer;
  const way* w;
  uint32_t bot;
  uint8_t in[TOY_BYTES];
  int port, playing, over;
  uint8_t box[64][1200];
  size_t box_len[64];
  int n_box;
  toy t, saved[64];
  uint8_t receipt[8192];
  size_t len;
} side;

static side h, g;
static uint8_t ticket[1024], voucher[1024];
static size_t ticket_len, voucher_len;

static void send_to(void* ctx, const void* p, size_t n) {
  side* to = ((side*)ctx)->peer;
  if (to->n_box < 64) memcpy(to->box[to->n_box], p, n), to->box_len[to->n_box++] = n;
}

static void frame(side* d, uint64_t now) {
  static const uint8_t setup[8] = {0, 0, 0, 7, 0, 0, 7, 8};
  const omc_event* e;
  int n, i;
  for (i = 0; i < d->n_box; i++) omc_receive(d->s, d->box[i], d->box_len[i], now);
  d->n_box = 0;
  if (d->playing) toy_bot(&d->bot, d->in), omc_add_input(d->s, d->port, d->in);
  for (e = omc_update(d->s, now, &n); n--; e++) switch (e->type) {
      case OMC_CONNECTED:
        if (!d->port) omc_setup(d->s, setup, 8, 1, 2);
        break;
      case OMC_SETUP:
        if (d->port) break;
        omc_barrier(d->s, e->data, e->len);
        /* fall through */
      case OMC_BARRIER: toy_start(&d->t, e->data), omc_ready(d->s, toy_l1(&d->t)); break;
      case OMC_START: d->playing = 1; break;
      case OMC_SAVE: d->saved[e->frame % 64] = d->t; break;
      case OMC_LOAD: d->t = d->saved[e->frame % 64]; break;
      case OMC_ADVANCE:
        toy_run(&d->t, e->inputs);
        if (d->w->differs && d->port && e->frame == 170) d->t.hp[0]++;
        if (e->frame % TOY_EVERY == 0) omc_add_hash(d->s, e->frame, toy_l1(&d->t));
        if (d->w->quits == d->port + 1 && e->frame == (uint32_t)(d->w->early ? 200 : LAST)) {
          omc_leave(d->s, "quit"), d->playing = 0, d->over = 1;
        } else if (e->frame == LAST) {
          omc_result r = {0};
          r.final_frame = LAST, r.final_l1 = toy_l1(&d->t), r.n_ports = 2;
          r.ports[0].placement = (uint8_t)(1 + d->w->wins), r.ports[1].port = 1;
          r.ports[1].placement = (uint8_t)(2 - d->w->wins), r.ports[!!d->w->wins].stocks = 2;
          r.ports[0].damage_bits = 0x42280000u;
          omc_finish(d->s, &r);
        }
        break;
      case OMC_RESULT:
      case OMC_DESYNC:
      case OMC_LEFT: {
        const void* p = omc_session_receipt(d->s, &d->len);
        if (p) memcpy(d->receipt, p, d->len);
        d->playing = 0, d->over = 1;
        break;
      }
      default: break;
    }
}

/* Two peers exchange signatures by digest, never exchanging private recordings. */
static uint8_t upload[8192], signatures[2][64];
static size_t uploaded;
static int posts, side_posting;
static const char* archive_out;
static int safe_setup(void* ctx, const uint8_t* setup, size_t len) {
  (void)ctx;
  return len == 8 && setup[3] == 7;
}
static int post_archive(void* ctx, const char* suffix, const uint8_t* data, size_t n, uint8_t peer[64]) {
  char json[4097], *p;
  size_t k = get32(data), i;
  (void)ctx;
  ++posts;
  if (k > 4096 || n < 4 + k) return 400;
  memcpy(json, data + 4, k), json[k] = 0;
  if (!strcmp(suffix, "/votes")) {
    CHECK(k + 4 == n);
    p = strstr(json, "\"signatures\":[");
    if (!p || !(p = strchr(p + 14, '"'))) return 400;
    ++p;
    for (i = 0; i < 64; ++i) {
      unsigned x;
      if (sscanf(p + i * 2, "%02x", &x) != 1) return 400;
      signatures[side_posting][i] = (uint8_t)x;
    }
    if (!side_posting) return 202;
    memcpy(peer, signatures[0], 64);
    return 200;
  }
  CHECK(!*suffix && n > k + 4 && n < sizeof upload);
  if (n >= sizeof upload) return 400;
  memcpy(upload, data, n), uploaded = n;
  return 201;
}
static void archive_test(omc_key* session) {
  omc_archive a = {sizeof a, TOY_PROFILE, "1v1", 4, 1, {1, 1}, {{1}, {2}}, NULL, safe_setup, post_archive};
  omc_record *host = omc_session_record(h.s), *guest = omc_session_record(g.s), *saved;
  size_t offset;
  CHECK(!omc_record_set(host, "build", "private") && !omc_record_set(host, "path", "/local"));
  CHECK(!omc_record_set(host, "no_pause", "1")); /* the guest's build doesn't write it: both sign one file */
  a.share_replay[1] = 0;
  CHECK(omc_archive_publish(&a, host, h.receipt, h.len, session) == OMC_ARCHIVE_SKIPPED);
  a.share_replay[1] = 1, a.public_audience = 0;
  CHECK(omc_archive_publish(&a, guest, g.receipt, g.len, session + 1) == OMC_ARCHIVE_SKIPPED);
  a.public_audience = 1;
  CHECK(!posts);
  CHECK(omc_archive_publish(&a, host, h.receipt, h.len, session) == OMC_ARCHIVE_PENDING);
  CHECK(posts == 1 && !uploaded);
  side_posting = 1;
  CHECK(omc_archive_publish(&a, guest, g.receipt, g.len, session + 1) == OMC_ARCHIVED);
  CHECK(posts == 3 && uploaded);
  if (!uploaded) return;
  offset = 4 + get32(upload);
  saved = omc_record_load(upload + offset, uploaded - offset);
  CHECK(saved && !strcmp(omc_record_get(saved, "build"), "shared") &&
        !omc_record_get(saved, "path") && !omc_record_get(saved, "other-build") &&
        !omc_record_get(saved, "no_pause") && omc_record_hash_count(saved));
  omc_record_free(saved);
  CHECK(!omc_archive_verify(&a, h.receipt, h.len, upload + offset, uploaded - offset, signatures));
  if (archive_out) {
    FILE* f = fopen(archive_out, "wb");
    CHECK(f && fwrite(upload, 1, uploaded, f) == uploaded);
    if (f) fclose(f);
  }
  signatures[0][0] ^= 1;
  CHECK(omc_archive_verify(&a, h.receipt, h.len, upload + offset, uploaded - offset, signatures));
  CHECK(omc_archive_publish(&a, guest, g.receipt, g.len, session + 1) == OMC_ARCHIVE_FAILED);
  CHECK(posts == 4);
  signatures[0][0] ^= 1;
  a.declarations[1][0]++;
  CHECK(omc_archive_verify(&a, h.receipt, h.len, upload + offset, uploaded - offset, signatures));
  a.declarations[1][0]--;
  upload[uploaded - 1] ^= 1;
  CHECK(omc_archive_verify(&a, h.receipt, h.len, upload + offset, uploaded - offset, signatures));
}

/* A host uploader takes this peer's vote and the public file together and pairs the votes
 * itself (YouGame Native's yg_online_archive_vote). It sends the file only once both peers
 * signed, so either peer's veto leaves the result alone. */
static struct {
  uint8_t vote[2][4100], file[2][8192];
  size_t vote_len[2], file_len[2];
  int calls;
} uploader;
static int handoff_archive(void* ctx, const uint8_t* vote, size_t n, const uint8_t* file, size_t bytes) {
  int side = *(const int*)ctx;
  ++uploader.calls;
  CHECK(n > 4 && n == 4 + get32(vote) && n <= sizeof uploader.vote[0] && bytes && bytes <= sizeof uploader.file[0]);
  if (n > sizeof uploader.vote[0] || bytes > sizeof uploader.file[0]) return 0;
  memcpy(uploader.vote[side], vote, n), uploader.vote_len[side] = n;
  memcpy(uploader.file[side], file, bytes), uploader.file_len[side] = bytes;
  return 1;
}
/* Signature side of a vote: index 0 or 1 of "signatures", the other null. */
static int vote_side(const uint8_t* vote, size_t n, uint8_t sig[64]) {
  char json[4097], *p;
  size_t k = get32(vote), i;
  int side;
  if (k > 4096 || n != 4 + k) return -1;
  memcpy(json, vote + 4, k), json[k] = 0;
  if (!(p = strstr(json, "\"signatures\":["))) return -1;
  p += 14;
  side = !strncmp(p, "null,", 5);
  if (side) p += 5;
  if (*p != '"') return -1;
  for (i = 0; i < 64; ++i) {
    unsigned x;
    if (sscanf(p + 1 + i * 2, "%02x", &x) != 1) return -1;
    sig[i] = (uint8_t)x;
  }
  return side;
}
static int refuse_archive(void* ctx, const uint8_t* vote, size_t n, const uint8_t* file, size_t bytes) {
  (void)ctx, (void)vote, (void)n, (void)file, (void)bytes;
  return 0;
}
static void handoff_test(omc_key* session) {
  static int sides[2] = {0, 1};
  omc_archive a = {sizeof a, TOY_PROFILE, "1v1", 4, 1, {1, 1}, {{1}, {2}}, &sides[0], safe_setup, NULL,
                   handoff_archive};
  omc_archive b = a;
  omc_record *host = omc_session_record(h.s), *guest = omc_session_record(g.s);
  CHECK(omc_record_get(host, "no_pause") && !omc_record_get(guest, "no_pause"));
  uint8_t sig[2][64];
  int before = posts;
  b.ctx = &sides[1];
  memset(&uploader, 0, sizeof uploader);
  /* The guest vetoes: only the host's vote reaches the uploader, so no file can publish. */
  b.share_replay[1] = 0;
  CHECK(omc_archive_publish(&a, host, h.receipt, h.len, session) == OMC_ARCHIVE_PENDING);
  CHECK(omc_archive_publish(&b, guest, g.receipt, g.len, session + 1) == OMC_ARCHIVE_SKIPPED);
  CHECK(uploader.calls == 1 && uploader.vote_len[0] && !uploader.vote_len[1] && posts == before);
  /* Both share: each hands over one signature and the identical public file. */
  b.share_replay[1] = 1;
  CHECK(omc_archive_publish(&b, guest, g.receipt, g.len, session + 1) == OMC_ARCHIVE_PENDING);
  CHECK(uploader.calls == 2 && posts == before);
  CHECK(uploader.file_len[0] == uploader.file_len[1] &&
        !memcmp(uploader.file[0], uploader.file[1], uploader.file_len[0]));
  CHECK(vote_side(uploader.vote[0], uploader.vote_len[0], sig[0]) == 0);
  CHECK(vote_side(uploader.vote[1], uploader.vote_len[1], sig[1]) == 1);
  CHECK(!omc_archive_verify(&a, h.receipt, h.len, uploader.file[0], uploader.file_len[0],
                            (const uint8_t(*)[64])sig));
  /* A refused handoff is a failure, never a fall back to post. */
  a.handoff = refuse_archive;
  a.post = post_archive;
  CHECK(omc_archive_publish(&a, host, h.receipt, h.len, session) == OMC_ARCHIVE_FAILED && posts == before);
  /* The older layout has no handoff field: post publishes as before. */
  a.size = (uint32_t)OMC_ARCHIVE_SIZE_V1;
  side_posting = 0;
  CHECK(omc_archive_publish(&a, host, h.receipt, h.len, session) == OMC_ARCHIVE_PENDING && posts == before + 1);
  a.size = (uint32_t)OMC_ARCHIVE_SIZE_V1 + 1;
  CHECK(omc_archive_publish(&a, host, h.receipt, h.len, session) == OMC_ARCHIVE_SKIPPED);
}

static void match(const way* w) {
  static const uint8_t fp[32] = {1, 2, 3};
  omc_key player[2], session[2];
  uint64_t now = 0;
  int i;
  memset(&h, 0, sizeof h), memset(&g, 0, sizeof g);
  g.port = 1, h.bot = 11, g.bot = 12, h.peer = &g, g.peer = &h;
  for (i = 0; i < 2; i++) {
    side* d = i ? &g : &h;
    omc_identity me;
    omc_config c = {sizeof c};
    player[i] = key_of(1 + i), session[i] = key_of(w->forged == 2 ? 3 : 3 + i);
    CHECK(!omc_identity_new(&me, &session[i]));
    memset(me.nonce, 0x10 + i, 16);
    omc_seat_sign(&me.seats[0], &player[i], TOY_PROFILE, session[w->forged && i ? 0 : i].id, 0, NOW + 3600);
    me.n_seats = 1;
    if (!i) me.seats[0].voucher[0] = voucher, me.seats[0].voucher_len[0] = voucher_len, me.seats[0].n_vouchers = 1;
    me.ticket = ticket, me.ticket_len = ticket_len;
    c.host = !i, c.secret = "conformance", c.secret_len = 11, c.profile = TOY_PROFILE, c.build = "test";
    c.input_bytes = TOY_BYTES, c.first_frame = TOY_FIRST, c.hash_every = TOY_EVERY;
    c.frame_us = 16683, c.delay = 1, c.max_prediction = 7, c.send = send_to, c.ctx = d;
    c.me = w->plain == i + 1 ? NULL : &me, c.unix_time = (uint64_t)((int64_t)NOW + w->start);
    d->s = omc_session_new(&c), d->w = w;
    omc_offer_mode(d->s, "1v1", fp);
  }
  for (i = 0; i < 400; i++, now += 16683) frame(&h, now), frame(&g, now);
  CHECK(h.over && g.over);
  if (!w->name) archive_test(session), handoff_test(session);
  omc_session_free(h.s), omc_session_free(g.s);
}

/* The receipt is right, and no byte of it can change. */
static omc_receipt good(const side* d, const char* name, omc_receipt_kind kind) {
  static const char* kinds[] = {"", "complete", "one-sided", "void", "unfinished"};
  omc_receipt r, bad;
  uint8_t b[8192];
  const uint8_t* v;
  size_t i, n;
  int port;
  memcpy(b, d->receipt, d->len);
  CHECK(d->len && !omc_receipt_read(&r, b, d->len) && r.kind == kind);
  v = (const uint8_t*)omc_receipt_voucher(b, d->len, 0, &port, &n);
  CHECK(v && port == 0 && n == voucher_len && !memcmp(v, voucher, n));
  if (!v) return r;
  for (i = 0; i < (size_t)(v - b) - 6; i++) {
    b[i] ^= 1;
    if (!omc_receipt_read(&bad, b, d->len)) failed++, printf("FAIL %s: byte %d can change\n", name, (int)i);
    b[i] ^= 1;
  }
  CHECK(!omc_receipt_read(&bad, b, (size_t)(v - b) - 6) && !memcmp(bad.id, r.id, 32)); /* without the voucher */
  CHECK(omc_receipt_read(&bad, b, d->len - 1));
  CHECK(r.n_ports == 2 && !memcmp(r.ports[1].player, key_of(2).id, 32) && r.ports[1].machine == 1);
  CHECK(r.ticket_len == ticket_len && r.count == 1);
  line(name, kinds[kind], r.id, r.match, b, d->len);
  return r;
}

static void set_identity(const char* v) {
#ifdef _WIN32
  _putenv_s("OMC_IDENTITY", v);
#else
  if (*v) setenv("OMC_IDENTITY", v, 1);
  else unsetenv("OMC_IDENTITY");
#endif
}

/* What omc-client -matchmade hands the game: a new session key, with the player's seat 0 signed for it. */
static void handed(const omc_key* player) {
  omc_key session;
  omc_seat s;
  omc_identity me;
  uint8_t b[136];
  char h[2 * sizeof b + 1];
  size_t i;
  CHECK(!omc_key_new(&session) && !omc_seat_sign(&s, player, TOY_PROFILE, session.id, 0, NOW + 3600));
  memcpy(b, session.secret, 32), memcpy(b + 32, s.player, 32);
  for (i = 0; i < 8; i++) b[64 + i] = (uint8_t)(s.not_after >> (56 - 8 * i));
  memcpy(b + 72, s.delegation, 64);
  for (i = 0; i < sizeof b; i++) sprintf(h + 2 * i, "%02x", b[i]);
  set_identity(h);
  CHECK(!omc_identity_handed(&me, TOY_PROFILE) && me.n_seats == 1 && !memcmp(me.session.id, session.id, 32));
  CHECK(!memcmp(me.seats[0].player, player->id, 32) && !omc_seat_check(&me.seats[0], TOY_PROFILE, session.id, 0, NOW));
  CHECK(omc_identity_handed(&me, "toy@1") == -1);
  h[200] = h[200] == '0' ? '1' : '0', set_identity(h);
  CHECK(omc_identity_handed(&me, TOY_PROFILE) == -1);
  h[10] = 0, set_identity(h);
  CHECK(omc_identity_handed(&me, TOY_PROFILE) == -1);
  set_identity("");
  CHECK(omc_identity_handed(&me, TOY_PROFILE) == 1);
}

static void keys(void) {
  /* RFC 8032, test 2 */
  static const uint8_t secret[32] = {0x4c, 0xcd, 0x08, 0x9b, 0x28, 0xff, 0x96, 0xda, 0x9d, 0xb6, 0xc3,
                                     0x46, 0xec, 0x11, 0x4e, 0x0f, 0x5b, 0x8a, 0x31, 0x9f, 0x35, 0xab,
                                     0xa6, 0x24, 0xda, 0x8c, 0xf6, 0xed, 0x4f, 0xb8, 0xa6, 0xfb};
  static const uint8_t pub[4] = {0x3d, 0x40, 0x17, 0xc3}, want[4] = {0x92, 0xa0, 0x09, 0xa9};
  omc_key k, other, issuer = key_of(9);
  omc_voucher o = {0}, back;
  omc_ticket t = {0}, tb;
  omc_seat s;
  /* By test key 5, with a point of order 2 in R: some libraries accept it, most refuse. */
  static const uint8_t twisted[64] = {
      0x76, 0x98, 0x5c, 0xdb, 0xd2, 0x36, 0x4a, 0x74, 0x43, 0x97, 0xb7, 0x73, 0xed, 0x9a, 0x33, 0x93,
      0x3a, 0x0d, 0x93, 0x90, 0xc3, 0x77, 0x5a, 0x2a, 0xa1, 0x6f, 0xe4, 0xf8, 0xcb, 0x23, 0x5a, 0x8d,
      0x2d, 0x8b, 0x69, 0x0d, 0x80, 0xac, 0xc3, 0x54, 0x73, 0x9b, 0x9a, 0xa4, 0x54, 0xc1, 0xa1, 0xa1,
      0xe1, 0x30, 0x15, 0xff, 0x11, 0xf3, 0xe4, 0xec, 0x06, 0xf0, 0x1e, 0x56, 0x4f, 0x92, 0x04, 0x0c};
  static const uint8_t nobody[32] = {0}, one[64] = {1}; /* a "signature" that fits any message */
  uint8_t sig[64], b[1024];
  size_t i;
  k = key_of(5);
  CHECK(omc_verify(k.id, "omc result1", "hello", 5, twisted));
  for (i = 0; i < 64; i++) b[0] = (uint8_t)i, failed += !omc_verify(nobody, "", b, 1, one);
  omc_key_load(&k, secret);
  CHECK(!memcmp(k.id, pub, 4) && !omc_sign(&k, "", "r", 1, sig) && !memcmp(sig, want, 4));
  CHECK(!omc_verify(k.id, "", "r", 1, sig) && omc_verify(k.id, "", "s", 1, sig));
  CHECK(!omc_key_new(&k) && !omc_key_new(&other) && memcmp(k.id, other.id, 32));

  CHECK(!omc_seat_sign(&s, &k, TOY_PROFILE, other.id, 0, NOW + 100));
  CHECK(!omc_seat_check(&s, TOY_PROFILE, other.id, 0, NOW) && omc_seat_check(&s, TOY_PROFILE, other.id, 1, NOW));
  CHECK(omc_seat_check(&s, "toy@1", other.id, 0, NOW) && omc_seat_check(&s, TOY_PROFILE, k.id, 0, NOW));
  CHECK(omc_seat_check(&s, TOY_PROFILE, other.id, 0, NOW + 101));
  CHECK(omc_seat_check(&s, TOY_PROFILE, other.id, 0, NOW - OMC_DAY));

  handed(&k);

  strcpy(o.issuer, "example.org"), strcpy(o.subject, "player-17"), strcpy(o.profile, TOY_PROFILE);
  memcpy(o.player, key_of(1).id, 32), o.not_before = NOW - 60, o.not_after = NOW + OMC_DAY, o.key_id[7] = 1;
  voucher_len = omc_voucher_write(&o, &issuer, voucher, sizeof voucher);
  CHECK(voucher_len && !omc_voucher_read(&back, voucher, voucher_len) && !memcmp(&back, &o, sizeof o));
  CHECK(!omc_voucher_check(voucher, voucher_len, issuer.id, NOW));
  CHECK(omc_voucher_check(voucher, voucher_len, k.id, NOW));
  CHECK(omc_voucher_check(voucher, voucher_len, issuer.id, NOW + OMC_DAY + 1));
  memcpy(b, voucher, voucher_len);
  for (i = 0; i < voucher_len; i++) b[i] ^= 1, failed += !omc_voucher_check(b, voucher_len, issuer.id, NOW), b[i] ^= 1;
  strcpy(o.subject, "two\nlines");
  CHECK(!omc_voucher_write(&o, &issuer, b, sizeof b));

  strcpy(t.matchmaker, "example.org"), strcpy(t.profile, TOY_PROFILE), strcpy(t.mode, "1v1");
  t.key_id[7] = 1, t.fingerprint[0] = 1, t.fingerprint[1] = 2, t.fingerprint[2] = 3, t.not_after = NOW + 600;
  memset(t.id, 0x77, 16), t.n_seats = 2, t.seats[1].machine = 1, t.seats[1].team = 1;
  memcpy(t.seats[0].player, key_of(1).id, 32), memcpy(t.seats[1].player, key_of(2).id, 32);
  ticket_len = omc_ticket_write(&t, &issuer, ticket, sizeof ticket);
  CHECK(ticket_len && !omc_ticket_read(&tb, ticket, ticket_len) && !memcmp(&tb, &t, sizeof t));
  CHECK(!omc_ticket_check(ticket, ticket_len, issuer.id, NOW));
  CHECK(omc_ticket_check(ticket, ticket_len, issuer.id, NOW + 601));
  memcpy(b, ticket, ticket_len);
  for (i = 0; i < ticket_len; i++) b[i] ^= 1, failed += !omc_ticket_check(b, ticket_len, issuer.id, NOW), b[i] ^= 1;
  line("voucher", "good", NULL, NULL, voucher, voucher_len), line("ticket", "good", NULL, NULL, ticket, ticket_len);
}

int main(int argc, char** argv) {
  static const way complete = {0}, guest_quits = {"", 2, 0, 0, 0, 0, 0, 0}, host_quits = {"", 1, 0, 0, 1, 0, 0, 0},
                   early = {"", 2, 1, 0, 0, 0, 0, 0}, desync = {"", 0, 0, 1, 0, 0, 0, 0},
                   plain = {"", 0, 0, 0, 0, 2, 0, 0}, forged = {"", 0, 0, 0, 0, 0, 1, 0},
                   mirror = {"", 0, 0, 0, 0, 0, 2, 0},
                   late = {"", 0, 0, 0, 0, 0, 0, 2 * 86400};
  int write = argc == 3 && !strcmp(argv[1], "--write");
  char* old = (char*)calloc(1, 1 << 20);
  omc_receipt r, a, b;
  size_t len;
  FILE* f;
  text = (char*)calloc(1, 1 << 20);
  if (argc < 2 || !old || !text) return 2;
  text_len = (size_t)sprintf(text, "# name, kind, receipt id, match id, bytes. The keys: docs/IDENTITY.md\n");
  keys();

  if (argc == 4 && !strcmp(argv[1], "--archive")) archive_out = argv[2];
  match(&complete);
  CHECK(h.len == g.len && !memcmp(h.receipt, g.receipt, h.len)); /* both hold the same one */
  r = good(&h, "complete", OMC_COMPLETE);
  CHECK(r.signed_by == 3 && r.result.final_frame == LAST && r.result.ports[0].placement == 1 && r.in_time);
  CHECK(r.start == NOW && r.result.ports[0].damage_bits == 0x42280000u);
  h.receipt[h.len - voucher_len - 100] ^= 1;
  line("tampered", "refused", NULL, NULL, h.receipt, h.len);

  match(&guest_quits), a = good(&h, "guest-left", OMC_ONE_SIDED);
  match(&host_quits), b = good(&g, "host-left-other-winner", OMC_ONE_SIDED);
  CHECK(a.signed_by == 1 && b.signed_by == 2 && a.last[1] == 210 && b.last[0] == 210 && !a.last[0]);
  CHECK(!memcmp(a.match, b.match, 16) && !memcmp(a.match, r.match, 16) && memcmp(a.id, b.id, 32));
  CHECK(a.result.ports[0].placement == 1 && b.result.ports[0].placement == 2);

  match(&early), r = good(&h, "guest-left-early", OMC_UNFINISHED);
  CHECK(r.last[0] == 180 && r.last[1] == 180 && !r.result.n_ports);
  match(&desync), r = good(&h, "desync", OMC_VOID), good(&g, "desync-guest", OMC_VOID);
  CHECK(r.last[0] == 180 && r.last[1] == 180);

  match(&plain);
  CHECK(!h.len && !g.len);
  match(&forged);
  CHECK(!h.len && !g.len);
  match(&mirror);
  CHECK(!h.len && !g.len);
  match(&late);
  CHECK(h.len && !omc_receipt_read(&r, h.receipt, h.len) && r.kind == OMC_COMPLETE && !r.in_time);

  f = fopen(argv[argc - 1], write ? "wb" : "rb");
  if (!f) return printf("can't open %s\n", argv[argc - 1]), 1;
  if (write) return fwrite(text, 1, text_len, f) != text_len || fclose(f) || failed;
  len = fread(old, 1, (1 << 20) - 1, f), fclose(f);
  CHECK(len == text_len && !memcmp(old, text, len));
  puts(failed ? "failed" : "all passed");
  free(old), free(text);
  return !!failed;
}
