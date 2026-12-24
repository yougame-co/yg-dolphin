/* Signed live listings and confirmed input batches. SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "live_internal.h"
#include "bytes.h"
#include "crypto.h"
#include "omc/hash.h"
#include <stdio.h>
#include <stdlib.h>

#define MAX_BATCH 65536u
#define PREAMBLE 64u
#define OVERHEAD 128u
#define JSON_SIZE 4096

/* The single Watch segment is capped at 8 MiB. Keep the exact signed bytes
 * on the transport thread, never ask the game to recapture or re-sign a gap. */
#define HISTORY_LIMIT (8u * 1024u * 1024u)
typedef struct live_packet {
  struct live_packet* next;
  size_t n;
  uint8_t bytes[];
} live_packet;

struct omc_live_batch {
  size_t n;
  uint8_t bytes[];
};

void omc_live_hex(char* s, const uint8_t* p, size_t n) {
  static const char digits[] = "0123456789abcdef";
  while (n--) {
    *s++ = digits[*p >> 4];
    *s++ = digits[*p++ & 15];
  }
  *s = 0;
}

static int label(const char* s, int profile) {
  size_t n;
  if (!memchr(s, 0, 64)) return 0;
  n = strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_+.-");
  if (profile && n && s[n] == '@' && s[n+1]) n += 1 + strspn(s+n+1, "0123456789");
  return n && !s[n];
}

int omc_live_manifest_valid(const omc_live_manifest* m) {
  static const uint8_t zero[32] = {0};
  const omc_live_policy* p = &m->policy;
  unsigned i;
  if (p->minor < 1 || p->minor > 4 || p->audience > OMC_LIVE_INVITE || p->publisher > 1 ||
      p->n_viewers > 32 || (p->audience == OMC_LIVE_INVITE) != (p->n_viewers != 0) ||
      !memcmp(p->declarations[0], zero, 32) || !memcmp(p->declarations[1], zero, 32) ||
      !memcmp(m->peers[0], m->peers[1], 32) || !label(m->game, 1) || !label(m->mode, 0)) return 0;
  for (i = 0; i < p->n_viewers; ++i)
    if (!memcmp(p->viewers[i], zero, 32)) return 0;
  return 1;
}

static int projection(const omc_live_manifest* m, char json[JSON_SIZE], uint8_t msg[40]) {
  static const char* audience[] = {"private", "public", "invite"};
  static const uint8_t zero[32] = {0};
  const omc_live_policy* p = &m->policy;
  char peers[2][65], decl[2][65], cup[65] = "", match[33], setup[65], viewers[32*67+1], *at = viewers;
  unsigned i;
  int n;
  if (!omc_live_manifest_valid(m)) return 1;
  for (i = 0; i < 2; ++i) {
    omc_live_hex(peers[i], m->peers[i], 32);
    omc_live_hex(decl[i], p->declarations[i], 32);
  }
  if (memcmp(p->cup, zero, 32)) omc_live_hex(cup, p->cup, 32);
  omc_live_hex(match, m->match, 16);
  omc_live_hex(setup, m->setup, 32);
  for (i = 0; i < p->n_viewers; ++i) {
    if (i) *at++ = ',';
    *at++ = '"';
    omc_live_hex(at, p->viewers[i], 32);
    at += 64;
    *at++ = '"';
  }
  *at = 0;
  n = snprintf(json, JSON_SIZE,
               "{\"agreement\":0,\"audience\":\"%s\",\"cup\":\"%s\",\"declarations\":[\"%s\",\"%s\"],"
               "\"game\":\"%s\",\"match\":\"%s\",\"minor\":%u,\"mode\":\"%s\",\"peers\":[\"%s\",\"%s\"],"
               "\"publisher\":\"%s\",\"setup\":\"%s\",\"v\":1,\"viewers\":[%s]}",
               audience[p->audience], cup, decl[0], decl[1], m->game, match, (unsigned)p->minor,
               m->mode, peers[0], peers[1], peers[p->publisher], setup, viewers);
  if (n < 1 || n >= JSON_SIZE) return 1;
  omc_sha256(json, (size_t)n, msg);
  return 0;
}

const omc_live_manifest* omc_live_info(const omc_live* l) { return l ? &l->manifest : NULL; }
void omc_live_free(omc_live* l) {
  if (!l) return;
  while (l->head) {
    live_packet* old = l->head;
    l->head = old->next;
    free(old);
  }
  crypto_wipe(&l->key, sizeof l->key);
  free(l);
}

int omc_live_publish(const omc_live* l, uint64_t expires, omc_live_post post, void* ctx) {
  char json[JSON_SIZE], signature[129], body[16384];
  uint8_t msg[40], sig[64];
  int n;
  if (!l || !post || projection(&l->manifest, json, msg)) return 0;
  put64(msg+32, expires);
  if (omc_sign(&l->key, "omc live1", msg, sizeof msg, sig)) return 0;
  omc_live_hex(signature, sig, 64);
  n = snprintf(body, sizeof body, "{\"manifest\":%s,\"proof\":\"%s\",\"signer\":%u,"
               "\"expires\":%llu,\"signature\":\"%s\"}", json, l->proof, l->me,
               (unsigned long long)expires, signature);
  return n > 0 && (size_t)n < sizeof body ? post(ctx, "", (const uint8_t*)body, (size_t)n) : 0;
}

int omc_live_check(const omc_live_manifest* m, const uint64_t expires[2], const uint8_t sig[2][64], uint64_t now) {
  char json[JSON_SIZE];
  uint8_t msg[40];
  int i;
  if (!m || !expires || !sig || projection(m, json, msg)) return 1;
  for (i = 0; i < 2; ++i) {
    if (expires[i] <= now || expires[i] - now > 90) return 1;
    put64(msg+32, expires[i]);
    if (omc_verify(m->peers[i], "omc live1", msg, sizeof msg, sig[i])) return 1;
  }
  return 0;
}

int omc_live_watch_sign(const omc_key* key, const uint8_t match[16], uint64_t expires, uint8_t sig[64]) {
  uint8_t msg[24];
  if (!key || !match || !sig) return 1;
  memcpy(msg, match, 16);
  put64(msg+16, expires);
  return omc_sign(key, "omc watch1", msg, sizeof msg, sig);
}

/* The session appends only finalized rows to the record (never predictions). Copy
 * them while on the session thread. The worker never reads the session or record. */
omc_live_batch* omc_live_capture(omc_live* l, omc_session* s) {
  omc_live_batch* b;
  omc_record* r;
  uint32_t first, n, count = 0, i;
  int ports;
  uint16_t bytes;
  size_t size, width;
  const uint8_t* setup = NULL;
  uint64_t l1 = 0;
  if (!l || l->me != l->manifest.policy.publisher || !omc_live_same_match(s, l->manifest.match)) return NULL;
  r = omc_session_record(s);
  if (omc_record_inputs(r, &first, &n, NULL, &ports, &bytes) || ports <= 0 || !bytes) return NULL;
  width = (size_t)ports * bytes;
  if (!l->started) {
    setup = omc_record_setup(r, &size);
    if (!setup || !size || size > MAX_BATCH-OVERHEAD-8 || omc_record_start_l1(r, &l1)) return NULL;
    size += 8;
  } else {
    if (n <= l->captured) return NULL;
    count = n - l->captured;
    if (count > (MAX_BATCH-OVERHEAD)/width) count = (uint32_t)((MAX_BATCH-OVERHEAD)/width);
    if (!count) return NULL;
    size = width * count;
  }
  b = (omc_live_batch*)calloc(1, sizeof *b + OVERHEAD + size);
  if (!b) return NULL;
  b->n = OVERHEAD + size;
  memcpy(b->bytes, "OML1", 4);
  memcpy(b->bytes+4, l->manifest.match, 16);
  put32(b->bytes+24, first + l->captured);
  put32(b->bytes+28, count);
  if (!count) {
    put64(b->bytes+PREAMBLE, l1);
    memcpy(b->bytes+PREAMBLE+8, setup, size-8);
  } else {
    for (i = 0; i < count; ++i) {
      const uint8_t* row = omc_record_input(r, first + l->captured + i);
      if (!row) { free(b); return NULL; }
      memcpy(b->bytes+PREAMBLE+i*width, row, width);
    }
  }
  l->started = 1;
  l->captured += count;
  return b;
}

void omc_live_batch_free(omc_live_batch* b) { free(b); }

static int advance(omc_live_cursor* c, const omc_live_manifest* m, const uint8_t* b, size_t n, int verify) {
  uint8_t digest[32];
  uint32_t first, count;
  if (!c || !m || !b || n <= OVERHEAD || n > MAX_BATCH || m->policy.publisher > 1 ||
      memcmp(b, "OML1", 4) || memcmp(b+4, m->match, 16) || get32(b+20) != c->seq ||
      memcmp(b+32, c->digest, 32)) return 1;
  first = get32(b+24);
  count = get32(b+28);
  if (c->seq == 0) {
    if (count || n <= OVERHEAD+8) return 1;
    omc_sha256(b+PREAMBLE+8, n-OVERHEAD-8, digest);
    if (memcmp(digest, m->setup, 32)) return 1;
  } else if (!count || first != c->next || count > UINT32_MAX-first ||
             (n-OVERHEAD)%count || (c->width && (n-OVERHEAD)/count != c->width)) return 1;
  omc_sha256(b, n-64, digest);
  if (verify && omc_verify(m->peers[m->policy.publisher], "omc frame1", digest, 32, b+n-64)) return 1;
  memcpy(c->digest, digest, 32);
  c->next = first + count;
  c->seq++;
  if (count) c->width = (uint32_t)((n-OVERHEAD)/count);
  return 0;
}

int omc_live_verify(omc_live_cursor* c, const omc_live_manifest* m, const uint8_t* b, size_t n) {
  return advance(c, m, b, n, 1);
}

int omc_live_gap(uint32_t next_sequence) {
  /* One sequence per packet, each longer than OVERHEAD bytes. */
  return next_sequence < HISTORY_LIMIT / OVERHEAD ? -1 - (int)next_sequence : 409;
}

int omc_live_forward(omc_live* l, omc_live_batch* b, omc_live_post post, void* ctx) {
  omc_live_cursor next;
  live_packet* packet;
  int status;
  char suffix[42] = "/";
  if (!l || l->me != l->manifest.policy.publisher || !post || !b) return 0;
  next = l->sent;
  packet = l->replay;
  if (!packet) {
    put32(b->bytes+20, next.seq);
    memcpy(b->bytes+32, next.digest, 32);
    if (advance(&next, &l->manifest, b->bytes, b->n, 0) ||
        omc_sign(&l->key, "omc frame1", next.digest, 32, b->bytes+b->n-64)) return 0;
    if (b->n > HISTORY_LIMIT - l->history_bytes) return 413;
    packet = (live_packet*)malloc(sizeof *packet + b->n);
    if (!packet) return 0;
    packet->next = NULL;
    packet->n = b->n;
    memcpy(packet->bytes, b->bytes, b->n);
  }
  omc_live_hex(suffix+1, l->manifest.match, 16);
  memcpy(suffix+33, "/frames", 8);
  status = post(ctx, suffix, packet->bytes, packet->n);
  if (status == 200) {
    if (l->replay) {
      l->replay = packet->next;
      return 202; /* yield between packets for cancellation and lease renewal */
    }
    if (l->tail) l->tail->next = packet;
    else l->head = packet;
    l->tail = packet;
    l->history_bytes += packet->n;
    l->sent = next;
    return 200;
  }
  if (!l->replay) free(packet);
  if (status < 0) {
    uint32_t seq = (uint32_t)(-(status+1));
    live_packet* missed = l->head;
    if (seq >= l->sent.seq) return 409; /* never skip or invent input */
    while (missed && get32(missed->bytes+20) != seq) missed = missed->next;
    if (!missed || missed == l->replay) return 409;
    l->replay = missed;
    return 202;
  }
  return status;
}
