/* The playback check (include/omc/playback.h, docs/PLAYBACK.md).
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "omc/playback.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "omc/brawl_pplus0.h"
#include "omc/hash.h"

#ifndef OMC_VERSION_TEXT
#define OMC_VERSION_TEXT "0.1.0"
#endif

typedef struct {
  char *file, *from_build, *from_tag, *why, *field, *note;
  char sha[65], want[132], got[132]; /* the first 64 bytes of a value */
  uint32_t frames, checkpoints, diff_frame;
  int result, has_diff;
} rec;

typedef struct {
  char* name;
  int n, last;
} item;

struct omc_playback {
  char *profile, *mode, *build, *tag;
  rec* r;
  int n, cap;
  item* it;
  int n_items, cap_items;
  char** opened;
  int n_opened, cap_opened, opens_known;
  uint64_t frames;
};

static char* dup(const char* s) {
  size_t n = strlen(s ? s : "") + 1;
  char* d = (char*)malloc(n);
  if (d) memcpy(d, s ? s : "", n);
  return d;
}

static int grow(void** p, int* cap, int n, size_t size) {
  void* q;
  if (n < *cap) return 0;
  q = realloc(*p, (size_t)(*cap ? *cap * 2 : 16) * size);
  if (!q) return 1;
  *p = q, *cap = *cap ? *cap * 2 : 16;
  return 0;
}

/* A name_tag a result can prove for: 64 lower-case hex digits, not all zeros (no fingerprint). */
static int named(const char* t) {
  int i, zero = 1;
  for (i = 0; t && i < 64; i++) {
    if (!((t[i] >= '0' && t[i] <= '9') || (t[i] >= 'a' && t[i] <= 'f'))) return 0;
    if (t[i] != '0') zero = 0;
  }
  return t && !t[64] && !zero;
}

omc_playback* omc_playback_new(const char* profile, const char* mode, const char* build, const char* name_tag) {
  omc_playback* p = (omc_playback*)calloc(1, sizeof *p);
  if (!p) return NULL;
  p->profile = profile && *profile ? dup(profile) : NULL;
  p->mode = mode && *mode ? dup(mode) : NULL;
  p->build = dup(build), p->tag = dup(name_tag);
  return p;
}

void omc_playback_free(omc_playback* p) {
  int i;
  if (!p) return;
  for (i = 0; i < p->n; i++)
    free(p->r[i].file), free(p->r[i].from_build), free(p->r[i].from_tag), free(p->r[i].why), free(p->r[i].field),
        free(p->r[i].note);
  for (i = 0; i < p->n_items; i++) free(p->it[i].name);
  for (i = 0; i < p->n_opened; i++) free(p->opened[i]);
  free(p->r), free(p->it), free(p->opened);
  free(p->profile), free(p->mode), free(p->build), free(p->tag);
  free(p);
}

int omc_playback_opened(omc_playback* p, const char* path) {
  int i;
  if (!p) return 1;
  p->opens_known = 1;
  if (!path || !*path) return 0;
  for (i = 0; i < p->n_opened; i++)
    if (!strcmp(p->opened[i], path)) return 0;
  if (grow((void**)&p->opened, &p->cap_opened, p->n_opened, sizeof *p->opened)) return 1;
  if (!(p->opened[p->n_opened] = dup(path))) return 1;
  p->n_opened++;
  return 0;
}

void omc_playback_counts(const omc_playback* p, int* passed, int* failed, int* skipped) {
  int i, c[3] = {0, 0, 0};
  for (i = 0; p && i < p->n; i++) c[p->r[i].result]++;
  if (passed) *passed = c[0];
  if (failed) *failed = c[1];
  if (skipped) *skipped = c[2];
}

/* ---- coverage: what the passing recordings played ---- */

static void cover(omc_playback* p, const char* fmt, ...) {
  char name[320];
  int i;
  va_list a;
  va_start(a, fmt);
  vsnprintf(name, sizeof name, fmt, a);
  va_end(a);
  for (i = 0; i < p->n_items && strcmp(p->it[i].name, name); i++) {
  }
  if (i < p->n_items) {
    if (p->it[i].last != p->n) p->it[i].n++, p->it[i].last = p->n; /* once per recording */
    return;
  }
  if (grow((void**)&p->it, &p->cap_items, p->n_items, sizeof *p->it) || !(p->it[i].name = dup(name))) return;
  p->it[i].n = 1, p->it[i].last = p->n, p->n_items++;
}

static void cover_record(omc_playback* p, const omc_record* a, const char* profile) {
  size_t n;
  const uint8_t* setup = omc_record_setup(a, &n);
  const char* mode = omc_record_get(a, "mode");
  omc_bpp0_setup* s;
  uint32_t i;
  int k;
  if (mode) cover(p, "mode:%s", mode);
  if (!setup || !profile || strcmp(profile, OMC_BPP0_PROFILE)) return;
  s = (omc_bpp0_setup*)malloc(sizeof *s);
  if (s && !omc_bpp0_setup_decode(s, setup, n)) {
    /* The mode's rules in one item: rule set, hazards, items and every code-menu value. They are the
     * same in every match of a mode, so they would only be noise item by item. */
    uint8_t head[sizeof s->set_rule + 1 + sizeof s->item_switch], *all;
    size_t n_all = sizeof head + s->n_code_menu * sizeof(omc_bpp0_value);
    int players = 0;
    memcpy(head, s->set_rule, sizeof s->set_rule), head[sizeof s->set_rule] = s->hazards_off;
    memcpy(head + sizeof s->set_rule + 1, s->item_switch, sizeof s->item_switch);
    if ((all = (uint8_t*)malloc(n_all))) {
      uint8_t* at = all + sizeof head;
      memcpy(all, head, sizeof head);
      for (i = 0; i < s->n_code_menu; i++, at += sizeof(omc_bpp0_value)) {
        memset(at, 0, sizeof(omc_bpp0_value));
        snprintf((char*)at, 64, "%s", s->code_menu[i].name);
        at[64] = (uint8_t)(s->code_menu[i].value >> 24), at[65] = (uint8_t)(s->code_menu[i].value >> 16);
        at[66] = (uint8_t)(s->code_menu[i].value >> 8), at[67] = (uint8_t)s->code_menu[i].value;
      }
      cover(p, "mode-rules:%016llx", (unsigned long long)omc_xxh3(all, n_all));
      free(all);
    }
    cover(p, "stage:%02x", s->init_block[0x12]);
    for (k = 0; k < 4; k++)
      if (s->ports[k].state != 3) cover(p, "character:%02x", s->ports[k].character), players++;
    cover(p, "port-count:%d", players);
    for (k = 0; k < 4; k++)
      if (s->ports[k].state == 1) cover(p, "cpu");
  }
  free(s);
}

/* ---- one recording ---- */

static void hex(char* out, size_t cap, const uint8_t* b, size_t n) {
  size_t i;
  out[0] = 0;
  for (i = 0; i < n && i * 2 + 2 < cap; i++) snprintf(out + i * 2, 3, "%02x", b[i]);
}

static int checkpoint(const omc_record* r, uint32_t frame, uint64_t* l1) {
  uint32_t i, f;
  for (i = 0; !omc_record_hash_at(r, i, &f, l1); i++)
    if (f == frame) return 0;
  return 1;
}

static void proof_value(const omc_record* r, uint32_t frame, const char* column, char* out, size_t cap) {
  omc_proof_column c;
  uint32_t at;
  int i;
  const uint8_t* row = omc_record_proof(r, frame);
  out[0] = 0;
  for (i = 0; row && !omc_record_proof_column(r, i, &c, &at); i++)
    if (!strcmp(c.name, column)) {
      hex(out, cap, row + at, c.bytes);
      return;
    }
}

/* Does b have a checkpoint at this frame? */
static int has_checkpoint(const omc_record* b, uint32_t frame) {
  uint64_t l1;
  return !checkpoint(b, frame, &l1);
}

/* Fail means one thing: a start value, checkpoint or proof row the replay reached differs. Checkpoints and
 * proof rows past the recording's last input aren't expected (the recorder kept running on inputs it didn't
 * keep), so they are never judged; a replay that stopped early, or a recording with nothing to compare, is a
 * skip with its why. */
static void judge(rec* x, const omc_record* a, const omc_record* b) {
  omc_compare c;
  uint64_t wa, wb;
  char why[160] = "";
  uint32_t want = omc_record_hash_count(a), first = 0, frames = 0, end, i, f, in_range = 0, back = 0;
  omc_record_compare(a, b, &c);
  omc_record_inputs(a, &first, &frames, NULL, NULL, NULL);
  end = first + frames; /* frames from `end` on are past the last input */
  for (i = 0; !omc_record_hash_at(a, i, &f, &wa); i++)
    if (f < end) in_range++, back += has_checkpoint(b, f);
  x->result = OMC_PLAYBACK_SKIP;
  if (omc_record_start_l1(a, &wa)) {
    snprintf(why, sizeof why, "no start L1 in the recording");
  } else if (!want) {
    snprintf(why, sizeof why, "no checkpoints in the recording");
  } else if (c.start_l1 == 1) {
    x->result = OMC_PLAYBACK_FAIL;
    x->has_diff = 1, x->diff_frame = first, x->field = dup("start");
    snprintf(x->want, sizeof x->want, "%016llx", (unsigned long long)wa);
    if (!omc_record_start_l1(b, &wb)) snprintf(x->got, sizeof x->got, "%016llx", (unsigned long long)wb);
  } else if (c.proof_mismatch && c.first_bad_proof < end) {
    x->result = OMC_PLAYBACK_FAIL;
    x->has_diff = 1, x->diff_frame = c.first_bad_proof, x->field = dup(c.first_bad_column);
    proof_value(a, c.first_bad_proof, c.first_bad_column, x->want, sizeof x->want);
    proof_value(b, c.first_bad_proof, c.first_bad_column, x->got, sizeof x->got);
  } else if (c.hash_mismatch && c.first_bad_hash < end) {
    x->result = OMC_PLAYBACK_FAIL;
    x->has_diff = 1, x->diff_frame = c.first_bad_hash, x->field = dup("checkpoint");
    if (!checkpoint(a, c.first_bad_hash, &wa)) snprintf(x->want, sizeof x->want, "%016llx", (unsigned long long)wa);
    if (!checkpoint(b, c.first_bad_hash, &wb)) snprintf(x->got, sizeof x->got, "%016llx", (unsigned long long)wb);
  } else if (c.start_l1 != 0) {
    snprintf(why, sizeof why, "no start L1 came back");
  } else if (!in_range) {
    snprintf(why, sizeof why, "no checkpoints within the recorded inputs");
  } else if (back != in_range) {
    snprintf(why, sizeof why, "%u of %u checkpoints came back", back, in_range);
  } else {
    x->result = OMC_PLAYBACK_PASS;
    if (want > in_range) {
      char note[96];
      snprintf(note, sizeof note, "%u checkpoint%s past the last input not checked", want - in_range,
               want - in_range == 1 ? "" : "s");
      x->note = dup(note);
    }
  }
  if (*why) x->why = dup(why);
}

static int add_one(omc_playback* p, const char* file, const void* recording, size_t len, const omc_record* got,
                   const char* why, int refused) {
  omc_record* a;
  rec* x;
  const char* profile;
  const char* mode;
  uint8_t sha[32];
  omc_sha256_ctx h;
  uint32_t first;
  if (!p || grow((void**)&p->r, &p->cap, p->n, sizeof *p->r)) return -1;
  x = &p->r[p->n];
  memset(x, 0, sizeof *x);
  x->file = dup(file);
  if (recording && len) {
    omc_sha256_init(&h), omc_sha256_update(&h, recording, len), omc_sha256_final(&h, sha);
    hex(x->sha, sizeof x->sha, sha, 32);
  }
  a = recording && len ? omc_record_load(recording, len) : NULL;
  if (!a) {
    x->result = OMC_PLAYBACK_SKIP, x->why = dup("recording unreadable"); /* junk or truncated */
    p->n++;
    return OMC_PLAYBACK_SKIP;
  }
  profile = omc_record_get(a, "profile"), mode = omc_record_get(a, "mode");
  if (!p->profile && profile) p->profile = dup(profile);
  if (!p->mode && mode) p->mode = dup(mode);
  x->from_build = dup(omc_record_get(a, "build"));
  x->from_tag = dup(omc_record_get(a, "fingerprint"));
  omc_record_inputs(a, &first, &x->frames, NULL, NULL, NULL);
  x->checkpoints = omc_record_hash_count(a);
  if (!profile || !p->profile || strcmp(profile, p->profile)) {
    x->result = OMC_PLAYBACK_SKIP, x->why = dup("recorded with another profile");
  } else if (!mode || !p->mode || strcmp(mode, p->mode)) {
    x->result = OMC_PLAYBACK_SKIP, x->why = dup("recorded in another mode");
  } else if (refused) {
    x->result = OMC_PLAYBACK_SKIP, x->why = dup(why && *why ? why : "this build refused it");
  } else if (!got) {
    x->result = OMC_PLAYBACK_SKIP, x->why = dup(why && *why ? why : "no record came back");
  } else {
    judge(x, a, got);
  }
  if (x->result == OMC_PLAYBACK_PASS) cover_record(p, a, profile), p->frames += x->frames;
  omc_record_free(a);
  p->n++;
  return x->result;
}

int omc_playback_add(omc_playback* p, const char* file, const void* recording, size_t len, const omc_record* got,
                     const char* why) {
  return add_one(p, file, recording, len, got, why, 0);
}

int omc_playback_refused(omc_playback* p, const char* file, const void* recording, size_t len, const char* why) {
  return add_one(p, file, recording, len, NULL, why, 1);
}

/* ---- the result file ---- */

typedef struct {
  char* b;
  size_t n, cap;
  int bad;
} out;

static void put(out* o, const char* fmt, ...) {
  va_list a;
  int k;
  if (o->bad) return;
  for (;;) {
    va_start(a, fmt);
    k = vsnprintf(o->b + o->n, o->cap - o->n, fmt, a);
    va_end(a);
    if (k < 0) {
      o->bad = 1;
      return;
    }
    if ((size_t)k < o->cap - o->n) break;
    {
      size_t cap = (o->cap + (size_t)k) * 2;
      char* b = (char*)realloc(o->b, cap);
      if (!b) {
        o->bad = 1;
        return;
      }
      o->b = b, o->cap = cap;
    }
  }
  o->n += (size_t)k;
}

static void str(out* o, const char* s) {
  if (!s) {
    put(o, "null");
    return;
  }
  put(o, "\"");
  for (; *s; s++) {
    unsigned char c = (unsigned char)*s;
    if (c == '"' || c == '\\') put(o, "\\%c", c);
    else if (c < 0x20) put(o, "\\u%04x", c);
    else put(o, "%c", c);
  }
  put(o, "\"");
}

static int by_name(const void* a, const void* b) {
  return strcmp(((const item*)a)->name, ((const item*)b)->name);
}

static int by_path(const void* a, const void* b) {
  return strcmp(*(char* const*)a, *(char* const*)b);
}

static const char* const result_name[] = {"pass", "fail", "skip"};

int omc_playback_json(const omc_playback* p, const char* ran_at, char** result, size_t* len) {
  out o = {0};
  int i, c[3];
  if (!p || !result) return 1;
  o.b = (char*)malloc(o.cap = 4096);
  if (!o.b) return 1;
  o.b[0] = 0;
  omc_playback_counts(p, &c[0], &c[1], &c[2]);
  qsort(p->it, (size_t)p->n_items, sizeof *p->it, by_name);
  qsort(p->opened, (size_t)p->n_opened, sizeof *p->opened, by_path);
  put(&o, "{\n  \"omc_playback\": 1,\n  \"omc\": \"%s\",\n  \"profile\": ", OMC_VERSION_TEXT), str(&o, p->profile);
  put(&o, ",\n  \"mode\": "), str(&o, p->mode);
  put(&o, ",\n  \"build\": "), str(&o, p->build);
  put(&o, ",\n  \"name_tag\": "), str(&o, p->tag);
  put(&o, ",\n  \"ran_at\": "), str(&o, ran_at);
  put(&o, ",\n  \"recordings\": [");
  for (i = 0; i < p->n; i++) {
    const rec* x = &p->r[i];
    put(&o, "%s\n    {\"file\": ", i ? "," : ""), str(&o, x->file);
    put(&o, ", \"omr\": "), str(&o, *x->sha ? x->sha : NULL);
    put(&o, ", \"from_build\": "), str(&o, x->from_build);
    put(&o, ", \"from_name_tag\": "), str(&o, x->from_tag);
    put(&o, ", \"frames\": %u, \"checkpoints\": %u, \"result\": \"%s\"", x->frames, x->checkpoints,
        result_name[x->result]);
    if (x->has_diff) {
      put(&o, ", \"first_diff\": {\"frame\": %u, \"field\": ", x->diff_frame), str(&o, x->field);
      put(&o, ", \"want\": "), str(&o, *x->want ? x->want : NULL);
      put(&o, ", \"got\": "), str(&o, *x->got ? x->got : NULL);
      put(&o, "}");
    }
    if (x->why) put(&o, ", \"why\": "), str(&o, x->why);
    if (x->note) put(&o, ", \"note\": "), str(&o, x->note);
    put(&o, "}");
  }
  put(&o, "%s],\n  \"passed\": %d,\n  \"failed\": %d,\n  \"skipped\": %d,\n", p->n ? "\n  " : "", c[0], c[1], c[2]);
  /* Equal only when something passed, nothing failed, and the result names the build it is about (its
   * gameplay fingerprint, 64 hex): zero passed proves nothing, and an unnamed result can't be matched to a build. */
  put(&o, "  \"proves\": %s,\n", c[0] > 0 && !c[1] && named(p->tag) ? "true" : "false");
  put(&o, "  \"coverage\": {\"frames\": %llu, \"items\": [", (unsigned long long)p->frames);
  for (i = 0; i < p->n_items; i++) {
    put(&o, "%s\n    {\"item\": ", i ? "," : ""), str(&o, p->it[i].name);
    put(&o, ", \"recordings\": %d}", p->it[i].n);
  }
  put(&o, "%s]},\n  \"files_opened\": ", p->n_items ? "\n  " : "");
  if (!p->opens_known) put(&o, "null");
  else {
    put(&o, "[");
    for (i = 0; i < p->n_opened; i++) put(&o, "%s\n    ", i ? "," : ""), str(&o, p->opened[i]);
    put(&o, "%s]", p->n_opened ? "\n  " : "");
  }
  put(&o, "\n}\n");
  if (o.bad) {
    free(o.b);
    return 1;
  }
  *result = o.b;
  if (len) *len = o.n;
  return 0;
}

/* The value after `"key": ` in our own playback.json (docs/PLAYBACK.md: one key per line, no nesting before
 * "recordings"), copied into out; 0 when absent. Strings lose their quotes. */
static int top_value(const char* json, size_t len, const char* key, char* out, size_t cap) {
  char k[64];
  const char *at, *end = json + len, *v;
  size_t n = 0;
  int quoted;
  snprintf(k, sizeof k, "\n  \"%s\": ", key);
  for (at = json; at && at < end; at++) {
    at = (const char*)memchr(at, '\n', (size_t)(end - at));
    if (!at || (size_t)(end - at) < strlen(k)) return 0;
    if (!memcmp(at, k, strlen(k))) break;
  }
  if (!at || at >= end) return 0;
  v = at + strlen(k), quoted = v < end && *v == '"';
  v += quoted;
  while (v + n < end && n + 1 < cap && (quoted ? v[n] != '"' : (v[n] != ',' && v[n] != '\n'))) n++;
  memcpy(out, v, n), out[n] = 0;
  return 1;
}

int omc_playback_check(const char* json, size_t len, const char* name_tag, char* why, size_t cap) {
  char v[80], tag[80];
  const char* say = NULL;
  if (!json || !len || !top_value(json, len, "omc_playback", v, sizeof v) || strcmp(v, "1"))
    say = "no playback check result (run omc kit --playback)";
  else if (!top_value(json, len, "name_tag", tag, sizeof tag) || !named(tag))
    say = "the playback check result names no build (re-run it with --tag or --game)";
  else if (!name_tag || strcmp(tag, name_tag))
    say = "the playback check result is for another build (its name_tag isn't this build's fingerprint)";
  else if (!top_value(json, len, "proves", v, sizeof v) || strcmp(v, "true"))
    say = "this build's playback check did not pass";
  if (why && cap) snprintf(why, cap, "%s", say ? say : "");
  return !say;
}
