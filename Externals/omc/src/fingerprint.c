/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#endif
#include "omc/fingerprint.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "omc/hash.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

static char low(char c) {
  if (c == '\\') return '/';
  return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

/* g..ge is the glob, s the path. */
static int match(const char* g, const char* ge, const char* s) {
  while (g < ge) {
    if (*g == '*') {
      int deep = g + 1 < ge && g[1] == '*';
      g += deep ? 2 : 1;
      if (deep && g < ge && *g == '/') { /* "**" + "/" also matches no folder at all */
        const char* t = s;
        for (g++;; t++) {
          if ((t == s || low(t[-1]) == '/') && match(g, ge, t)) return 1;
          if (!*t) return 0;
        }
      }
      if (deep && g == ge) return 1;
      for (;; s++) {
        if (match(g, ge, s)) return 1;
        if (!*s || (!deep && low(*s) == '/')) return 0;
      }
    }
    if (!*s) return 0;
    if (*g == '[') {
      const char* close = (const char*)memchr(g, ']', (size_t)(ge - g));
      int hit = 0;
      if (!close) return 0;
      for (g++; g < close; g++) {
        if (g + 2 < close && g[1] == '-') {
          hit |= low(*s) >= low(g[0]) && low(*s) <= low(g[2]);
          g += 2;
        } else {
          hit |= low(*s) == low(*g);
        }
      }
      if (!hit) return 0;
      g = close;
    } else if (*g == '?' ? low(*s) == '/' : low(*s) != low(*g)) {
      return 0;
    }
    g++, s++;
  }
  return !*s;
}

static const char* const names[4] = {"gameplay", "cosmetic", "listed", "unused"};
const char* omc_fp_class_name(omc_fp_class c) { return names[c]; }

omc_fp_class omc_fp_classify(const char* r, const char* path) {
  while (*r) {
    const char *end = strchr(r, '\n'), *hash, *a, *b, *g;
    int k;
    if (!end) end = r + strlen(r);
    hash = (const char*)memchr(r, '#', (size_t)(end - r));
    b = hash ? hash : end;
    while (b > r && (b[-1] == ' ' || b[-1] == '\t' || b[-1] == '\r')) b--;
    for (a = r; a < b && (*a == ' ' || *a == '\t'); a++) {}
    for (g = a; g < b && *g != ' ' && *g != '\t'; g++) {}
    for (k = 0; k < 4; k++)
      if (strlen(names[k]) == (size_t)(g - a) && !memcmp(names[k], a, (size_t)(g - a))) break;
    for (; g < b && (*g == ' ' || *g == '\t'); g++) {}
    if (k < 4 && g < b && match(g, b, path)) return (omc_fp_class)k;
    r = *end ? end + 1 : end;
  }
  return OMC_FP_GAMEPLAY;
}

typedef struct {
  char* path;
  uint8_t sha[32];
} file;

struct omc_fp {
  char *profile, *rules;
  file* f;
  size_t n, cap;
};

static char* copy(const char* s) {
  char* p = (char*)malloc(strlen(s) + 1);
  return p ? strcpy(p, s) : NULL;
}

omc_fp* omc_fp_new(const char* profile, const char* rules) {
  omc_fp* f = (omc_fp*)calloc(1, sizeof *f);
  if (!f) return NULL;
  f->profile = copy(profile), f->rules = copy(rules);
  if (f->profile && f->rules) return f;
  omc_fp_free(f);
  return NULL;
}

void omc_fp_free(omc_fp* f) {
  size_t i;
  if (!f) return;
  for (i = 0; i < f->n; i++) free(f->f[i].path);
  free(f->f), free(f->profile), free(f->rules), free(f);
}

int omc_fp_add(omc_fp* f, const char* path, const uint8_t sha[32]) {
  char* p;
  if (omc_fp_classify(f->rules, path) != OMC_FP_GAMEPLAY) return 0;
  if (f->n == f->cap) {
    size_t cap = f->cap ? f->cap * 2 : 256;
    file* g = (file*)realloc(f->f, cap * sizeof *g);
    if (!g) return 1;
    f->f = g, f->cap = cap;
  }
  if (!(p = copy(path))) return 1;
  f->f[f->n].path = p;
  memcpy(f->f[f->n++].sha, sha, 32);
  for (; *p; p++) *p = low(*p);
  return 0;
}

static int by_path(const void* a, const void* b) {
  return strcmp(((const file*)a)->path, ((const file*)b)->path);
}

int omc_fp_final(omc_fp* f, uint8_t out[32]) {
  omc_sha256_ctx c;
  size_t i;
  if (f->n) qsort(f->f, f->n, sizeof *f->f, by_path);
  omc_sha256_init(&c);
  omc_sha256_update(&c, "omc-fp-0\n", 9);
  omc_sha256_update(&c, f->profile, strlen(f->profile));
  omc_sha256_update(&c, "\n", 1);
  for (i = 0; i < f->n; i++) {
    if (i && !strcmp(f->f[i].path, f->f[i - 1].path)) return 1;
    omc_sha256_update(&c, f->f[i].path, strlen(f->f[i].path));
    omc_sha256_update(&c, "\n", 1);
    omc_sha256_update(&c, f->f[i].sha, 32);
  }
  omc_sha256_final(&c, out);
  return 0;
}

/* ---- folders ---- */

typedef struct {
  omc_fp* fp;
  omc_fp_seen seen;
  void* ctx;
  size_t root;
} walk;

#ifdef _WIN32 /* names are UTF-8 here, whatever the machine's language */
static wchar_t* wide(const char* s, wchar_t w[4096]) {
  return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, 4096) ? w : NULL;
}
static FILE* open_file(const char* path) {
  wchar_t w[4096];
  return wide(path, w) ? _wfopen(w, L"rb") : NULL;
}
#else
static FILE* open_file(const char* path) { return fopen(path, "rb"); }
#endif

static int one_file(walk* w, const char* full) {
  static const int block = 1 << 16;
  const char* path = full + w->root;
  omc_fp_class c = omc_fp_classify(w->fp->rules, path);
  uint8_t sha[32];
  int bad = 0;
  if (c == OMC_FP_GAMEPLAY) {
    FILE* f = open_file(full);
    uint8_t* b = (uint8_t*)malloc((size_t)block);
    omc_sha256_ctx h;
    size_t n;
    if (!f || !b) {
      if (f) fclose(f);
      free(b);
      return 1;
    }
    omc_sha256_init(&h);
    while ((n = fread(b, 1, (size_t)block, f)) > 0) omc_sha256_update(&h, b, n);
    bad = ferror(f);
    fclose(f);
    free(b);
    omc_sha256_final(&h, sha);
    if (bad || omc_fp_add(w->fp, path, sha)) return 1;
  }
  if (w->seen) w->seen(w->ctx, path, c, c == OMC_FP_GAMEPLAY ? sha : NULL);
  return 0;
}

static int folder(walk* w, const char* dir) {
  char full[4096];
  int bad = 0;
#ifdef _WIN32
  WIN32_FIND_DATAW e;
  wchar_t all[4096];
  char name[1024];
  HANDLE h;
  if (snprintf(full, sizeof full, "%s/*", dir) >= (int)sizeof full || !wide(full, all)) return 1;
  h = FindFirstFileW(all, &e);
  if (h == INVALID_HANDLE_VALUE) return 1;
  do {
    int is_dir = (e.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, e.cFileName, -1, name, sizeof name, NULL, NULL)) {
      bad = 1;
      break;
    }
#else
  struct dirent* e;
  struct stat st;
  DIR* h = opendir(dir);
  if (!h) return 1;
  while (!bad && (e = readdir(h))) {
    const char* name = e->d_name;
    int is_dir;
#endif
    /* Dot files are the operating system's (.DS_Store, ._x), never the game's. */
    if (name[0] == '.') continue;
    if (snprintf(full, sizeof full, "%s/%s", dir, name) >= (int)sizeof full) {
      bad = 1;
      break;
    }
#ifndef _WIN32
    if (stat(full, &st)) {
      bad = 1;
      break;
    }
    is_dir = S_ISDIR(st.st_mode);
#endif
    bad = is_dir ? folder(w, full) : one_file(w, full);
#ifdef _WIN32
  } while (!bad && FindNextFileW(h, &e));
  FindClose(h);
#else
  }
  closedir(h);
#endif
  return bad;
}

int omc_fp_folder(const char* profile, const char* rules, const char* root, omc_fp_seen seen, void* ctx,
                  uint8_t out[32]) {
  walk w;
  int bad;
  w.fp = omc_fp_new(profile, rules), w.seen = seen, w.ctx = ctx, w.root = strlen(root) + 1;
  bad = !w.fp || folder(&w, root) || omc_fp_final(w.fp, out);
  omc_fp_free(w.fp);
  return bad;
}
