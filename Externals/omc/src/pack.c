/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "bytes.h"

size_t omc_pack_bound(size_t width, size_t n) { return width * n + width * n / 128 + 2; }

/* The XOR-delta stream, read by flat index. */
static uint8_t delta(const uint8_t* rows, size_t stride, size_t width, size_t i) {
  size_t r = i / width, c = i % width;
  return rows[r * stride + c] ^ (r ? rows[(r - 1) * stride + c] : 0);
}

/* Token t: t >= 0x80 = (t - 0x80 + 1) zero bytes; t < 0x80 = t + 1 literal bytes follow.
 * A zero run is two or more zeros; a lone zero stays literal. Runs are as long as they can be. */
size_t omc_pack(const uint8_t* rows, size_t stride, size_t width, size_t n, uint8_t* out,
                size_t cap) {
  size_t total = width * n, i = 0, o = 0;
  while (i < total) {
    size_t run = 0;
    while (run < 128 && i + run < total && !delta(rows, stride, width, i + run)) run++;
    if (run >= 2) {
      if (o >= cap) return 0;
      out[o++] = (uint8_t)(0x80 + run - 1);
      i += run;
    } else {
      size_t head = o++, lit = 0;
      if (head >= cap) return 0;
      while (lit < 128 && i < total) {
        uint8_t b = delta(rows, stride, width, i);
        if (!b && i + 1 < total && !delta(rows, stride, width, i + 1)) break;
        if (o >= cap) return 0;
        out[o++] = b;
        i++, lit++;
      }
      out[head] = (uint8_t)(lit - 1);
    }
  }
  return o;
}

int omc_unpack(const uint8_t* in, size_t len, uint8_t* rows, size_t stride, size_t width,
               size_t n) {
  size_t total = width * n, i = 0, p = 0, r, c;
  while (p < len) {
    uint8_t t = in[p++];
    size_t k = (size_t)(t & 0x7f) + 1;
    if (k > total - i) return 1;
    if (!(t & 0x80) && k > len - p) return 1;
    for (; k; k--, i++) rows[i / width * stride + i % width] = t & 0x80 ? 0 : in[p++];
  }
  if (i != total) return 1;
  for (r = 1; r < n; r++)
    for (c = 0; c < width; c++) rows[r * stride + c] ^= rows[(r - 1) * stride + c];
  return 0;
}
