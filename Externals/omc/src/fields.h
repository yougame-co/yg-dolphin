/* Lists of fields: messages, vouchers, tickets. SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_FIELDS_H
#define OMC_FIELDS_H
#include <stdlib.h>

#include "bytes.h"

/* Key u8, length u32, value. Unknown keys are skipped. */
typedef struct {
  uint8_t* p;
  size_t n, cap;
  int bad;
} body;

static inline void field(body* b, int key, const void* v, size_t len) {
  if (b->bad || len > UINT32_MAX || len > SIZE_MAX - 64 || b->cap > (SIZE_MAX - len - 64) / 2) {
    b->bad = 1;
    return;
  }
  if (b->cap - b->n < len + 5) {
    size_t cap = b->cap * 2 + len + 64;
    uint8_t* p = (uint8_t*)realloc(b->p, cap);
    if (!p) {
      b->bad = 1;
      return;
    }
    b->p = p, b->cap = cap;
  }
  b->p[b->n] = (uint8_t)key, put32(b->p + b->n + 1, (uint32_t)len);
  if (len) memcpy(b->p + b->n + 5, v, len);
  b->n += len + 5;
}
static inline void field_u(body* b, int key, uint64_t v, int bytes) {
  uint8_t t[8];
  put64(t, v), field(b, key, t + 8 - bytes, (size_t)bytes);
}
/* The next field, or 0 at the end. A damaged body just ends. */
static inline int next_field(const uint8_t** p, size_t* n, const uint8_t** v, uint32_t* len) {
  int key;
  if (*n < 5) return 0;
  key = (*p)[0], *len = get32(*p + 1);
  if (*len > *n - 5 || !key) return 0;
  *v = *p + 5, *p += (size_t)5 + *len, *n -= (size_t)5 + *len;
  return key;
}
static inline uint64_t number(const uint8_t* v, uint32_t len) {
  uint64_t r = 0;
  while (len--) r = r << 8 | *v++;
  return r;
}
#endif
