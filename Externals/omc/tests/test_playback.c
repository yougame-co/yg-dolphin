/* The playback check: results, first difference, coverage, and the result file.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "omc/playback.h"

static int bad;
#define CHECK(x) \
  do { \
    if (!(x)) printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x), bad = 1; \
  } while (0)

static uint8_t* read_all(const char* path, size_t* len) {
  FILE* f = fopen(path, "rb");
  uint8_t* b;
  long n;
  if (!f || fseek(f, 0, SEEK_END) || (n = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET)) return NULL;
  b = (uint8_t*)malloc((size_t)n);
  if (b && fread(b, 1, (size_t)n, f) != (size_t)n) free(b), b = NULL;
  fclose(f);
  *len = (size_t)n;
  return b;
}

int main(int argc, char** argv) {
  size_t len, jl;
  uint8_t* bytes;
  omc_record *same, *off;
  omc_playback* p;
  char* json = NULL;
  uint32_t frame;
  uint64_t l1;
  int c[3];
  if (argc < 2 || !(bytes = read_all(argv[1], &len))) {
    printf("usage: test_playback <match.omr>\n");
    return 1;
  }
  same = omc_record_load(bytes, len), off = omc_record_load(bytes, len);
  CHECK(same && off);
  omc_record_hash_at(off, 10, &frame, &l1);
  omc_record_add_hash(off, frame, l1 ^ 1); /* replaces checkpoint 10 and drops the rest */

  p = omc_playback_new(NULL, NULL, "test build", "ab12");
  CHECK(omc_playback_add(p, "same.omr", bytes, len, same, NULL) == OMC_PLAYBACK_PASS);
  CHECK(omc_playback_add(p, "off.omr", bytes, len, off, NULL) == OMC_PLAYBACK_FAIL);
  /* Fail means a value the replay reached differs, nothing else: no record back, junk and a truncated file skip. */
  CHECK(omc_playback_add(p, "none.omr", bytes, len, NULL, "the adapter timed out") == OMC_PLAYBACK_SKIP);
  CHECK(omc_playback_add(p, "junk.omr", "junk", 4, same, NULL) == OMC_PLAYBACK_SKIP);
  CHECK(omc_playback_add(p, "cut.omr", bytes, len / 2, same, NULL) == OMC_PLAYBACK_SKIP);
  omc_playback_opened(p, "pf/stage/melee/STGBATTLEFIELD.pac");
  omc_playback_opened(p, "pf/stage/melee/STGBATTLEFIELD.pac");
  omc_playback_counts(p, &c[0], &c[1], &c[2]);
  CHECK(c[0] == 1 && c[1] == 1 && c[2] == 3);
  CHECK(!omc_playback_json(p, "2026-12-08T00:00:00Z", &json, &jl));
  CHECK(json && strlen(json) == jl);
  if (json) {
    char want[128];
    snprintf(want, sizeof want, "\"first_diff\": {\"frame\": %u, \"field\": \"checkpoint\"", frame);
    CHECK(strstr(json, want));
    CHECK(strstr(json, "\"why\": \"the adapter timed out\""));
    CHECK(strstr(json, "{\"file\": \"junk.omr\", \"omr\": "));
    CHECK(strstr(json, "\"result\": \"skip\", \"why\": \"recording unreadable\""));
    CHECK(!strstr(json, "\"note\""));
    CHECK(strstr(json, "\"profile\": \"brawl-pplus@0\""));
    CHECK(strstr(json, "\"proves\": false"));
    CHECK(strstr(json, "{\"item\": \"port-count:2\", \"recordings\": 1}"));
    CHECK(strstr(json, "\"item\": \"mode-rules:"));
    CHECK(strstr(json, "\"item\": \"character:"));
    CHECK(strstr(json, "\"item\": \"stage:"));
    CHECK(strstr(json, "\"files_opened\": [\n    \"pf/stage/melee/STGBATTLEFIELD.pac\"\n  ]"));
    if (bad) fputs(json, stdout);
  }
  omc_free(json), json = NULL;
  omc_playback_free(p);

  CHECK(!omc_playback_check("junk", 4, "ab12", NULL, 0));
  /* A recording the build refuses is skipped with its reason, never passed. */
  p = omc_playback_new(NULL, NULL, "test build", "ab12");
  CHECK(omc_playback_refused(p, "old.omr", bytes, len, "other netcode version") == OMC_PLAYBACK_SKIP);
  omc_playback_counts(p, &c[0], &c[1], &c[2]);
  CHECK(c[0] == 0 && c[1] == 0 && c[2] == 1);
  CHECK(!omc_playback_json(p, "2026-12-08T00:00:00Z", &json, &jl));
  CHECK(json && strstr(json, "\"why\": \"other netcode version\"") && strstr(json, "\"result\": \"skip\""));
  omc_free(json), json = NULL;
  omc_playback_free(p);

  /* A pass proves only with the build's name_tag: an empty one can't be matched to a build. */
  {
    const char* tags[4] = {"dc863e51" "00000000000000000000000000000000000000000000000000000000", "",
                           "0000000000000000000000000000000000000000000000000000000000000000", "ab12"};
    int t;
    for (t = 0; t < 4; t++) {
      p = omc_playback_new(NULL, NULL, "test build", tags[t]);
      CHECK(omc_playback_add(p, "same.omr", bytes, len, same, NULL) == OMC_PLAYBACK_PASS);
      CHECK(!omc_playback_json(p, "2026-12-08T00:00:00Z", &json, &jl));
      CHECK(json && strstr(json, t ? "\"proves\": false" : "\"proves\": true"));
      {
        char why[160];
        CHECK(omc_playback_check(json, jl, tags[t], why, sizeof why) == !t);
        CHECK(t ? *why != 0 : *why == 0);
        CHECK(!omc_playback_check(json, jl, "ab12", why, sizeof why));
      }
      omc_free(json), json = NULL;
      omc_playback_free(p);
    }
  }

  /* Another mode is skipped with a reason, and a result with nothing passed proves nothing. */
  p = omc_playback_new("brawl-pplus@0", "2v2", "", "");
  CHECK(omc_playback_add(p, "same.omr", bytes, len, same, NULL) == OMC_PLAYBACK_SKIP);
  CHECK(!omc_playback_json(p, "2026-12-08T00:00:00Z", &json, &jl));
  CHECK(json && strstr(json, "\"why\": \"recorded in another mode\"") && strstr(json, "\"proves\": false") &&
        strstr(json, "\"files_opened\": null"));
  omc_free(json);
  omc_playback_free(p);

  /* A stall vector: inputs stop at frame 899 but checkpoints and proof rows run on to the end, and the replay
   * stops with the inputs. What it reached is equal, so it passes, with the rest noted, not judged. */
  {
    omc_record *stall = omc_record_load(bytes, len), *early = omc_record_load(bytes, len),
               *late = omc_record_load(bytes, len), *diff = omc_record_load(bytes, len);
    uint8_t pad[512], *sb = NULL;
    size_t sl = 0;
    uint32_t first, frames, i, f, in = 0, total, last_in = 0;
    int n_ports = 0;
    uint16_t per_port = 0;
    const uint8_t* row;
    char note[96];
    CHECK(stall && early && late && diff);
    omc_record_inputs(stall, &first, &frames, NULL, &n_ports, &per_port);
    CHECK(frames > 780 && (size_t)n_ports * per_port <= sizeof pad);
    row = omc_record_input(stall, first + 779);
    CHECK(row);
    memcpy(pad, row, (size_t)n_ports * per_port);
    omc_record_add_input(stall, first + 779, pad); /* drops every input after it */
    omc_record_inputs(stall, &first, &frames, NULL, NULL, NULL);
    CHECK(frames == 780);
    total = omc_record_hash_count(stall);
    for (i = 0; !omc_record_hash_at(stall, i, &f, &l1); i++)
      if (f < first + frames) in++, last_in = f;
    CHECK(in > 0 && in < total);
    CHECK(!omc_record_save(stall, &sb, &sl));
    omc_record_hash_at(early, in - 1, &f, &l1);
    omc_record_add_hash(early, f, l1); /* the replay's checkpoints end with the inputs */
    omc_record_hash_at(late, total - 1, &f, &l1);
    omc_record_add_hash(late, f, l1 ^ 1); /* one past the last input differs: not judged */
    omc_record_hash_at(diff, in - 1, &f, &l1);
    omc_record_add_hash(diff, f, l1 ^ 1); /* the last one in range differs */
    p = omc_playback_new(NULL, NULL, "test build", "ab12");
    CHECK(omc_playback_add(p, "stall.omr", sb, sl, early, NULL) == OMC_PLAYBACK_PASS);
    CHECK(omc_playback_add(p, "stall-late.omr", sb, sl, late, NULL) == OMC_PLAYBACK_PASS);
    CHECK(omc_playback_add(p, "stall-bad.omr", sb, sl, diff, NULL) == OMC_PLAYBACK_FAIL);
    /* A full recording whose replay stopped early is a skip, not a pass and not a failure. */
    CHECK(omc_playback_add(p, "short.omr", bytes, len, early, NULL) == OMC_PLAYBACK_SKIP);
    omc_playback_counts(p, &c[0], &c[1], &c[2]);
    CHECK(c[0] == 2 && c[1] == 1 && c[2] == 1);
    CHECK(!omc_playback_json(p, "2026-12-08T00:00:00Z", &json, &jl));
    snprintf(note, sizeof note, "\"result\": \"pass\", \"note\": \"%u checkpoints past the last input not checked\"",
             total - in);
    CHECK(json && strstr(json, note));
    snprintf(note, sizeof note, "\"first_diff\": {\"frame\": %u, \"field\": \"checkpoint\"", last_in);
    CHECK(json && strstr(json, note));
    snprintf(note, sizeof note, "\"why\": \"%u of %u checkpoints came back\"", in, total);
    CHECK(json && strstr(json, note));
    if (bad && json) fputs(json, stdout);
    omc_free(json), json = NULL, omc_free(sb);
    omc_playback_free(p);
    omc_record_free(stall), omc_record_free(early), omc_record_free(late), omc_record_free(diff);
  }

  omc_record_free(same), omc_record_free(off), free(bytes);
  printf("%s\n", bad ? "FAILED" : "ok");
  return bad;
}
