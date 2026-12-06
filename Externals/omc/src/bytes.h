/* Big-endian helpers and the shared run codec. SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_BYTES_H
#define OMC_BYTES_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline void put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }
static inline void put32(uint8_t* p, uint32_t v) { put16(p, v >> 16), put16(p + 2, v & 0xffff); }
static inline void put64(uint8_t* p, uint64_t v) {
  put32(p, (uint32_t)(v >> 32)), put32(p + 4, (uint32_t)v);
}
static inline uint16_t get16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline uint32_t get32(const uint8_t* p) { return (uint32_t)get16(p) << 16 | get16(p + 2); }
static inline uint64_t get64(const uint8_t* p) { return (uint64_t)get32(p) << 32 | get32(p + 4); }

/* Rows of `width` bytes, each XORed with the row before it (the first with zeros), then
 * run-length packed. `stride` is the distance between rows in memory. Returns the packed size,
 * or 0 when it does not fit in cap. */
size_t omc_pack(const uint8_t* rows, size_t stride, size_t width, size_t n, uint8_t* out, size_t cap);
size_t omc_pack_bound(size_t width, size_t n);
/* Exact inverse. 0 = ok; refuses anything that is not exactly n rows. */
int omc_unpack(const uint8_t* in, size_t len, uint8_t* rows, size_t stride, size_t width, size_t n);
#endif
