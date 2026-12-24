/* One journal per seat. Never reuse a name, even on replay of a ticket.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifdef _MSC_VER
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "evidence.h"
#include "crypto.h"
#include "launch.h"
#include "omc/hash.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#include <io.h>
#include <process.h>
#define make_dir(p) _mkdir(p)
#else
#include <unistd.h>
#include <pthread.h>
#define make_dir(p) mkdir(p, 0700)
#endif

#ifndef OMC_VERSION_TEXT
#define OMC_VERSION_TEXT "0.1.0"
#endif

static void hex(char* out, const uint8_t* bytes, size_t n) {
  static const char digits[] = "0123456789abcdef";
  while (n--) *out++ = digits[*bytes >> 4], *out++ = digits[*bytes++ & 15];
  *out = 0;
}

int omc_random_id(char out[33]) {
  uint8_t bytes[16];
  if (omc_random(bytes, sizeof bytes)) return 1;
  hex(out, bytes, sizeof bytes);
  return 0;
}

#ifdef OMC_EVIDENCE_TESTS
static int fault;
void omc_test_evidence_io(int mode) { fault = mode; }
#else
#define fault OMC_IO_NORMAL
#endif

static FILE* exclusive(const char* path) {
  FILE* f;
#ifdef _WIN32
  int fd = _open(path, _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
  if (fd < 0) return NULL;
  f = _fdopen(fd, "wb");
  if (!f) _close(fd);
#else
  int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  if (fd < 0) return NULL;
  f = fdopen(fd, "wb");
  if (!f) close(fd);
#endif
  if (!f) remove(path);
  return f;
}

#ifndef _WIN32
/* Persist the name as well as the contents. Also sync each new directory's
 * parent: a fresh Matches/id/seat hierarchy must survive the same outage. */
static int sync_parent(const char* path) {
  char* dir = strdup(path);
  char* slash;
  int fd, bad;
  if (!dir) return 1;
  slash = strrchr(dir, '/');
  if (slash == dir) dir[1] = 0;
  else if (slash) *slash = 0;
  fd = open(slash ? dir : ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  free(dir);
  if (fd < 0) return 1;
  bad = fsync(fd);
  return close(fd) || bad;
}
#endif

/* No check-then-rename race. POSIX rename replaces a winner, so publish with
 * link (atomic, same filesystem, fails on EEXIST) before dropping the temp name. */
static int publish(FILE* f, const char* tmp, const char* path, int journal, int replace) {
  int bad = ferror(f) || fflush(f);
#ifdef _WIN32
  if (!bad) bad = _commit(_fileno(f));
#else
  if (!bad) bad = fsync(fileno(f));
#endif
  if (fclose(f)) bad = 1;
  if (fault == OMC_IO_NO_LINK) bad = 1, errno = EPERM;
#ifdef _WIN32
  /* Win32 has no portable fsync(directory). _commit flushes the data and
   * MOVEFILE_WRITE_THROUGH requests synchronous publication. */
  if (!bad && MoveFileExA(tmp, path, MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0))) return 0;
#else
  if (!bad && replace && !rename(tmp, path)) return sync_parent(path);
  if (!bad && !replace && !link(tmp, path)) {
    unlink(tmp);
    return sync_parent(path);
  }
#endif
  if (!journal) remove(tmp); /* keep a failed journal for recovery */
  return 1;
}

static int save_file(const char* path, const void* bytes, size_t len, int replace) {
  FILE* f;
  char id[33], *tmp;
  size_t cap;
  int bad;
  if (!path || !*path || omc_random_id(id)) return 1;
  cap = strlen(path) + sizeof ".0123456789abcdef0123456789abcdef.tmp";
  if (!(tmp = (char*)malloc(cap))) return 1;
  snprintf(tmp, cap, "%s.%s.tmp", path, id);
  f = exclusive(tmp);
  if (!f) bad = 1;
  else if (fault == OMC_IO_FULL || fwrite(bytes, 1, len, f) != len) {
    if (fault == OMC_IO_FULL) errno = ENOSPC;
    fclose(f);
    remove(tmp);
    bad = 1;
  } else bad = publish(f, tmp, path, 0, replace);
  free(tmp);
  return bad;
}

int omc_save_exclusive(const char* path, const void* bytes, size_t len) {
  return save_file(path, bytes, len, 0);
}

int omc_save_replace(const char* path, const void* bytes, size_t len) {
  return save_file(path, bytes, len, 1);
}

/* Only local labels enter this line format. Never interpolate a packet or a ticket. */
static void label(char* out, size_t size, const char* value) {
  size_t n = 0;
  for (; value && *value && n + 1 < size; value++)
    out[n++] = *value > ' ' && *value <= '~' && *value != '=' ? *value : '_';
  out[n] = 0;
}

int omc_data_root(char out[512], const char* configured) {
  const char* base = NULL;
  const char* suffix = "";
  int n;
  if (configured && *configured) base = configured;
  else {
#ifdef _WIN32
    base = getenv("LOCALAPPDATA");
    suffix = "/omc";
    if (!base || !*base) base = getenv("USERPROFILE"), suffix = "/AppData/Local/omc";
#elif defined(__APPLE__)
    base = getenv("HOME");
    suffix = "/Library/Application Support/omc";
#else
    base = getenv("XDG_DATA_HOME");
    suffix = "/omc";
    if (!base || *base != '/') base = getenv("HOME"), suffix = "/.local/share/omc";
#endif
  }
  out[0] = 0;
  if (!base || !*base) return 1;
#ifndef _WIN32
  if ((!configured || !*configured) && *base != '/') return 1;
#endif
  n = snprintf(out, 512, "%s%s", base, suffix);
  if (n <= 0 || n >= 512) return out[0] = 0, 1;
  while (n > 1 && (out[n-1] == '/' || out[n-1] == '\\')) {
#ifdef _WIN32
    if (n == 3 && out[1] == ':') break; /* drive root */
#endif
    out[--n] = 0;
  }
  return 0;
}

void omc_evidence_configure(omc_evidence* e, const char* root, const char* ticket, const char* compat) {
  uint8_t bytes[64];
  size_t n;
  if (omc_data_root(e->root, root)) omc_data_root(e->root, NULL);
  e->ticket[0] = 0;
  if (!omc_hex(ticket, bytes, sizeof bytes, &n)) hex(e->ticket, bytes, n);
  label(e->compat, sizeof e->compat, compat);
}

/* Only real directories are admissible, even on EEXIST. Never descend into
 * a junction, directory symlink, or another kind of reparse point. */
int omc_real_directory(const char* path) {
#ifdef _WIN32
  DWORD a = GetFileAttributesA(path);
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) && !(a & FILE_ATTRIBUTE_REPARSE_POINT);
#else
  struct stat st;
  return !lstat(path, &st) && S_ISDIR(st.st_mode);
#endif
}

static int directory(const char* path) {
  if (make_dir(path)) return errno != EEXIST || !omc_real_directory(path);
#ifdef _WIN32
  return 0;
#else
  return sync_parent(path);
#endif
}

static int make_root(const char* root) {
  char copy[512], *slash;
  if (!*root) return 1;
  if (!directory(root)) return 0;
  if (errno != ENOENT) return 1;
  strcpy(copy, root);
  slash = strrchr(copy, '/');
  if (!slash || slash == copy) return 1;
  *slash = 0;
  return make_root(copy) || directory(root);
}

static int matches(char folder[544], const char* root) {
  if (make_root(root)) return 1;
  snprintf(folder, 544, "%s/Matches", root);
  return directory(folder);
}

static uint64_t limit(void) {
  const char* v = getenv("OMC_EVIDENCE_MAX_BYTES");
  if (v && *v && !v[strspn(v, "0123456789")]) {
    char* end;
    unsigned long long n;
    errno = 0;
    n = strtoull(v, &end, 10);
    if (!errno && !*end) return n;
  }
  return UINT64_C(1) << 30;
}

int omc_save_search_log(const char* root, const char* lines) {
  char base[512], folder[544], path[608], id[33];
  if (omc_random_id(id)) return 1;
  if ((omc_data_root(base, root) || matches(folder, base)) &&
      (omc_data_root(base, NULL) || matches(folder, base))) return 1;
  snprintf(path, sizeof path, "%s/search-%s.log", folder, id);
  if (omc_save_exclusive(path, lines, strlen(lines))) return 1;
  omc_evidence_trim(folder, limit());
  return 0;
}

/* A seat owns one bounded FIFO. Opening and finishing have dedicated storage
 * outside it. The lock only covers copying queue entries and state changes,
 * never formatting, compression, I/O or host callbacks. */
enum { JOURNAL_LINES = 64 };
typedef struct {
  char text[512]; /* empty for a stats snapshot */
  omc_stats stats;
  uint32_t compared;
  long long first_bad;
} entry;

struct omc_writer {
  omc_writer* next;
#ifdef _WIN32
  HANDLE thread;
  SRWLOCK lock;
  CONDITION_VARIABLE wake;
#else
  pthread_t thread;
  pthread_mutex_t lock;
  pthread_cond_t wake;
#endif
  unsigned head, count, dropped;
  entry queue[JOURNAL_LINES];
  int closing, finished;

  /* Immutable at launch. */
  char root[512], opening[1024];
  /* Published once under the lock at close. */
  omc_evidence end;
  omc_stats stats;
  omc_record* record;
  omc_key publisher;
  uint8_t* bytes;
  size_t len;
  int wanted_record;
  /* Worker-owned until finished. */
  FILE* log;
  char tmp[768], folder[544], match_dir[680];
  omc_saved saved;
};

#ifdef _WIN32
static void lock(omc_writer* w) { AcquireSRWLockExclusive(&w->lock); }
static void unlock(omc_writer* w) { ReleaseSRWLockExclusive(&w->lock); }
static void signal_writer(omc_writer* w) { WakeConditionVariable(&w->wake); }
static void await_entry(omc_writer* w) { SleepConditionVariableSRW(&w->wake, &w->lock, INFINITE, 0); }
#else
static void lock(omc_writer* w) { pthread_mutex_lock(&w->lock); }
static void unlock(omc_writer* w) { pthread_mutex_unlock(&w->lock); }
static void signal_writer(omc_writer* w) { pthread_cond_signal(&w->wake); }
static void await_entry(omc_writer* w) { pthread_cond_wait(&w->wake, &w->lock); }
#endif

static void enqueue(omc_writer* w, const entry* item) {
  lock(w);
  if (w->count == JOURNAL_LINES) {
    w->head = (w->head + 1) % JOURNAL_LINES;
    w->count--;
    w->dropped++;
  }
  w->queue[(w->head + w->count++) % JOURNAL_LINES] = *item;
  signal_writer(w);
  unlock(w);
}

void omc_evidence_line(omc_evidence* e, const char* line) {
  if (!e->writer || e->done) return;
  while (*line) {
    entry item = {0};
    size_t n = strcspn(line, "\n");
    if (line[n]) n++;
    if (n < sizeof item.text) {
      memcpy(item.text, line, n);
      enqueue(e->writer, &item);
    }
    line += n;
  }
}

void omc_evidence_peer(omc_evidence* e, const char* path, const char* address) {
  if (e->path && !strcmp(e->path, path) && !strcmp(e->address, address)) return;
  e->path = path;
  snprintf(e->address, sizeof e->address, "%s", address);
  if (e->begun && !e->done && ++e->paths <= 32) {
    char line[128];
    snprintf(line, sizeof line, "peer path=%s peer_addr=%s\n", path, e->address);
    omc_evidence_line(e, line);
  }
}

void omc_evidence_ready(omc_evidence* e, const uint8_t* match, const char* fingerprint, const char* group) {
  char line[512];
  if (match) hex(e->id, match, 16);
  else if (omc_random_id(e->id)) return;
  if (!fingerprint) fingerprint = "unknown";
  snprintf(line, sizeof line, "match match_id=%s compat_key=%s fingerprint=%s\n", e->id,
           e->compat[0] ? e->compat : group ? group : fingerprint, fingerprint);
  omc_evidence_line(e, line);
}

static void totals(FILE* f, const omc_stats* st, uint32_t compared, long long bad) {
  fprintf(f, "stats checks_equal=%u checks_total=%u first_mismatch=%lld rollbacks=%u max_depth=%u "
          "resim_frames=%u budget_overruns=%u delay_raises=%u effective_delay=%u "
          "pacing_corrections=%u pacing_held_us=%llu pacing_flips=%u pacing_samples=%u pacing_deadband=%u\n",
          st->checks_equal, compared, bad, st->rollbacks, st->longest_rollback, st->resim_frames,
          st->budget_overruns, st->delay_raises, st->effective_delay, st->pacing_corrections,
          (unsigned long long)st->pacing_held_us, st->pacing_flips, st->pacing_samples, st->pacing_deadband);
}

void omc_evidence_sample(omc_evidence* e, const omc_session* s) {
  if (e->writer && !e->done && e->samples < 24 && e->compared >= (e->samples + 1) * 20) {
    entry item = {0};
    e->samples++;
    item.stats.struct_size = sizeof item.stats;
    omc_get_stats(s, &item.stats);
    item.compared = e->compared;
    item.first_bad = e->mismatch ? (long long)e->first_bad : -1LL;
    enqueue(e->writer, &item);
  }
}

static int open_log(omc_writer* w, const char* root) {
  char id[33];
  if (matches(w->folder, root) || omc_random_id(id)) return 1;
  snprintf(w->tmp, sizeof w->tmp, "%s/%s.tmp", w->folder, id);
  w->log = exclusive(w->tmp);
  return !w->log;
}

static int seat_dir(omc_writer* w) {
  omc_evidence* e = &w->end;
  char id[33];
  char* folder = w->match_dir;
  const char* seat = e->host ? "host" : "guest";
  const char* key = e->ticket[0] ? e->ticket : e->id;
  if (!*key || !omc_real_directory(w->folder)) return 1;
  snprintf(folder, sizeof w->match_dir, "%s/%s", w->folder, key);
  if (directory(folder)) return 1;
  snprintf(w->saved.dir, sizeof w->saved.dir, "%s/%s", folder, seat);
  if (make_dir(w->saved.dir)) {
    if (errno != EEXIST || !omc_real_directory(w->saved.dir) || omc_random_id(id)) return 1;
    snprintf(w->saved.dir, sizeof w->saved.dir, "%s/%s-%s", folder, seat, id);
    if (make_dir(w->saved.dir)) return 1;
  }
#ifndef _WIN32
  if (sync_parent(w->saved.dir)) return 1;
#endif
  return 0;
}

static int safe_seat(const omc_writer* w) {
  return omc_real_directory(w->folder) && omc_real_directory(w->match_dir) && omc_real_directory(w->saved.dir);
}

/* Share the exact evidence bytes with the native replay scanner. A separate atomic
 * file survives evidence retention and has one link, as the scanner requires. */
static int save_record(omc_writer* w, const char* file) {
  omc_result result;
  char folder[544], path[608], id[33];
  uint8_t* bytes;
  size_t len;
  int bad;
  if (omc_record_save(w->record, &bytes, &len)) return 1;
  bad = omc_save_exclusive(file, bytes, len);
  w->saved.saved_record = !bad;
  if (!bad && w->end.export_replays && !omc_record_result(w->record, &result)) {
    snprintf(folder, sizeof folder, "%s/Replays", w->root);
    int export_failed = !omc_real_directory(w->root) || directory(folder) || omc_random_id(id);
    if (!export_failed) {
      snprintf(path, sizeof path, "%s/%s.omr", folder, id);
      export_failed = omc_save_exclusive(path, bytes, len);
    }
    if (export_failed) fputs("warning replay-export=storage\n", w->log);
  }
  omc_free(bytes);
  return bad;
}

static int publish_archive(omc_writer* w) {
  int status;
  if (!w->end.publisher) return OMC_ARCHIVE_SKIPPED;
  status = omc_archive_publish(&w->end.archive, w->record, w->bytes, w->len, &w->publisher);
  crypto_wipe(&w->publisher, sizeof w->publisher);
  w->end.publisher = NULL;
  return status;
}

static void finish(omc_writer* w) {
  static const char* const kinds[] = {"none", "complete", "one-sided", "void", "unfinished"};
  omc_saved* out = &w->saved;
  omc_evidence* e = &w->end;
  char file[800];
  int usable = w->log && !seat_dir(w) && safe_seat(w);
  int archive = OMC_ARCHIVE_SKIPPED;
  out->dropped = w->dropped;
  if (w->bytes) {
    if (usable) {
      snprintf(file, sizeof file, "%s/match.receipt", out->dir);
      out->saved_receipt = !omc_save_exclusive(file, w->bytes, w->len);
    }
    /* Receipt ack (including a negative ack) releases the upload immediately.
     * Never wait for compression, the final journal, or retention. */
    if (e->upload) e->upload(e->ctx, w->bytes, w->len);
  }
  if (usable && w->record && safe_seat(w)) {
    snprintf(file, sizeof file, "%s/match.omr", out->dir);
    out->failed = save_record(w, file);
  }
  out->failed |= !usable || (w->len && !out->saved_receipt) || (w->wanted_record && !out->saved_record);
  /* Find's handoff only queues a copy. Record its actual outcome before sealing
   * match.log. Custom transports can block and still run after the local save. */
  if (e->queue_declaration) archive = publish_archive(w);
  if (w->log) {
    if (e->paths > 32) fprintf(w->log, "peer path=%s peer_addr=%s\n", e->path, e->address);
    if (ferror(w->log)) out->failed = 1;
    if (out->failed) fputs("warning evidence-error=storage\n", w->log);
    if (out->dropped) fprintf(w->log, "journal dropped=%u\n", out->dropped);
    totals(w->log, &w->stats, e->compared, e->mismatch ? (long long)e->first_bad : -1LL);
    fprintf(w->log, "HELLO: %s\ncheckpoints: %u compared, %u equal\n",
            e->hello ? e->hello : "incomplete", e->compared, w->stats.checks_equal);
    if (!e->publisher)
      fprintf(w->log, "replay archive: %s\n", archive == OMC_ARCHIVE_PENDING ? "PENDING (queued)" :
              archive == OMC_ARCHIVED ? "ARCHIVED" : archive == OMC_ARCHIVE_FAILED ? "FAILED" : "SKIPPED");
    fprintf(w->log, "end reason=%s peer_reported=%d peer_reason=%s frame0=%s signed_result=%s "
            "receipt_saved=%d record_saved=%d path_changes=%u\n",
            e->reason ? e->reason : "closed", e->peer_end, e->peer_reason ? e->peer_reason : "none",
            e->agreement > 0 ? "equal" : e->agreement < 0 ? "mismatch" : "unknown",
            e->kind ? kinds[e->kind] : "none", out->saved_receipt, out->saved_record, e->paths);
    snprintf(file, sizeof file, "%s/match.log", out->dir);
    if (usable && safe_seat(w)) out->saved_log = !publish(w->log, w->tmp, file, 1, 0);
    else fclose(w->log); /* partial journal, including the warning */
  }
  if (!out->saved_log) out->failed = 1;
  if (out->failed) fprintf(stderr, "omc: could not save all local match evidence\n");
  if (out->saved_log) omc_evidence_trim(w->folder, limit());
}

#ifdef _WIN32
static unsigned __stdcall writer_main(void* arg) {
#else
static void* writer_main(void* arg) {
#endif
  omc_writer* w = (omc_writer*)arg;
  char fallback[512];
  if (open_log(w, w->root) && !omc_data_root(fallback, NULL) && strcmp(fallback, w->root))
    open_log(w, fallback);
  if (w->log) fputs(w->opening, w->log), fflush(w->log);
  for (;;) {
    entry item;
    lock(w);
    while ((!w->count || fault == OMC_IO_PAUSE) && !w->closing) await_entry(w);
    if (!w->count) {
      unlock(w);
      break;
    }
    item = w->queue[w->head];
    w->head = (w->head + 1) % JOURNAL_LINES;
    w->count--;
    unlock(w);
    if (!w->log) continue;
    if (*item.text) fputs(item.text, w->log);
    else totals(w->log, &item.stats, item.compared, item.first_bad);
    fflush(w->log);
  }
  finish(w);
  /* A local save failure never changes the result. Both the file projection and
   * networking stay off the simulation thread. The transport handles retries. */
  publish_archive(w);
  omc_record_free(w->record);
  free(w->bytes);
  lock(w);
  w->finished = 1;
  unlock(w);
  return 0;
}

void omc_evidence_begin(omc_evidence* e, const char* build, const char* release, const uint8_t* fp) {
  char name[128], key[65] = "unknown";
  omc_writer* w = (omc_writer*)calloc(1, sizeof *w);
  e->begun = 1;
  if (!w) return;
  strcpy(w->root, e->root);
  label(name, sizeof name, build);
  if (fp) hex(key, fp, 32);
  snprintf(w->opening, sizeof w->opening,
           "open seat=%s version=%.96s build=%s engine_release=%s compat_key=%s ticket_id=%s\n"
           "peer path=%s peer_addr=%s\n",
           e->host ? "host" : "guest", OMC_VERSION_TEXT, name, *release ? release : "unknown",
           e->compat[0] ? e->compat : key, e->ticket[0] ? e->ticket : "none",
           e->path ? e->path : "unknown", e->address[0] ? e->address : "unknown");
#ifdef _WIN32
  InitializeSRWLock(&w->lock);
  InitializeConditionVariable(&w->wake);
  w->thread = (HANDLE)_beginthreadex(NULL, 0, writer_main, w, 0, NULL);
  if (!w->thread) { free(w); return; }
#else
  if (pthread_mutex_init(&w->lock, NULL)) { free(w); return; }
  if (pthread_cond_init(&w->wake, NULL)) { pthread_mutex_destroy(&w->lock); free(w); return; }
  if (pthread_create(&w->thread, NULL, writer_main, w)) {
    pthread_cond_destroy(&w->wake);
    pthread_mutex_destroy(&w->lock);
    free(w);
    return;
  }
#endif
  e->writer = w;
}

void omc_evidence_save(omc_evidence* e, omc_session* s, const omc_stats* st) {
  omc_writer* w = e->writer;
  omc_record* r = omc_session_record(s);
  size_t n;
  const uint8_t* bytes = omc_session_receipt(s, &n);
  if (!e->id[0]) omc_evidence_ready(e, NULL, r ? omc_record_get(r, "fingerprint") : NULL, NULL);
  e->done = 1;
  if (bytes && (!w || !(w->bytes = (uint8_t*)malloc(n)))) {
    /* Even resource exhaustion must not discard a signed result. */
    if (!e->test_end && e->upload) e->upload(e->ctx, bytes, n);
  }
  if (!w) return;
  if (w->bytes) memcpy(w->bytes, bytes, n);
  w->len = n;
  w->end = *e;
  w->end.publisher = NULL;
  if (e->test_end) w->end.upload = NULL;
  else if (e->publisher && w->bytes && e->kind == OMC_COMPLETE) {
    w->publisher = *e->publisher;
    w->end.publisher = &w->publisher;
  }
  w->stats = *st;
  w->wanted_record = r != NULL;
  if (r) w->record = omc_record_snapshot(r);
  lock(w);
  w->closing = 1;
  signal_writer(w);
  unlock(w);
}

void omc_evidence_retire(omc_evidence* e, omc_writer** list) {
  if (!e->writer) return;
  e->writer->next = *list;
  *list = e->writer;
  e->writer = NULL;
}

int omc_evidence_collect(omc_writer** list, omc_saved* saved, int wait) {
  omc_writer* w;
  while ((w = *list)) {
    int finished;
    lock(w);
    finished = w->finished;
    unlock(w);
    if (finished || wait) break;
    list = &w->next;
  }
  if (!w) return 0;
#ifdef _WIN32
  if (WaitForSingleObject(w->thread, wait ? INFINITE : 0) != WAIT_OBJECT_0) return 0;
  CloseHandle(w->thread);
#else
  if (wait) pthread_join(w->thread, NULL);
  else pthread_detach(w->thread); /* finished and unlocked, no further accesses */
  pthread_cond_destroy(&w->wake);
  pthread_mutex_destroy(&w->lock);
#endif
  if (saved) *saved = w->saved;
  *list = w->next;
  free(w);
  return 1;
}
