/* Gameplay fingerprint: two builds with the same one will not desync over their files.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_FINGERPRINT_H
#define OMC_FINGERPRINT_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Rules are text, one per line: `class glob`, first match wins, case-insensitive, '#' comments.
 * A glob's `*` and `?` stay inside one folder, `**` crosses folders, `[0-9]` is a range.
 * Classes: gameplay (hashed), cosmetic, listed, unused. No match = gameplay. */
typedef enum { OMC_FP_GAMEPLAY, OMC_FP_COSMETIC, OMC_FP_LISTED, OMC_FP_UNUSED } omc_fp_class;
omc_fp_class omc_fp_classify(const char* rules, const char* path);
const char* omc_fp_class_name(omc_fp_class);

/* fingerprint = SHA-256("omc-fp-0\n" profile "\n" then, per gameplay file ascending by path:
 * lower-case path with '/' separators, "\n", the file's SHA-256 (32 bytes)). */
typedef struct omc_fp omc_fp;
omc_fp* omc_fp_new(const char* profile, const char* rules);
int omc_fp_add(omc_fp*, const char* path, const uint8_t sha256[32]); /* any order; 0 = ok */
int omc_fp_final(omc_fp*, uint8_t out[32]);                          /* 0 = ok */
void omc_fp_free(omc_fp*);

/* The whole thing for a folder on disk (its path in UTF-8, on Windows too). `seen` (may be NULL) is told about every file. */
typedef void (*omc_fp_seen)(void* ctx, const char* path, omc_fp_class, const uint8_t* sha256_or_null);
int omc_fp_folder(const char* profile, const char* rules, const char* root, omc_fp_seen seen,
                  void* ctx, uint8_t out[32]);

#ifdef __cplusplus
}
#endif
#endif
