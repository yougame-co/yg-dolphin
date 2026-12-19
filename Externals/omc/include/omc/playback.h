/* The playback check: two builds are the same game when one replays the other's recordings exactly.
 * Give it each recording and what this build made of it (the adapter's `replay`, docs/HARNESS.md); it
 * keeps a result per recording, what the passing ones covered, and writes playback.json (docs/PLAYBACK.md).
 * A recording fails only when a start L1, checkpoint or proof row the replay reached differs. It passes
 * when its start L1 and every checkpoint up to its last input came back, and they and every proof row the
 * two have in common are equal; checkpoints past the last input aren't expected and are only noted.
 * Anything else (unreadable, nothing came back, the replay stopped early) is a skip with a why. The
 * fingerprint is only a name tag here; the recordings are the proof.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef OMC_PLAYBACK_H
#define OMC_PLAYBACK_H
#include <stddef.h>
#include <stdint.h>

#include "omc/record.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef struct omc_playback omc_playback;

#define OMC_PLAYBACK_PASS 0
#define OMC_PLAYBACK_FAIL 1
#define OMC_PLAYBACK_SKIP 2

/* This build: its profile and mode (NULL = take them from the first recording), its name and its
 * gameplay fingerprint as hex (either may be NULL or ""). */
omc_playback* omc_playback_new(const char* profile, const char* mode, const char* build, const char* name_tag);
void omc_playback_free(omc_playback*);

/* One recording: its file name, its bytes as stored, and what this build made of it (NULL = nothing came
 * back: a skip, with `why` saying why, e.g. "the adapter timed out"). Returns OMC_PLAYBACK_PASS, _FAIL or
 * _SKIP (an unreadable or truncated recording is a skip, "recording unreadable"); -1 when out of memory. */
int omc_playback_add(omc_playback*, const char* file, const void* recording, size_t len, const omc_record* got,
                     const char* why);

/* One recording this build refuses to play as itself (another netcode version, a setup it can't load):
 * listed as skipped with `why`, never as a pass, even when it could be forced to play. Profile and mode
 * are checked first, as in omc_playback_add. */
int omc_playback_refused(omc_playback*, const char* file, const void* recording, size_t len, const char* why);

/* A file the build opened while it replayed, relative to its game folder; duplicates are dropped. Call it
 * with NULL to say the build reports its opens but opened none. Never called = files_opened is null. */
int omc_playback_opened(omc_playback*, const char* path);

void omc_playback_counts(const omc_playback*, int* passed, int* failed, int* skipped);

/* The result file. `ran_at` is an ISO 8601 UTC time ("2026-12-08T14:00:00Z"). Free *out with omc_free. */
int omc_playback_json(const omc_playback*, const char* ran_at, char** out, size_t* len);

/* The self-test step: a build's own playback.json (its bytes, as read), and whether it proves for this
 * build. Returns 1 when it is a playback result (omc_playback 1) with "proves": true whose name_tag is
 * `name_tag` (this build's gameplay fingerprint, hex); else 0, with one line saying why in `why` (may be
 * NULL), fit to show the player or a log. A launcher or SelfTest calls it before queueing. */
int omc_playback_check(const char* json, size_t len, const char* name_tag, char* why, size_t cap);

#ifdef __cplusplus
}
#endif
#endif
