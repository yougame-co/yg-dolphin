/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "crypto.h"

/* Included, not compiled on its own: the check below needs its point arithmetic. */
#include "../third_party/monocypher/monocypher.c"

int omc_ed25519_check(const uint8_t sig[64], const uint8_t key[32], const uint8_t *msg, size_t n) {
  const u8 *s = sig + 32;
  u32 s32[8];
  ge a, sum, tmp;
  load32_le_buf(s32, s, 8);
  if (is_above_l(s32) || ge_frombytes_neg_vartime(&a, key)) return -1; /* a = -key */

  u8 h64[64], h[32];
  crypto_sha512_ctx c;
  crypto_sha512_init(&c);
  crypto_sha512_update(&c, sig, 32);
  crypto_sha512_update(&c, key, 32);
  crypto_sha512_update(&c, msg, n);
  crypto_sha512_final(&c, h64);
  crypto_eddsa_reduce(h, h64);

  /* R = [s]B - [h]key */
  ge_cached add;
  ge_cache(&add, &a);
  ge_zero(&sum);
  for (int i = 252; i >= 0; i--) {
    ge_double(&sum, &sum, &tmp);
    if (scalar_bit(h, i)) ge_add(&sum, &sum, &add);
  }
  ge_scalarmult_base(&tmp, s);
  ge_cache(&add, &tmp);
  ge_add(&sum, &sum, &add);

  u8 r[32];
  ge_tobytes(r, &sum);
  return crypto_verify32(r, sig);
}
