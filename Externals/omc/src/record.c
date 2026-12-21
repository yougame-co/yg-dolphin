/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#endif
#include "omc/record.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bytes.h"
#include "evidence.h"
#include "omc/hash.h"

/* A packed byte can stand for at most 128 bytes, so a small file can never ask for more than
 * 128 times its size; this caps it for any file. */
#define MAX_TABLE ((uint64_t)1 << 30)

typedef struct {
  uint8_t* p;
  size_t len, cap;
} buf;

static int buf_room(buf* b, size_t more) {
  size_t cap = b->cap ? b->cap : 256;
  uint8_t* p;
  if (more > SIZE_MAX / 4 || b->len > SIZE_MAX / 4) return 1;
  if (b->len + more <= b->cap) return 0;
  while (cap < b->len + more) cap *= 2;
  p = (uint8_t*)realloc(b->p, cap);
  if (!p) return 1;
  b->p = p, b->cap = cap;
  return 0;
}

static int buf_add(buf* b, const void* p, size_t n) {
  if (buf_room(b, n)) return 1;
  if (n) memcpy(b->p + b->len, p, n);
  b->len += n;
  return 0;
}

/* Fixed-width rows, one per frame. */
typedef struct {
  uint32_t first, n;
  size_t width;
  buf b;
} table;

static int table_add(table* t, uint32_t frame, const void* row) {
  if (!t->width || frame < t->first || frame - t->first > t->n) return 1;
  t->n = frame - t->first;
  t->b.len = t->n * t->width;
  if (buf_add(&t->b, row, t->width)) return 1;
  t->n++;
  return 0;
}

static const uint8_t* table_at(const table* t, uint32_t frame) {
  if (frame < t->first || frame - t->first >= t->n) return NULL;
  return t->b.p + (frame - t->first) * t->width;
}

typedef struct {
  char name[256];
  uint16_t bytes;
} column;

typedef struct {
  uint32_t frame;
  uint64_t l1;
} checkpoint;

struct omc_record {
  buf head; /* "key=value" strings, each key once; the file has a newline where this has a NUL */
  buf setup;
  int has_setup, has_start, has_result;
  uint64_t start_l1;
  table in, prof;
  uint8_t ports[OMC_MAX_PORTS];
  int n_ports;
  uint16_t port_bytes;
  column* cols;
  int n_cols;
  checkpoint* hash;
  uint32_t n_hash, cap_hash;
  omc_result result;
};

void omc_free(void* p) { free(p); }

omc_record* omc_record_new(void) { return (omc_record*)calloc(1, sizeof(omc_record)); }

void omc_record_free(omc_record* r) {
  if (!r) return;
  free(r->head.p), free(r->setup.p), free(r->in.b.p), free(r->prof.b.p);
  free(r->cols), free(r->hash), free(r);
}

/* The public record remains mutable after RESULT. The writer packs a private
 * snapshot so adding proof or starting a rematch cannot race serialization. */
static void* duplicate(const void* p, size_t len) {
  void* copy = len ? malloc(len) : NULL;
  if (copy) memcpy(copy, p, len);
  return copy;
}

omc_record* omc_record_snapshot(const omc_record* r) {
  omc_record* c = omc_record_new();
  if (!c) return NULL;
  *c = *r;
  c->head.p = duplicate(r->head.p, r->head.len);
  c->setup.p = duplicate(r->setup.p, r->setup.len);
  c->in.b.p = duplicate(r->in.b.p, r->in.b.len);
  c->prof.b.p = duplicate(r->prof.b.p, r->prof.b.len);
  c->cols = duplicate(r->cols, r->n_cols * sizeof *r->cols);
  c->hash = duplicate(r->hash, r->n_hash * sizeof *r->hash);
  c->head.cap = c->head.len, c->setup.cap = c->setup.len;
  c->in.b.cap = c->in.b.len, c->prof.b.cap = c->prof.b.len;
  c->cap_hash = c->n_hash;
  if ((r->head.len && !c->head.p) || (r->setup.len && !c->setup.p) ||
      (r->in.b.len && !c->in.b.p) || (r->prof.b.len && !c->prof.b.p) ||
      (r->n_cols && !c->cols) || (r->n_hash && !c->hash)) {
    omc_record_free(c);
    return NULL;
  }
  return c;
}

/* ---- HEAD ---- */

static char* find(const omc_record* r, const char* key) {
  char *p = (char*)r->head.p, *end = p + r->head.len;
  size_t k = strlen(key);
  for (; p < end; p += strlen(p) + 1)
    if (!strncmp(p, key, k) && p[k] == '=') return p;
  return NULL;
}

int omc_record_set(omc_record* r, const char* key, const char* value) {
  char* at;
  if (!*key || strpbrk(key, "=\n") || strchr(value, '\n')) return 1;
  if (buf_room(&r->head, strlen(key) + strlen(value) + 2)) return 1;
  if ((at = find(r, key))) {
    size_t n = strlen(at) + 1, from = (size_t)(at - (char*)r->head.p) + n;
    memmove(at, at + n, r->head.len - from);
    r->head.len -= n;
  }
  buf_add(&r->head, key, strlen(key));
  buf_add(&r->head, "=", 1);
  return buf_add(&r->head, value, strlen(value) + 1);
}

const char* omc_record_get(const omc_record* r, const char* key) {
  const char* at = find(r, key);
  return at ? at + strlen(key) + 1 : NULL;
}

/* ---- SETP, start ---- */

int omc_record_set_setup(omc_record* r, const void* s, size_t len) {
  r->setup.len = 0;
  r->has_setup = !buf_add(&r->setup, s, len);
  return !r->has_setup;
}

const uint8_t* omc_record_setup(const omc_record* r, size_t* len) {
  if (len) *len = r->has_setup ? r->setup.len : 0;
  return r->has_setup ? r->setup.p : NULL;
}

void omc_record_set_start_l1(omc_record* r, uint64_t l1) { r->start_l1 = l1, r->has_start = 1; }

int omc_record_start_l1(const omc_record* r, uint64_t* l1) {
  if (l1) *l1 = r->start_l1;
  return !r->has_start;
}

/* ---- INPT ---- */

int omc_record_input_format(omc_record* r, uint32_t first, const uint8_t* ports, int n,
                            uint16_t bytes) {
  int i;
  if (n < 1 || n > OMC_MAX_PORTS || !bytes) return 1;
  for (i = 1; i < n; i++)
    if (ports[i] <= ports[i - 1]) return 1;
  memcpy(r->ports, ports, (size_t)n);
  r->n_ports = n, r->port_bytes = bytes;
  r->in.first = first, r->in.n = 0, r->in.b.len = 0, r->in.width = (size_t)n * bytes;
  return 0;
}

int omc_record_add_input(omc_record* r, uint32_t frame, const void* all) {
  return table_add(&r->in, frame, all);
}

const uint8_t* omc_record_input(const omc_record* r, uint32_t frame) {
  return table_at(&r->in, frame);
}

int omc_record_inputs(const omc_record* r, uint32_t* first, uint32_t* n, uint8_t* ports, int* n_ports,
                      uint16_t* bytes) {
  if (first) *first = r->in.first;
  if (n) *n = r->in.n;
  if (ports) memcpy(ports, r->ports, (size_t)r->n_ports);
  if (n_ports) *n_ports = r->n_ports;
  if (bytes) *bytes = r->port_bytes;
  return !r->in.width;
}

uint64_t omc_record_input_hash(const omc_record* r, uint32_t last) {
  size_t n = last < r->in.first ? 0 : (size_t)(last - r->in.first) + 1;
  if (n > r->in.n) n = r->in.n;
  return omc_xxh3(n ? (const void*)r->in.b.p : "", n * r->in.width);
}

/* ---- HASH ---- */

int omc_record_add_hash(omc_record* r, uint32_t frame, uint64_t l1) {
  while (r->n_hash && r->hash[r->n_hash - 1].frame >= frame) r->n_hash--;
  if (r->n_hash == r->cap_hash) {
    uint32_t cap = r->cap_hash ? r->cap_hash * 2 : 256;
    checkpoint* p = (checkpoint*)realloc(r->hash, cap * sizeof *p);
    if (!p) return 1;
    r->hash = p, r->cap_hash = cap;
  }
  r->hash[r->n_hash].frame = frame;
  r->hash[r->n_hash++].l1 = l1;
  return 0;
}

uint32_t omc_record_hash_count(const omc_record* r) { return r->n_hash; }

int omc_record_hash_at(const omc_record* r, uint32_t i, uint32_t* frame, uint64_t* l1) {
  if (i >= r->n_hash) return 1;
  if (frame) *frame = r->hash[i].frame;
  if (l1) *l1 = r->hash[i].l1;
  return 0;
}

/* ---- PROF ---- */

int omc_record_proof_format(omc_record* r, uint32_t first, const omc_proof_column* c, int n) {
  column* cols;
  size_t width = 0;
  int i;
  if (n < 1 || n > 65535) return 1;
  cols = (column*)calloc((size_t)n, sizeof *cols);
  if (!cols) return 1;
  for (i = 0; i < n; i++) {
    size_t l = strlen(c[i].name);
    if (!l || l > 255 || !c[i].bytes) {
      free(cols);
      return 1;
    }
    memcpy(cols[i].name, c[i].name, l);
    cols[i].bytes = c[i].bytes;
    width += c[i].bytes;
  }
  free(r->cols);
  r->cols = cols, r->n_cols = n;
  r->prof.first = first, r->prof.n = 0, r->prof.b.len = 0, r->prof.width = width;
  return 0;
}

int omc_record_add_proof(omc_record* r, uint32_t frame, const void* row) {
  return table_add(&r->prof, frame, row);
}

const uint8_t* omc_record_proof(const omc_record* r, uint32_t frame) {
  return table_at(&r->prof, frame);
}

int omc_record_proof_info(const omc_record* r, uint32_t* first, uint32_t* n, int* cols,
                          uint32_t* row_bytes) {
  if (first) *first = r->prof.first;
  if (n) *n = r->prof.n;
  if (cols) *cols = r->n_cols;
  if (row_bytes) *row_bytes = (uint32_t)r->prof.width;
  return !r->n_cols;
}

int omc_record_proof_column(const omc_record* r, int i, omc_proof_column* out, uint32_t* offset) {
  uint32_t at = 0;
  int k;
  if (i < 0 || i >= r->n_cols) return 1;
  for (k = 0; k < i; k++) at += r->cols[k].bytes;
  out->name = r->cols[i].name, out->bytes = r->cols[i].bytes;
  if (offset) *offset = at;
  return 0;
}

/* ---- RSLT ---- */

int omc_record_set_result(omc_record* r, const omc_result* x) {
  if (x->n_ports > OMC_MAX_PORTS) return 1;
  r->result = *x, r->has_result = 1;
  return 0;
}

int omc_record_result(const omc_record* r, omc_result* out) {
  if (r->has_result) *out = r->result;
  return !r->has_result;
}

/* ---- file ---- */

static size_t chunk_open(buf* b, const char* tag, int* bad) {
  *bad |= buf_add(b, tag, 4) || buf_add(b, "\0\0\0\0", 4);
  return b->len;
}

static void chunk_close(buf* b, size_t at, int* bad) {
  if (!*bad && b->len - at <= 0xffffffffu) put32(b->p + at - 4, (uint32_t)(b->len - at));
  else *bad = 1;
}

static int add_packed(buf* b, const uint8_t* rows, size_t stride, size_t width, size_t n) {
  size_t cap = omc_pack_bound(width, n), got;
  uint8_t len[4] = {0};
  if (buf_add(b, len, 4) || buf_room(b, cap)) return 1;
  got = n ? omc_pack(rows, stride, width, n, b->p + b->len, cap) : 0;
  if (n && !got) return 1;
  put32(b->p + b->len - 4, (uint32_t)got);
  b->len += got;
  return 0;
}

int omc_record_save(const omc_record* r, uint8_t** out, size_t* out_len) {
  buf b = {0};
  uint8_t t[32];
  size_t at;
  int bad = buf_add(&b, "OMR0", 4), i;
  size_t n;
  uint32_t k;

  at = chunk_open(&b, "HEAD", &bad);
  bad |= buf_add(&b, r->head.p, r->head.len);
  for (n = 1; !bad && n <= r->head.len; n++)
    if (!b.p[b.len - n]) b.p[b.len - n] = '\n';
  chunk_close(&b, at, &bad);

  if (r->has_setup) {
    at = chunk_open(&b, "SETP", &bad);
    bad |= buf_add(&b, r->setup.p, r->setup.len);
    chunk_close(&b, at, &bad);
  }
  if (r->has_start) {
    at = chunk_open(&b, "STRT", &bad);
    put64(t, r->start_l1);
    bad |= buf_add(&b, t, 8);
    chunk_close(&b, at, &bad);
  }
  if (r->in.width) {
    at = chunk_open(&b, "INPT", &bad);
    put32(t, r->in.first), put32(t + 4, r->in.n), put16(t + 8, r->port_bytes);
    t[10] = (uint8_t)r->n_ports;
    bad |= buf_add(&b, t, 11) || buf_add(&b, r->ports, (size_t)r->n_ports);
    for (i = 0; i < r->n_ports && !bad; i++)
      bad |= add_packed(&b, r->in.n ? r->in.b.p + (size_t)i * r->port_bytes : NULL, r->in.width,
                        r->port_bytes, r->in.n);
    chunk_close(&b, at, &bad);
  }
  if (r->n_hash) {
    at = chunk_open(&b, "HASH", &bad);
    for (k = 0; k < r->n_hash; k++) {
      put32(t, r->hash[k].frame), put64(t + 4, r->hash[k].l1);
      bad |= buf_add(&b, t, 12);
    }
    chunk_close(&b, at, &bad);
  }
  if (r->n_cols) {
    at = chunk_open(&b, "PROF", &bad);
    put32(t, r->prof.first), put32(t + 4, r->prof.n), put16(t + 8, (uint32_t)r->n_cols);
    bad |= buf_add(&b, t, 10);
    for (i = 0; i < r->n_cols; i++) {
      put16(t, r->cols[i].bytes), t[2] = (uint8_t)strlen(r->cols[i].name);
      bad |= buf_add(&b, t, 3) || buf_add(&b, r->cols[i].name, t[2]);
    }
    if (!bad) bad |= add_packed(&b, r->prof.b.p, r->prof.width, r->prof.width, r->prof.n);
    chunk_close(&b, at, &bad);
  }
  if (r->has_result) {
    const omc_result* x = &r->result;
    at = chunk_open(&b, "RSLT", &bad);
    put32(t, x->final_frame), put64(t + 4, x->final_l1), put64(t + 12, x->input_hash);
    t[20] = x->n_ports;
    bad |= buf_add(&b, t, 21);
    for (i = 0; i < x->n_ports; i++) {
      t[0] = x->ports[i].port, t[1] = x->ports[i].placement, t[2] = x->ports[i].stocks;
      put32(t + 3, x->ports[i].damage_bits);
      bad |= buf_add(&b, t, 7);
    }
    chunk_close(&b, at, &bad);
  }
  if (!bad) {
    uint64_t sum = omc_xxh3(b.p, b.len);
    at = chunk_open(&b, "ENDS", &bad);
    put64(t, sum);
    bad |= buf_add(&b, t, 8);
    chunk_close(&b, at, &bad);
  }
  if (bad) {
    free(b.p);
    return 1;
  }
  *out = b.p, *out_len = b.len;
  return 0;
}

static int load_packed(const uint8_t** pp, const uint8_t* end, uint8_t* rows, size_t stride,
                       size_t width, size_t n) {
  const uint8_t* p = *pp;
  uint32_t len;
  if (end - p < 4) return 1;
  len = get32(p), p += 4;
  if ((size_t)(end - p) < len) return 1;
  *pp = p + len;
  return omc_unpack(p, len, rows, stride, width, n);
}

static int table_alloc(table* t, uint32_t n, size_t file_bytes) {
  uint64_t size = (uint64_t)n * t->width;
  if (size > MAX_TABLE || size > (uint64_t)file_bytes * 128) return 1;
  t->b.len = 0;
  if (buf_room(&t->b, (size_t)size + 1)) return 1; /* + 1: never a null table */
  t->b.len = (size_t)size, t->n = n;
  return 0;
}

static int load_inputs(omc_record* r, const uint8_t* p, const uint8_t* end) {
  const uint8_t* ports = p + 11;
  size_t size = (size_t)(end - p);
  int n, i;
  if (size < 11) return 1;
  n = p[10];
  if (size < 11 + (size_t)n || omc_record_input_format(r, get32(p), ports, n, get16(p + 8))) return 1;
  if (table_alloc(&r->in, get32(p + 4), size)) return 1;
  p = ports + n;
  for (i = 0; i < n; i++)
    if (load_packed(&p, end, r->in.b.p + (size_t)i * r->port_bytes, r->in.width, r->port_bytes,
                    r->in.n))
      return 1;
  return p != end;
}

static int load_proof(omc_record* r, const uint8_t* p, const uint8_t* end) {
  size_t size = (size_t)(end - p), width = 0;
  uint32_t first, n;
  int cols, i;
  if (size < 10) return 1;
  first = get32(p), n = get32(p + 4), cols = get16(p + 8), p += 10;
  if (!cols || (size_t)cols * 4 > size) return 1;
  free(r->cols);
  r->n_cols = 0;
  r->cols = (column*)calloc((size_t)cols, sizeof *r->cols);
  if (!r->cols) return 1;
  for (i = 0; i < cols; i++) {
    if (end - p < 3 || end - p < 3 + p[2] || !p[2] || !get16(p)) return 1;
    r->cols[i].bytes = get16(p);
    memcpy(r->cols[i].name, p + 3, p[2]);
    width += r->cols[i].bytes;
    p += 3 + p[2];
  }
  r->n_cols = cols;
  r->prof.first = first, r->prof.width = width;
  if (table_alloc(&r->prof, n, size)) return 1;
  return load_packed(&p, end, r->prof.b.p, width, width, n) || p != end;
}

static int load_result(omc_record* r, const uint8_t* p, size_t len) {
  omc_result* x = &r->result;
  int i;
  if (len < 21 || p[20] > OMC_MAX_PORTS || len != 21 + 7 * (size_t)p[20]) return 1;
  x->final_frame = get32(p), x->final_l1 = get64(p + 4), x->input_hash = get64(p + 12);
  x->n_ports = p[20];
  for (i = 0, p += 21; i < x->n_ports; i++, p += 7) {
    x->ports[i].port = p[0], x->ports[i].placement = p[1], x->ports[i].stocks = p[2];
    x->ports[i].damage_bits = get32(p + 3);
  }
  r->has_result = 1;
  return 0;
}

static int load_head(omc_record* r, const uint8_t* p, size_t len) {
  r->head.len = 0;
  if (len && (p[len - 1] != '\n' || memchr(p, 0, len))) return 1;
  if (buf_add(&r->head, p, len)) return 1;
  while (len--)
    if (r->head.p[len] == '\n') r->head.p[len] = 0;
  return 0;
}

omc_record* omc_record_load(const void* data, size_t len) {
  const uint8_t *p = (const uint8_t*)data, *start = p, *end = p + len;
  omc_record* r;
  int bad = 0, ended = 0;
  if (len < 4 || memcmp(p, "OMR0", 4) || !(r = omc_record_new())) return NULL;
  p += 4;
  while (!bad && !ended) {
    const uint8_t* body = p + 8;
    uint32_t n, k;
    if (end - p < 8 || (size_t)(end - body) < (n = get32(p + 4))) {
      bad = 1;
      break;
    }
    if (!memcmp(p, "HEAD", 4)) {
      bad = load_head(r, body, n);
    } else if (!memcmp(p, "SETP", 4)) {
      bad = omc_record_set_setup(r, body, n);
    } else if (!memcmp(p, "STRT", 4)) {
      bad = n != 8;
      if (!bad) omc_record_set_start_l1(r, get64(body));
    } else if (!memcmp(p, "INPT", 4)) {
      bad = load_inputs(r, body, body + n);
    } else if (!memcmp(p, "HASH", 4)) {
      bad = n % 12 != 0;
      for (k = 0; k < n / 12 && !bad; k++) {
        uint32_t f = get32(body + k * 12);
        bad = (r->n_hash && f <= r->hash[r->n_hash - 1].frame) ||
              omc_record_add_hash(r, f, get64(body + k * 12 + 4));
      }
    } else if (!memcmp(p, "PROF", 4)) {
      bad = load_proof(r, body, body + n);
    } else if (!memcmp(p, "RSLT", 4)) {
      bad = load_result(r, body, n);
    } else if (!memcmp(p, "ENDS", 4)) {
      bad = n != 8 || get64(body) != omc_xxh3(start, (size_t)(p - start));
      ended = 1;
    } /* any other chunk: skipped */
    p = body + n;
  }
  if (bad) {
    omc_record_free(r);
    return NULL;
  }
  return r;
}

int omc_record_save_file(const omc_record* r, const char* path) {
  uint8_t* p;
  size_t n;
  int bad;
  if (omc_record_save(r, &p, &n)) return 1;
  bad = omc_save_exclusive(path, p, n);
  free(p);
  return bad;
}

omc_record* omc_record_load_file(const char* path) {
  FILE* f = fopen(path, "rb");
  buf b = {0};
  omc_record* r = NULL;
  size_t n = 0;
  if (!f) return NULL;
  while (!buf_room(&b, 65536) && (n = fread(b.p + b.len, 1, 65536, f)) > 0) b.len += n;
  if (!ferror(f) && b.len) r = omc_record_load(b.p, b.len);
  fclose(f);
  free(b.p);
  return r;
}

/* ---- compare ---- */

int omc_record_compare(const omc_record* a, const omc_record* b, omc_compare* out) {
  omc_compare c;
  uint32_t i = 0, j = 0, f;
  int k;
  memset(&c, 0, sizeof c);
  c.start_l1 = a->has_start && b->has_start ? a->start_l1 != b->start_l1 : -1;
  while (i < a->n_hash && j < b->n_hash) {
    if (a->hash[i].frame < b->hash[j].frame) {
      i++;
    } else if (a->hash[i].frame > b->hash[j].frame) {
      j++;
    } else {
      c.compared_hashes++;
      if (a->hash[i].l1 != b->hash[j].l1 && !c.hash_mismatch)
        c.hash_mismatch = 1, c.first_bad_hash = a->hash[i].frame;
      i++, j++;
    }
  }
  /* Columns match by name and size, so one build may write more of them than the other. */
  for (k = 0; k < a->n_cols && b->n_cols; k++) {
    omc_proof_column ca, cb;
    uint32_t oa, ob = 0;
    int m;
    omc_record_proof_column(a, k, &ca, &oa);
    for (m = 0; m < b->n_cols; m++) {
      omc_record_proof_column(b, m, &cb, &ob);
      if (ca.bytes == cb.bytes && !strcmp(ca.name, cb.name)) break;
    }
    if (m == b->n_cols) continue;
    for (i = 0, j = 0; i < a->prof.n; i++) {
      const uint8_t *ra, *rb;
      f = a->prof.first + i;
      if (c.proof_mismatch && f >= c.first_bad_proof) break;
      ra = table_at(&a->prof, f), rb = table_at(&b->prof, f);
      if (!rb) continue;
      j++;
      if (memcmp(ra + oa, rb + ob, ca.bytes)) {
        c.proof_mismatch = 1, c.first_bad_proof = f;
        memcpy(c.first_bad_column, ca.name, strlen(ca.name) + 1);
        break;
      }
    }
    if (j > c.compared_proof_frames) c.compared_proof_frames = j;
  }
  if (out) *out = c;
  return c.hash_mismatch || c.proof_mismatch || c.start_l1 == 1 ||
         !(c.compared_hashes || c.compared_proof_frames || c.start_l1 == 0);
}
