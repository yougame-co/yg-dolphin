/* Only completed OMC files are eligible. Leave unknown files, in-progress
 * journals and unacknowledged receipts alone. SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifdef _MSC_VER
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "evidence.h"
#include "omc/udp.h"

#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#define remove_dir _rmdir
#else
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#define remove_dir rmdir
#endif

typedef struct {
  char path[768];
  uint64_t age, bytes;
  int search, pending;
  uint64_t receipt;
} candidate;

typedef struct {
  candidate* items;
  size_t n, cap;
  uint64_t total;
} inventory;

static int regular(const char* path, uint64_t* size, uint64_t* stamp) {
#ifdef _WIN32
  WIN32_FILE_ATTRIBUTE_DATA a;
  if (!GetFileAttributesExA(path, GetFileExInfoStandard, &a) ||
      (a.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return 0;
  *size = ((uint64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow;
  *stamp = ((uint64_t)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
#else
  struct stat st;
  if (lstat(path, &st) || !S_ISREG(st.st_mode)) return 0;
  *size = (uint64_t)st.st_size;
  *stamp = (uint64_t)st.st_mtime;
#endif
  return 1;
}

static void add(inventory* inv, const char* path, int search) {
  candidate c = {0};
  char file[800];
  uint64_t size, stamp;
  c.search = search;
  strcpy(c.path, path);
  if (search) {
    if (!regular(path, &c.bytes, &c.age)) return;
  } else {
    snprintf(file, sizeof file, "%s/match.log", path);
    int complete = regular(file, &c.bytes, &c.age); /* journal is published last */
    if (complete) {
      snprintf(file, sizeof file, "%s/match.omr", path);
      if (regular(file, &size, &stamp)) c.bytes += size;
    }
    snprintf(file, sizeof file, "%s/match.receipt", path);
    if (regular(file, &size, &stamp)) {
      c.receipt = size;
      if (!complete) c.age = stamp;
      c.bytes += size;
      snprintf(file, sizeof file, "%s/match.uploaded", path);
      c.pending = !regular(file, &size, &stamp);
      if (!complete && c.pending) {
        inv->total += c.receipt; /* pending or still writing, never touch this seat */
        return;
      }
    } else if (!complete) return;
  }
  if (inv->n == inv->cap) {
    size_t cap = inv->cap ? inv->cap * 2 : 32;
    candidate* items = (candidate*)realloc(inv->items, cap * sizeof *items);
    if (!items) return;
    inv->items = items;
    inv->cap = cap;
  }
  inv->items[inv->n++] = c;
  inv->total += c.bytes;
}

static size_t hex_len(const char* s) { return strspn(s, "0123456789abcdef"); }

static void scan(inventory* inv, const char* folder, int seats) {
  char path[768];
  const char* name;
#ifdef _WIN32
  WIN32_FIND_DATAA data;
  HANDLE dir;
  snprintf(path, sizeof path, "%s/*", folder);
  dir = FindFirstFileA(path, &data);
  if (dir == INVALID_HANDLE_VALUE) return;
  do {
    name = data.cFileName;
#else
  struct dirent* ent;
  DIR* dir = opendir(folder);
  if (!dir) return;
  while ((ent = readdir(dir))) {
    name = ent->d_name;
#endif
    if (snprintf(path, sizeof path, "%s/%s", folder, name) >= (int)sizeof path) continue;
    if (seats) {
      const char* suffix = !strncmp(name, "host", 4) ? name+4 : !strncmp(name, "guest", 5) ? name+5 : NULL;
      if (!suffix || (*suffix && (*suffix != '-' || hex_len(suffix+1) != 32 || suffix[33]))) continue;
      if (omc_real_directory(path)) add(inv, path, 0);
    } else if (!strncmp(name, "search-", 7) && hex_len(name+7) == 32 && !strcmp(name+39, ".log")) {
      add(inv, path, 1);
    } else if (*name && strlen(name) <= 128 && hex_len(name) == strlen(name) && omc_real_directory(path)) {
      scan(inv, path, 1);
    }
#ifdef _WIN32
  } while (FindNextFileA(dir, &data));
  FindClose(dir);
#else
  }
  closedir(dir);
#endif
}

static int oldest(const void* a, const void* b) {
  const candidate *x = a, *y = b;
  return x->age < y->age ? -1 : x->age > y->age ? 1 : strcmp(x->path, y->path);
}

static void prune(inventory* inv, candidate* c) {
  char parent[768], file[800];
  uint64_t size, stamp;
  if (c->search) {
    if (!remove(c->path)) inv->total -= c->bytes;
    return;
  }
  strcpy(parent, c->path);
  *strrchr(parent, '/') = 0;
  if (!omc_real_directory(parent) || !omc_real_directory(c->path)) return;
  /* The void upload hook is not an acknowledgment. Only the uploader can
   * create match.uploaded after positive confirmation from its results log. */
  snprintf(file, sizeof file, "%s/match.receipt", c->path);
  if (!c->pending && regular(file, &size, &stamp)) {
    char marker[800];
    snprintf(marker, sizeof marker, "%s/match.uploaded", c->path);
    if (!regular(marker, &size, &stamp) || remove(file)) return;
    remove(marker);
  }
  snprintf(file, sizeof file, "%s/match.omr", c->path);
  if (regular(file, &size, &stamp) && remove(file)) return;
  snprintf(file, sizeof file, "%s/match.log", c->path);
  if (regular(file, &size, &stamp) && remove(file)) return;
  inv->total -= c->bytes - (c->pending ? c->receipt : 0);
  if (c->pending) return;
  remove_dir(c->path);
  remove_dir(parent);
}

static void sweep(const char* folder, uint64_t cap) {
  inventory inv = {0};
  size_t i;
  if (!omc_real_directory(folder)) return;
  scan(&inv, folder, 0);
  if (inv.n && inv.total > cap) {
    qsort(inv.items, inv.n, sizeof *inv.items, oldest);
    for (i = 0; i < inv.n && inv.total > cap; i++)
      if (omc_real_directory(folder)) prune(&inv, &inv.items[i]);
  }
  free(inv.items);
}

/* Concurrent seats share a tree. Serialize sweeps on the workers only. At
 * the default soft limit coalesce bursts (e.g. many failed handshakes). */
void omc_evidence_trim(const char* folder, uint64_t cap) {
  static char recent[544];
  static uint64_t last;
  uint64_t now;
#ifdef _WIN32
  static SRWLOCK mutex = SRWLOCK_INIT;
  AcquireSRWLockExclusive(&mutex);
#else
  static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_lock(&mutex);
#endif
  now = omc_now_us();
  if (cap != (UINT64_C(1) << 30) || strcmp(folder, recent) || now - last >= 60000000) {
    sweep(folder, cap);
    snprintf(recent, sizeof recent, "%s", folder);
    last = now;
  }
#ifdef _WIN32
  ReleaseSRWLockExclusive(&mutex);
#else
  pthread_mutex_unlock(&mutex);
#endif
}
