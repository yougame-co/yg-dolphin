/* SPDX-License-Identifier: MIT OR Apache-2.0
 * Monocypher, as released (see third_party/README.md), under names of our own: a program that has its own
 * Monocypher links with libomc, and neither ends up using the other's copy. */
#ifndef OMC_CRYPTO_H
#define OMC_CRYPTO_H

#define crypto_aead_init_djb omc_crypto_aead_init_djb
#define crypto_aead_init_ietf omc_crypto_aead_init_ietf
#define crypto_aead_init_x omc_crypto_aead_init_x
#define crypto_aead_lock omc_crypto_aead_lock
#define crypto_aead_read omc_crypto_aead_read
#define crypto_aead_unlock omc_crypto_aead_unlock
#define crypto_aead_write omc_crypto_aead_write
#define crypto_argon2 omc_crypto_argon2
#define crypto_argon2_no_extras omc_crypto_argon2_no_extras
#define crypto_blake2b omc_crypto_blake2b
#define crypto_blake2b_final omc_crypto_blake2b_final
#define crypto_blake2b_init omc_crypto_blake2b_init
#define crypto_blake2b_keyed omc_crypto_blake2b_keyed
#define crypto_blake2b_keyed_init omc_crypto_blake2b_keyed_init
#define crypto_blake2b_update omc_crypto_blake2b_update
#define crypto_chacha20_djb omc_crypto_chacha20_djb
#define crypto_chacha20_h omc_crypto_chacha20_h
#define crypto_chacha20_ietf omc_crypto_chacha20_ietf
#define crypto_chacha20_x omc_crypto_chacha20_x
#define crypto_ed25519_check omc_crypto_ed25519_check
#define crypto_ed25519_key_pair omc_crypto_ed25519_key_pair
#define crypto_ed25519_ph_check omc_crypto_ed25519_ph_check
#define crypto_ed25519_ph_sign omc_crypto_ed25519_ph_sign
#define crypto_ed25519_sign omc_crypto_ed25519_sign
#define crypto_eddsa_check omc_crypto_eddsa_check
#define crypto_eddsa_check_equation omc_crypto_eddsa_check_equation
#define crypto_eddsa_key_pair omc_crypto_eddsa_key_pair
#define crypto_eddsa_mul_add omc_crypto_eddsa_mul_add
#define crypto_eddsa_reduce omc_crypto_eddsa_reduce
#define crypto_eddsa_scalarbase omc_crypto_eddsa_scalarbase
#define crypto_eddsa_sign omc_crypto_eddsa_sign
#define crypto_eddsa_to_x25519 omc_crypto_eddsa_to_x25519
#define crypto_eddsa_trim_scalar omc_crypto_eddsa_trim_scalar
#define crypto_elligator_key_pair omc_crypto_elligator_key_pair
#define crypto_elligator_map omc_crypto_elligator_map
#define crypto_elligator_rev omc_crypto_elligator_rev
#define crypto_poly1305 omc_crypto_poly1305
#define crypto_poly1305_final omc_crypto_poly1305_final
#define crypto_poly1305_init omc_crypto_poly1305_init
#define crypto_poly1305_update omc_crypto_poly1305_update
#define crypto_sha512 omc_crypto_sha512
#define crypto_sha512_final omc_crypto_sha512_final
#define crypto_sha512_hkdf omc_crypto_sha512_hkdf
#define crypto_sha512_hkdf_expand omc_crypto_sha512_hkdf_expand
#define crypto_sha512_hmac omc_crypto_sha512_hmac
#define crypto_sha512_hmac_final omc_crypto_sha512_hmac_final
#define crypto_sha512_hmac_init omc_crypto_sha512_hmac_init
#define crypto_sha512_hmac_update omc_crypto_sha512_hmac_update
#define crypto_sha512_init omc_crypto_sha512_init
#define crypto_sha512_update omc_crypto_sha512_update
#define crypto_verify16 omc_crypto_verify16
#define crypto_verify32 omc_crypto_verify32
#define crypto_verify64 omc_crypto_verify64
#define crypto_wipe omc_crypto_wipe
#define crypto_x25519 omc_crypto_x25519
#define crypto_x25519_dirty_fast omc_crypto_x25519_dirty_fast
#define crypto_x25519_dirty_small omc_crypto_x25519_dirty_small
#define crypto_x25519_inverse omc_crypto_x25519_inverse
#define crypto_x25519_public_key omc_crypto_x25519_public_key
#define crypto_x25519_to_eddsa omc_crypto_x25519_to_eddsa

#include "../third_party/monocypher/monocypher-ed25519.h"

/* Ed25519 as OpenSSL, libsodium and Go check it: R byte for byte. crypto_ed25519_check accepts some signatures
 * that they refuse. 0 if the signature is right. */
int omc_ed25519_check(const uint8_t sig[64], const uint8_t key[32], const uint8_t *msg, size_t n);

#endif
