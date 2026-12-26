/* omc table: many playback.json files (docs/PLAYBACK.md) as one cross-build table.
 * Each file is one build ("on") that replayed recordings made by other builds ("from").
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "omc/hash.h"

/* ---- a small tolerant JSON reader: enough for playback.json, no dependency ---- */

enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };

typedef struct jv {
  int type;
  double num;
  char* str;       /* J_STR */
  char** keys;     /* J_OBJ: one per item */
  struct jv** kid; /* J_ARR, J_OBJ */
  int n, cap;
} jv;

typedef struct {
  const char* s;
  int bad;
} jp;

static char* dup_text(const char* s) {
  size_t n = strlen(s ? s : "") + 1;
  char* d = (char*)malloc(n);
  if (d) memcpy(d, s ? s : "", n);
  return d;
}

static void jv_free(jv* v) {
  int i;
  if (!v) return;
  for (i = 0; i < v->n; i++) {
    jv_free(v->kid[i]);
    if (v->keys) free(v->keys[i]);
  }
  free(v->kid), free(v->keys), free(v->str), free(v);
}

static void skip(jp* p) {
  for (;;) {
    while (*p->s == ' ' || *p->s == '\t' || *p->s == '\n' || *p->s == '\r') p->s++;
    if (p->s[0] == '/' && p->s[1] == '/') { /* the spec's examples carry comments */
      while (*p->s && *p->s != '\n') p->s++;
    } else {
      return;
    }
  }
}

static int hexval(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static char* parse_str(jp* p) {
  size_t cap = 32, n = 0;
  char* b = (char*)malloc(cap);
  if (!b || *p->s != '"') {
    free(b), p->bad = 1;
    return NULL;
  }
  p->s++;
  while (*p->s && *p->s != '"') {
    unsigned long c = (unsigned char)*p->s++;
    if (c == '\\') {
      char e = *p->s ? *p->s++ : 0;
      int k, h;
      switch (e) {
        case 'n': c = '\n'; break;
        case 't': c = '\t'; break;
        case 'r': c = '\r'; break;
        case 'b': c = '\b'; break;
        case 'f': c = '\f'; break;
        case 'u':
          for (c = 0, k = 0; k < 4; k++) {
            if ((h = hexval(*p->s)) < 0) break;
            c = c * 16 + (unsigned long)h, p->s++;
          }
          break;
        default: c = (unsigned char)e;
      }
    }
    if (n + 4 >= cap) {
      char* q = (char*)realloc(b, cap *= 2);
      if (!q) {
        free(b), p->bad = 1;
        return NULL;
      }
      b = q;
    }
    if (c < 0x80) b[n++] = (char)c;
    else if (c < 0x800) b[n++] = (char)(0xc0 | c >> 6), b[n++] = (char)(0x80 | (c & 63));
    else b[n++] = (char)(0xe0 | c >> 12), b[n++] = (char)(0x80 | (c >> 6 & 63)), b[n++] = (char)(0x80 | (c & 63));
  }
  if (*p->s != '"') p->bad = 1;
  else p->s++;
  b[n] = 0;
  return b;
}

static jv* parse(jp* p, int depth);

static int add(jv* v, char* key, jv* kid) {
  if (v->n == v->cap) {
    int cap = v->cap ? v->cap * 2 : 8;
    jv** k = (jv**)realloc(v->kid, (size_t)cap * sizeof *k);
    if (!k) return 1;
    v->kid = k;
    if (v->type == J_OBJ) {
      char** s = (char**)realloc(v->keys, (size_t)cap * sizeof *s);
      if (!s) return 1;
      v->keys = s;
    }
    v->cap = cap;
  }
  if (v->type == J_OBJ) v->keys[v->n] = key;
  v->kid[v->n++] = kid;
  return 0;
}

static jv* parse(jp* p, int depth) {
  jv* v = (jv*)calloc(1, sizeof *v);
  skip(p);
  if (!v || depth > 64) {
    free(v), p->bad = 1;
    return NULL;
  }
  if (*p->s == '{' || *p->s == '[') {
    char close = *p->s == '{' ? '}' : ']';
    v->type = close == '}' ? J_OBJ : J_ARR;
    p->s++;
    for (;;) {
      char* key = NULL;
      jv* kid;
      skip(p);
      if (*p->s == close) {
        p->s++;
        break;
      }
      if (v->type == J_OBJ) {
        key = parse_str(p);
        skip(p);
        if (p->bad || *p->s != ':') {
          free(key), p->bad = 1;
          break;
        }
        p->s++;
      }
      kid = parse(p, depth + 1);
      if (p->bad || add(v, key, kid)) {
        free(key), jv_free(kid), p->bad = 1;
        break;
      }
      skip(p);
      if (*p->s == ',') p->s++;
      else if (*p->s != close) {
        p->bad = 1;
        break;
      }
    }
  } else if (*p->s == '"') {
    v->type = J_STR, v->str = parse_str(p);
  } else if (!strncmp(p->s, "true", 4) || !strncmp(p->s, "false", 5)) {
    v->type = J_BOOL, v->num = *p->s == 't';
    p->s += *p->s == 't' ? 4 : 5;
  } else if (!strncmp(p->s, "null", 4)) {
    p->s += 4;
  } else {
    char* end;
    v->type = J_NUM, v->num = strtod(p->s, &end);
    if (end == p->s) p->bad = 1;
    p->s = end;
  }
  if (p->bad) {
    jv_free(v);
    return NULL;
  }
  return v;
}

static const jv* get(const jv* v, const char* key) {
  int i;
  if (!v || v->type != J_OBJ) return NULL;
  for (i = 0; i < v->n; i++)
    if (!strcmp(v->keys[i], key)) return v->kid[i];
  return NULL;
}

static const char* text(const jv* v, const char* key) {
  const jv* x = get(v, key);
  return x && x->type == J_STR && x->str && *x->str ? x->str : NULL;
}

static double num(const jv* v, const char* key) {
  const jv* x = get(v, key);
  return x && x->type == J_NUM ? x->num : 0;
}

static jv* load(const char* path) {
  FILE* f = fopen(path, "rb");
  char* b = NULL;
  size_t n = 0, cap = 0, k;
  jp p;
  jv* v;
  if (!f) return NULL;
  do {
    if (n + 4096 + 1 > cap) {
      char* q = (char*)realloc(b, cap = cap ? cap * 2 : 65536);
      if (!q) {
        free(b), fclose(f);
        return NULL;
      }
      b = q;
    }
    k = fread(b + n, 1, cap - n - 1, f);
    n += k;
  } while (k > 0);
  fclose(f);
  if (!b) return NULL;
  b[n] = 0;
  p.s = b, p.bad = 0;
  v = parse(&p, 0);
  free(b);
  if (v && v->type != J_OBJ) jv_free(v), v = NULL;
  return v;
}

/* ---- --from-index: name each recording by the build that made it, from a recordings folder's index.tsv
 * (columns file, recording_build, ...; file relative to the index). A recording is matched by its file's
 * SHA-256 (playback.json's "omr"), so a copy in any folder gets the same name. */

typedef struct {
  char hex[65];
  char* build;
} named;

static named* index_rows;
static int index_n, index_cap;

static int hash_file(const char* path, char hex[65]) {
  FILE* f = fopen(path, "rb");
  omc_sha256_ctx c;
  uint8_t b[65536], h[32];
  size_t k;
  int i;
  if (!f) return 1;
  omc_sha256_init(&c);
  while ((k = fread(b, 1, sizeof b, f)) > 0) omc_sha256_update(&c, b, k);
  fclose(f);
  omc_sha256_final(&c, h);
  for (i = 0; i < 32; i++) sprintf(hex + 2 * i, "%02x", h[i]);
  return 0;
}

/* The build's name without its parenthesised details: "orca 0.1.0-crossplay.24 (exe ...)" -> "orca
 * 0.1.0-crossplay.24". */
static char* short_build(const char* s) {
  char* d = dup_text(s);
  char* q = d ? strstr(d, " (") : NULL;
  if (q) *q = 0;
  return d;
}

static int read_index(const char* path) {
  FILE* f = fopen(path, "rb");
  char line[4096], file[4096];
  const char* slash = strrchr(path, '/');
  size_t dir = slash ? (size_t)(slash - path + 1) : 0;
  int first = 1;
  if (!f) {
    fprintf(stderr, "%s: can't read\n", path);
    return 1;
  }
  while (fgets(line, sizeof line, f)) {
    char *tab = strchr(line, '\t'), *end;
    named* r;
    if (first) {
      first = 0;
      if (!strncmp(line, "file\t", 5)) continue;
    }
    if (!tab) continue;
    *tab = 0;
    end = strchr(tab + 1, '\t');
    if (!end) end = tab + 1 + strcspn(tab + 1, "\r\n");
    *end = 0;
    if (!*line || !tab[1] || dir + strlen(line) >= sizeof file) continue;
    memcpy(file, path, dir), strcpy(file + dir, line);
    if (index_n == index_cap) {
      int cap = index_cap ? index_cap * 2 : 64;
      named* q = (named*)realloc(index_rows, (size_t)cap * sizeof *q);
      if (!q) break;
      index_rows = q, index_cap = cap;
    }
    r = &index_rows[index_n];
    if (hash_file(file, r->hex)) continue; /* listed but gone: its rows keep the header's name */
    r->build = short_build(tab + 1);
    index_n++;
  }
  fclose(f);
  return 0;
}

static const char* index_build(const char* omr) {
  int i;
  for (i = 0; omr && i < index_n; i++)
    if (!strcmp(index_rows[i].hex, omr)) return index_rows[i].build;
  return NULL;
}

/* ---- the table ---- */

typedef struct {
  char *from, *on, *diff_file, *diff_field, *diff_why;
  long diff_frame;
  int passed, failed, skipped, items, has_diff, diffs; /* diffs: fails with a first_diff */
} pair;

typedef struct {
  pair* r;
  int n, cap;
} pairs;

static pair* find(pairs* t, const char* from, const char* on, int items) {
  int i;
  for (i = 0; i < t->n; i++)
    if (!strcmp(t->r[i].from, from) && !strcmp(t->r[i].on, on)) return &t->r[i];
  if (t->n == t->cap) {
    int cap = t->cap ? t->cap * 2 : 16;
    pair* q = (pair*)realloc(t->r, (size_t)cap * sizeof *q);
    if (!q) return NULL;
    t->r = q, t->cap = cap;
  }
  memset(&t->r[t->n], 0, sizeof *t->r);
  t->r[t->n].from = dup_text(from), t->r[t->n].on = dup_text(on), t->r[t->n].items = items;
  return &t->r[t->n++];
}

/* DIFFERENT needs a real difference (a first_diff): a fail with only a why (the adapter exited, the
 * recording didn't read) proves nothing either way. */
static const char* verdict(const pair* x) {
  if (x->diffs > 0) return "DIFFERENT";
  if (x->passed > 0) return "SAME";
  return "UNPROVEN";
}

/* "field@frame (file)", or the why when the failure has no first_diff. */
static void diff_text(const pair* x, char* b, size_t size) {
  if (!x->has_diff) snprintf(b, size, "-");
  else if (x->diff_field) snprintf(b, size, "%s@%ld (%s)", x->diff_field, x->diff_frame, x->diff_file);
  else snprintf(b, size, "%s (%s)", x->diff_why ? x->diff_why : "?", x->diff_file);
}

static int add_file(pairs* t, const char* path) {
  jv* v = load(path);
  const jv *recs, *cov;
  const char* on;
  int i, items = 0;
  if (!v || !get(v, "omc_playback")) {
    fprintf(stderr, "%s: not a readable playback.json\n", path);
    jv_free(v);
    return 1;
  }
  on = text(v, "build") ? text(v, "build") : text(v, "name_tag") ? text(v, "name_tag") : path;
  cov = get(get(v, "coverage"), "items");
  if (cov && cov->type == J_ARR) items = cov->n; /* the whole file's: coverage isn't split by from */
  recs = get(v, "recordings");
  for (i = 0; recs && recs->type == J_ARR && i < recs->n; i++) {
    const jv* r = recs->kid[i];
    const char *from = index_build(text(r, "omr")), *res = text(r, "result");
    pair* x;
    if (!from) from = text(r, "from_build");
    if (!from) from = text(r, "from_name_tag");
    if (!from) from = text(r, "from_tag");
    if (!from) from = "?";
    if (!(x = find(t, from, on, items))) break;
    if (res && !strcmp(res, "pass")) x->passed++;
    else if (res && !strcmp(res, "fail")) {
      const jv* d = get(r, "first_diff");
      if (d && d->type == J_OBJ && !x->diffs++) { /* the first real difference names the pair */
        free(x->diff_file), free(x->diff_field), free(x->diff_why);
        x->has_diff = 1;
        x->diff_file = dup_text(text(r, "file") ? text(r, "file") : "?");
        x->diff_field = text(d, "field") ? dup_text(text(d, "field")) : NULL;
        x->diff_frame = (long)num(d, "frame");
        x->diff_why = text(r, "why") ? dup_text(text(r, "why")) : NULL;
      }
      if (!x->failed++ && !x->has_diff) {
        x->has_diff = 1;
        x->diff_file = dup_text(text(r, "file") ? text(r, "file") : "?");
        x->diff_field = text(d, "field") ? dup_text(text(d, "field")) : NULL;
        x->diff_frame = (long)num(d, "frame");
        x->diff_why = text(r, "why") ? dup_text(text(r, "why")) : NULL;
      }
    } else {
      x->skipped++;
    }
  }
  jv_free(v);
  return 0;
}

static void json_str(FILE* f, const char* s) {
  if (!s) {
    fputs("null", f);
    return;
  }
  fputc('"', f);
  for (; *s; s++) {
    unsigned char c = (unsigned char)*s;
    if (c == '"' || c == '\\') fprintf(f, "\\%c", c);
    else if (c < 0x20) fprintf(f, "\\u%04x", c);
    else fputc(c, f);
  }
  fputc('"', f);
}

static int write_json(const pairs* t, const char* path) {
  FILE* f = fopen(path, "wb");
  int i;
  if (!f) return 1;
  fprintf(f, "{\n  \"omc_table\": 1,\n  \"rows\": [");
  for (i = 0; i < t->n; i++) {
    const pair* x = &t->r[i];
    fprintf(f, "%s\n    {\"from\": ", i ? "," : ""), json_str(f, x->from);
    fprintf(f, ", \"on\": "), json_str(f, x->on);
    fprintf(f, ", \"passed\": %d, \"failed\": %d, \"skipped\": %d, \"first_diff\": ", x->passed, x->failed,
            x->skipped);
    if (!x->has_diff) fputs("null", f);
    else {
      fputs("{\"file\": ", f), json_str(f, x->diff_file);
      fputs(", \"field\": ", f), json_str(f, x->diff_field);
      if (x->diff_field) fprintf(f, ", \"frame\": %ld", x->diff_frame);
      if (x->diff_why) fputs(", \"why\": ", f), json_str(f, x->diff_why);
      fputs("}", f);
    }
    fprintf(f, ", \"differences\": %d, \"coverage_items\": %d, \"verdict\": \"%s\"}", x->diffs, x->items, verdict(x));
  }
  fprintf(f, "%s]\n}\n", t->n ? "\n  " : "");
  return fclose(f) != 0;
}

static int width(const char* s, int w) {
  int n = (int)strlen(s);
  return n > w ? n : w;
}

/* Names in first-seen order, from (which = 0) or on (which = 1). */
static int names(const pairs* t, int which, const char** out) {
  int i, k, n = 0;
  for (i = 0; i < t->n; i++) {
    const char* s = which ? t->r[i].on : t->r[i].from;
    for (k = 0; k < n && strcmp(out[k], s); k++) {
    }
    if (k == n) out[n++] = s;
  }
  return n;
}

int table(int argc, char** argv) {
  pairs t = {0};
  const char* json = NULL;
  const char **froms, **ons;
  char d[512], cell[64];
  int i, k, nf, no, bad = 0, wf = 9, wo = 2, wd = 16, wc = 0, ok = 1;
  for (i = 0; i < argc; i++)
    if (!strcmp(argv[i], "--from-index") && i + 1 < argc && read_index(argv[++i])) return 2;
  for (i = 0; i < argc; i++) {
    if (!strcmp(argv[i], "--json") && i + 1 < argc) json = argv[++i];
    else if (!strcmp(argv[i], "--from-index") && i + 1 < argc) i++;
    else if (add_file(&t, argv[i])) bad = 1;
  }
  if (bad) return 2;
  for (i = 0; i < t.n; i++) {
    wf = width(t.r[i].from, wf), wo = width(t.r[i].on, wo);
    diff_text(&t.r[i], d, sizeof d), wd = width(d, wd);
  }
  printf("%-*s  %-*s  %6s  %6s  %7s  %-*s  %8s  %s\n", wf, "from", wo, "on", "passed", "failed", "skipped", wd,
         "first difference", "coverage", "verdict");
  for (i = 0; i < t.n; i++) {
    const pair* x = &t.r[i];
    diff_text(x, d, sizeof d);
    printf("%-*s  %-*s  %6d  %6d  %7d  %-*s  %8d  %s\n", wf, x->from, wo, x->on, x->passed, x->failed, x->skipped, wd,
           d, x->items, verdict(x));
    if (strcmp(verdict(x), "SAME")) ok = 0;
  }
  if (!t.n) ok = 0, printf("(no recordings)\n");
  /* The matrix: rows = from, columns = on, cells = verdict passed/total. */
  froms = (const char**)calloc((size_t)t.n + 1, sizeof *froms);
  ons = (const char**)calloc((size_t)t.n + 1, sizeof *ons);
  if (froms && ons && t.n) {
    nf = names(&t, 0, froms), no = names(&t, 1, ons);
    wc = 14;
    for (k = 0; k < no; k++) wc = width(ons[k], wc);
    printf("\n%-*s", wf, "from \\ on");
    for (k = 0; k < no; k++) printf("  %-*s", wc, ons[k]);
    printf("\n");
    for (i = 0; i < nf; i++) {
      printf("%-*s", wf, froms[i]);
      for (k = 0; k < no; k++) {
        int j;
        snprintf(cell, sizeof cell, "-");
        for (j = 0; j < t.n; j++)
          if (!strcmp(t.r[j].from, froms[i]) && !strcmp(t.r[j].on, ons[k]))
            snprintf(cell, sizeof cell, "%s %d/%d", verdict(&t.r[j]), t.r[j].passed,
                     t.r[j].passed + t.r[j].failed + t.r[j].skipped);
        printf("  %-*s", wc, cell);
      }
      printf("\n");
    }
  }
  free(froms), free(ons);
  if (json && write_json(&t, json)) {
    fprintf(stderr, "%s: can't write\n", json);
    ok = 0;
  }
  for (i = 0; i < t.n; i++)
    free(t.r[i].from), free(t.r[i].on), free(t.r[i].diff_file), free(t.r[i].diff_field), free(t.r[i].diff_why);
  free(t.r);
  for (i = 0; i < index_n; i++) free(index_rows[i].build);
  free(index_rows), index_rows = NULL, index_n = index_cap = 0;
  return ok ? 0 : 1;
}
