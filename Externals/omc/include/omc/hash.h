/* Hashes and small helpers. SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_HASH_H
#define OMC_HASH_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* XXH3-64, seed 0. */
uint64_t omc_xxh3(const void* data, size_t len);

typedef struct {
  uint32_t h[8];
  uint64_t total;
  uint8_t buf[64];
  size_t fill;
} omc_sha256_ctx;
void omc_sha256_init(omc_sha256_ctx*);
void omc_sha256_update(omc_sha256_ctx*, const void* data, size_t len);
void omc_sha256_final(omc_sha256_ctx*, uint8_t out[32]);
void omc_sha256(const void* data, size_t len, uint8_t out[32]);
void omc_hmac_sha256(const void* key, size_t key_len, const void* data, size_t len, uint8_t out[32]);

/* From the system, good enough for keys. 0 = ok. */
int omc_random(void* out, size_t len);

/* The C++ standard's std::seed_seq{words...}.generate(), the same on every compiler.
 * n_out <= 64. */
void omc_seed_seq(const uint32_t* words, size_t n_words, uint32_t* out, size_t n_out);

#ifdef __cplusplus
}
#endif
#endif
