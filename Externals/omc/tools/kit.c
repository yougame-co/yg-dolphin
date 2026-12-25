/* The conformance kit. It runs a build through its adapter (docs/HARNESS.md), never links it.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <direct.h>
#include <windows.h>
#define make_dir(p) _mkdir(p)
#else
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#define make_dir(p) mkdir(p, 0777)
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "omc/brawl_pplus0.h"
#include "omc/fingerprint.h"
#include "omc/hash.h"
#include "omc/playback.h"
#include "omc/udp.h"

#define SKIP 77
static const char *adapter, *dir = "omc-kit";
static int passed, failures, skipped;

static void say(const char* test, const char* what, int result, const char* detail) {
  if (result == SKIP) skipped++;
  else if (result) failures++;
  else passed++;
  printf("%-4s %-22s %s%s%s\n", test, what, result == SKIP ? "skipped" : result ? "FAIL" : "pass",
         *detail ? ": " : "", detail);
  fflush(stdout);
}

/* ---- the adapter's process, with everything it starts ---- */

#define RUNNING (-1)
#define NOT_STARTED (-2)
#define KILLED (-3)

#ifdef _WIN32
typedef struct {
  HANDLE process, job;
} child;

static child start(const char* args) {
  size_t n = strlen(adapter) + strlen(args) + strlen(dir) + 64;
  char* cmd = (char*)malloc(n);
  child c = {0};
  STARTUPINFOA si = {0};
  PROCESS_INFORMATION pi;
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim = {0};
  if (!cmd) return c;
  si.cb = sizeof si;
  snprintf(cmd, n, "cmd.exe /d /s /c \"\"%s\" %s >>\"%s/adapter.log\" 2>&1\"", adapter, args, dir);
  c.job = CreateJobObjectA(NULL, NULL);
  lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  SetInformationJobObject(c.job, JobObjectExtendedLimitInformation, &lim, sizeof lim);
  if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
    AssignProcessToJobObject(c.job, pi.hProcess);
    ResumeThread(pi.hThread), CloseHandle(pi.hThread);
    c.process = pi.hProcess;
  }
  free(cmd);
  return c;
}
static int status(child* c) {
  DWORD r;
  if (!c->process) return NOT_STARTED;
  if (WaitForSingleObject(c->process, 0) != WAIT_OBJECT_0) return RUNNING;
  return GetExitCodeProcess(c->process, &r) && r < 256 ? (int)r : 1; /* a crash is a huge one */
}
static void end(child* c) {
  if (c->job) CloseHandle(c->job);
  if (c->process) CloseHandle(c->process);
}
static void nap(void) { Sleep(10); }
#else
typedef struct {
  pid_t pid;
  int done, result;
} child;

static volatile pid_t running;
static void stop(int sig) { /* Ctrl-C must not leave a game behind */
  if (running > 0) kill(-running, SIGKILL);
  _exit(128 + sig);
}

static child start(const char* args) {
  size_t n = strlen(adapter) + strlen(args) + strlen(dir) + 64;
  char* cmd = (char*)malloc(n);
  child c = {0};
  if (!cmd) return c;
  signal(SIGINT, stop), signal(SIGTERM, stop);
  snprintf(cmd, n, "exec \"%s\" %s >>\"%s/adapter.log\" 2>&1", adapter, args, dir);
  c.pid = fork();
  if (!c.pid) {
    setpgid(0, 0);
    execl("/bin/sh", "sh", "-c", cmd, (char*)NULL);
    _exit(127);
  }
  if (c.pid > 0) setpgid(c.pid, c.pid);
  running = c.pid;
  free(cmd);
  return c;
}
static int status(child* c) {
  int r;
  if (c->pid <= 0) return NOT_STARTED;
  if (!c->done && waitpid(c->pid, &r, WNOHANG) == c->pid)
    c->done = 1, c->result = WIFEXITED(r) ? WEXITSTATUS(r) : 1;
  return c->done ? c->result : RUNNING;
}
static void end(child* c) {
  if (c->pid <= 0) return;
  kill(-c->pid, SIGKILL);
  if (!c->done) waitpid(c->pid, NULL, 0);
  running = 0;
}
static void nap(void) {
  struct timespec t = {0, 10000000};
  nanosleep(&t, NULL);
}
#endif

/* Its exit code, however it ends. */
static int finish(child c, uint64_t seconds) {
  uint64_t until = omc_now_us() + seconds * 1000000;
  int r;
  while ((r = status(&c)) == RUNNING && omc_now_us() < until) nap();
  end(&c);
  return r == RUNNING ? KILLED : r;
}
static const char* ending(int r, char b[64]) {
  if (r == KILLED) return "the adapter hung and was stopped";
  if (r == NOT_STARTED) return "the adapter didn't start";
  snprintf(b, 64, "the adapter exited with %d", r);
  return b;
}

/* ---- C2 start, C3 replay ---- */

/* The start normalizer copies the recorded start values over the build's own, so a start that was built
 * differently still compares equal. A build that puts its own setup in its record gets them listed. */
static void own_start(const omc_record* a, const omc_record* b) {
  size_t na, nb;
  const uint8_t *pa = omc_record_setup(a, &na), *pb = omc_record_setup(b, &nb);
  omc_bpp0_setup *x = (omc_bpp0_setup*)malloc(sizeof *x), *y = (omc_bpp0_setup*)malloc(sizeof *y);
  uint32_t i, j, same = 0, other = 0;
  if (pa && pb && x && y && !omc_bpp0_setup_decode(x, pa, na) && !omc_bpp0_setup_decode(y, pb, nb)) {
    for (i = 0; i < x->n_start; i++) {
      for (j = 0; j < y->n_start && strcmp(x->start[i].name, y->start[j].name); j++) {
      }
      if (j == y->n_start) continue;
      if (x->start[i].value == y->start[j].value) same++;
      else if (other++ < 20)
        printf("     own %s: %08x, recorded %08x\n", x->start[i].name, y->start[j].value, x->start[i].value);
    }
    if (same + other) printf("     own start values: %u equal, %u different\n", same, other);
  }
  free(x), free(y);
}

/* One start of the adapter replays every record into dir/replay<base + i>.omr; returns finish()'s code. */
static int run_replays(char** in, int n, int base) {
  size_t cap = 64, len;
  uint64_t seconds = 600;
  int i, r;
  char *args, out[1024];
  for (i = 0; i < n; i++) cap += strlen(in[i]) + strlen(dir) + 64;
  args = (char*)malloc(cap);
  if (!args) return 1;
  len = (size_t)snprintf(args, cap, "replay");
  for (i = 0; i < n; i++) {
    omc_record* a = omc_record_load_file(in[i]);
    uint32_t first, frames = 0;
    if (a) omc_record_inputs(a, &first, &frames, NULL, NULL, NULL);
    seconds += frames / 20; /* three times as long as it took to play */
    omc_record_free(a);
    snprintf(out, sizeof out, "%s/replay%d.omr", dir, base + i);
    remove(out); /* an old one must not count */
    snprintf(out, sizeof out, "%s/replay%d.omr.files", dir, base + i);
    remove(out);
    snprintf(out, sizeof out, "%s/replay%d.omr.skip", dir, base + i);
    remove(out);
    snprintf(out, sizeof out, "%s/replay%d.omr", dir, base + i);
    len += (size_t)snprintf(args + len, cap - len, " \"%s\" \"%s\"", in[i], out);
  }
  r = finish(start(args), seconds);
  free(args);
  return r;
}

static void replays(char** in, int n) {
  int i, r = run_replays(in, n, 0);
  char b64[64], out[1024];
  for (i = 0; i < n; i++) {
    omc_record *a = omc_record_load_file(in[i]), *b;
    char why[512] = "";
    const char* name = strrchr(in[i], '/') ? strrchr(in[i], '/') + 1 : in[i];
    omc_compare c;
    uint64_t l1;
    uint32_t want;
    snprintf(out, sizeof out, "%s/replay%d.omr", dir, i);
    b = omc_record_load_file(out);
    if (r || !a || !b) {
      if (r != SKIP) snprintf(why, sizeof why, "%s", !a ? "unreadable" : r ? ending(r, b64) : "no record came back");
      say("C2", name, r == SKIP ? SKIP : 1, why), say("C3", name, r == SKIP ? SKIP : 1, why);
    } else {
      omc_record_compare(a, b, &c);
      if (omc_record_start_l1(a, &l1)) say("C2", name, SKIP, "no start L1 in the record");
      else say("C2", name, c.start_l1 != 0, c.start_l1 < 0 ? "no start L1 came back" : c.start_l1 ? "start differs" : "");
      own_start(a, b);
      want = omc_record_hash_count(a);
      if (c.proof_mismatch)
        snprintf(why, sizeof why, "first different value: frame %u, %s", c.first_bad_proof,
                 c.first_bad_column);
      else if (c.hash_mismatch)
        snprintf(why, sizeof why, "differs by frame %u", c.first_bad_hash);
      else
        snprintf(why, sizeof why, "%u of %u checkpoints", c.compared_hashes, want);
      if (!want) say("C3", name, SKIP, "no checkpoints in the record");
      else say("C3", name, c.proof_mismatch || c.hash_mismatch || c.compared_hashes != want, why);
    }
    omc_record_free(a), omc_record_free(b);
  }
}

/* ---- C4 net play ---- */

typedef struct {
  const char* name;
  uint32_t one_way_us, jitter_us, loss; /* loss per 1000, each way */
} net;

typedef struct {
  uint64_t at;
  size_t len;
  int in;
  uint8_t b[OMC_PACKET];
} flying;

static flying air[2048];
static int n_air;
static uint32_t rnd = 5;
static const net* weather;

static uint32_t roll(uint32_t n) {
  rnd = rnd * 1664525u + 1013904223u;
  return (rnd >> 8) % n;
}
static void fly(int in, const void* p, size_t len) {
  flying* f = &air[n_air];
  if (n_air == 2048 || roll(1000) < weather->loss) return;
  f->at = omc_now_us() + weather->one_way_us + (weather->jitter_us ? roll(weather->jitter_us) : 0);
  f->in = in, f->len = len;
  memcpy(f->b, p, len);
  n_air++;
}
static void to_air(void* ctx, const void* p, size_t len) {
  (void)ctx;
  fly(0, p, len);
}

/* The first `frames` frames of a record, ending on a checkpoint. */
static omc_record* cut(const omc_record* a, uint32_t frames, uint32_t* last) {
  static const char* const keys[] = {"contract", "profile", "mode", "build", "fingerprint"};
  omc_record* b = omc_record_new();
  uint8_t ports[OMC_MAX_PORTS];
  const uint8_t* setup;
  uint32_t first, n, i, f;
  uint16_t bytes;
  uint64_t l1;
  size_t len;
  int np;
  if (!b || omc_record_inputs(a, &first, &n, ports, &np, &bytes)) return b;
  for (i = 0; i < 5; i++)
    if (omc_record_get(a, keys[i])) omc_record_set(b, keys[i], omc_record_get(a, keys[i]));
  setup = omc_record_setup(a, &len);
  omc_record_set_setup(b, setup, len);
  if (!omc_record_start_l1(a, &l1)) omc_record_set_start_l1(b, l1);
  *last = 0;
  for (i = 0; !omc_record_hash_at(a, i, &f, &l1) && f < first + n && (!*last || f < first + frames); i++)
    omc_record_add_hash(b, f, l1), *last = f;
  omc_record_input_format(b, first, ports, np, bytes);
  for (f = first; f <= *last; f++) omc_record_add_input(b, f, omc_record_input(a, f));
  return b;
}

/* Matches a build must refuse: the kit plays a host that breaks the contract. */
enum { HONEST, NONSENSE, PORTS, STOCKS, NEVER, CHANGED, AGAIN, STALL, UNCLEAN, TRICKS };
static const char* const trick_name[] = {"", "refuses nonsense", "refuses wrong ports", "refuses 99 stocks",
                                         "refuses a late start", "refuses a swap", "refuses a 2nd setup",
                                         "leaves a stall", "cleans a bad pad"};

/* The record's setup, with something in it that isn't allowed. */
static const uint8_t* bad_setup(const omc_record* g, int trick, size_t* len) {
  static uint8_t out[OMC_BPP0_MAX_SETUP];
  const uint8_t* setup = omc_record_setup(g, len);
  omc_bpp0_setup* s = (omc_bpp0_setup*)malloc(sizeof *s);
  int k;
  if (*len > sizeof out) *len = sizeof out;
  memcpy(out, setup, *len);
  if (trick == NONSENSE) {
    *len = 64, memset(out, 0xFF, 64);
  } else if (s && !omc_bpp0_setup_decode(s, setup, *len)) {
    for (k = 0; k < 4 && trick != NEVER; k++)
      if (!s->ports[k].state) s->ports[k].stocks = 99;
    if (trick == NEVER) s->start_frame = 0x7FFFFFFF;
    *len = omc_bpp0_setup_encode(s, out, sizeof out);
  } else {
    out[*len - 1] ^= 1;
  }
  free(s);
  return out;
}

int omc_session_rogue_setup(omc_session*);

/* The record's pad with a controller type, an error and floats no GameCube controller gives. */
static const uint8_t* dirty(const uint8_t* pad) {
  static uint8_t b[OMC_BPP0_PAD_BYTES];
  memcpy(b, pad, sizeof b);
  memset(b + 0x18, 0x3F, 0x18), b[0x38] = 0x55, b[0x3F] = 1;
  return b;
}

static int nibble(char c) { return c > '9' ? (c | 32) - 'a' + 10 : c - '0'; }

/* The adapter plays the last occupied port. Supply all the others in recording order. With a trick, the build passes
 * by leaving. */
static void net_play(const omc_record* g, const char* in, uint32_t last, const net* w, int trick) {
  const char* name = trick ? trick_name[trick] : w->name;
  uint8_t ports[OMC_MAX_PORTS], fp[32] = {0}, own = 0, guest;
  const char *hex = omc_record_get(g, "fingerprint"), *mode = omc_record_get(g, "mode");
  char code[OMC_CODE], args[2048], why[256] = "never connected", out[1024], b64[64];
  uint32_t first, n_frames, i, f0 = 0, f1 = 0;
  uint16_t bytes;
  uint64_t l1 = 0, next, began, ended = 0, heard = 0, tricked = 0;
  size_t len;
  omc_config c = {sizeof c};
  omc_session* s;
  omc_key player;
  omc_identity me;
  omc_peer_info who;
  omc_stats st = {sizeof st};
  omc_udp* udp = omc_udp_host(0, NULL, code);
  child game;
  omc_record* back;
  int np, n, done = 0, result = 1, connected = 0, picked = 0, sent = 0;
  uint64_t connected_at = 0;
  weather = w, n_air = 0;
  omc_record_inputs(g, &first, &n_frames, ports, &np, &bytes);
  guest = ports[np - 1];
  for (i = 0; i + 1 < (uint32_t)np; i++) own |= (uint8_t)(1u << ports[i]);
  omc_record_hash_at(g, 0, &f0, &l1), f1 = f0;
  omc_record_hash_at(g, 1, &f1, &l1);
  for (i = 0; hex && strlen(hex) == 64 && i < 32; i++)
    fp[i] = (uint8_t)(nibble(hex[i * 2]) << 4 | nibble(hex[i * 2 + 1]));
  c.host = 1, c.secret = omc_udp_secret(udp), c.secret_len = OMC_SECRET;
  c.profile = omc_record_get(g, "profile"), c.build = "conformance kit", c.input_bytes = bytes;
  c.first_frame = first, c.hash_every = f1 > f0 ? f1 - f0 : 30, c.frame_us = 16683;
  c.max_prediction = 10, c.send = to_air;
  /* Ask for a signed result. A build that doesn't sign plays the same match. */
  c.unix_time = (uint64_t)time(NULL);
  if (c.profile && !omc_identity_new(&me, NULL)) {
    for (i = 0; i + 1 < (uint32_t)np; i++) {
      if (omc_key_new(&player) ||
          omc_seat_sign(&me.seats[i], &player, c.profile, me.session.id, (uint8_t)i, c.unix_time + 3600))
        break;
      me.n_seats++;
    }
    if (me.n_seats == np - 1) c.me = &me;
  }
  s = udp ? omc_session_new(&c) : NULL;
  if (!s || !mode || omc_offer_mode(s, mode, fp)) {
    say("C4", name, 1, "the record lacks a profile or mode");
    omc_session_free(s), omc_udp_free(udp);
    return;
  }
  snprintf(out, sizeof out, "%s/net.omr", dir);
  snprintf(args, sizeof args, "join %s \"%s\" %d \"%s\"", code, in, guest, out);
  remove(out);
  game = start(args);
  next = began = omc_now_us();
  while (!done) {
    const omc_event* e;
    uint8_t b[OMC_PACKET];
    uint64_t now = omc_now_us();
    int k;
    len = omc_udp_read(udp, b, next > now ? 1000 : 0);
    if (len) omc_udp_accept(udp), fly(1, b, len), heard = omc_now_us();
    now = omc_now_us();
    for (k = 0; k < n_air; k++)
      if (air[k].at <= now) {
        flying p = air[k];
        air[k--] = air[--n_air];
        if (p.in) omc_receive(s, p.b, p.len, now);
        else omc_udp_send(udp, p.b, p.len);
      }
    if (now < next) continue;
    next += c.frame_us;
    omc_get_stats(s, &st);
    if (st.frame && omc_record_input(g, st.frame) && (trick != STALL || !tricked))
      for (i = 0; i + 1 < (uint32_t)np; i++) {
        const uint8_t* pad = omc_record_input(g, st.frame) + (size_t)i * bytes;
        omc_add_input(s, ports[i], trick == UNCLEAN && st.frame > first + 60 ? dirty(pad) : pad);
      }
    for (e = omc_update(s, now, &n); n--; e++) switch (e->type) {
        case OMC_CONNECTED:
          connected = 1, connected_at = now;
          snprintf(why, sizeof why, "the match never ended");
          break;
        case OMC_PROPOSAL: picked = 1; break;
        case OMC_SETUP:
          omc_record_start_l1(g, &l1);
          if (trick == CHANGED) {
            const uint8_t* setup = bad_setup(g, trick, &len);
            omc_barrier(s, setup, len), tricked = now;
          } else {
            omc_barrier(s, e->data, e->len);
          }
          omc_ready(s, l1);
          break;
        case OMC_ADVANCE:
          for (i = 0; !omc_record_hash_at(g, i, &f0, &l1) && f0 < e->frame; i++) {
          }
          if (f0 == e->frame) omc_add_hash(s, f0, l1);
          if (trick >= AGAIN && trick != UNCLEAN && !tricked && e->frame >= first + 60) {
            tricked = now;
            if (trick == AGAIN) omc_session_rogue_setup(s);
          }
          if (e->frame == last) {
            omc_result r = {0};
            r.final_frame = last, r.final_l1 = l1;
            omc_finish(s, &r);
          }
          break;
        case OMC_RESULT:
          done = 1, result = trick != HONEST;
          if (trick == UNCLEAN) snprintf(why, sizeof why, "its game got the bad pad");
          else snprintf(why, sizeof why, "%u rollbacks, %u waits", st.rollbacks, st.waits);
          if (!trick && !omc_peer(s, &who) && who.identity) {
            omc_receipt r;
            const void* p = omc_session_receipt(s, &len);
            if (p && !omc_receipt_read(&r, p, len) && r.kind == OMC_COMPLETE) strcat(why, ", signed");
            else result = 1, snprintf(why, sizeof why, "what it signed is wrong");
          }
          break;
        case OMC_DESYNC:
          done = 1;
          /* Cleaned, the pads are the record's again: the match is the same, only the inputs aren't. */
          if (trick == UNCLEAN && e->frame == last && e->mine == e->theirs) result = 0, why[0] = 0;
          else if (e->frame == first) snprintf(why, sizeof why, "the start differs");
          else snprintf(why, sizeof why, "desync at frame %u", e->frame);
          break;
        case OMC_REJECTED:
        case OMC_LEFT:
          done = 1;
          snprintf(why, sizeof why, "%s: %s", e->type == OMC_LEFT ? "it left" : "can't play together", e->text);
          /* It must say so, not just go silent. */
          if (tricked && e->type == OMC_LEFT && (trick == STALL || strcmp(e->text, "timeout")))
            result = omc_now_us() - heard > 5000000;
          break;
        default: break;
      }
    /* The setup goes out as a live host sends it: once the guest's picks arrive (its PROPOSAL; a module may
     * take a setup only after its select screen), or 3 s after connecting for a build that proposes nothing. */
    if (connected && !sent && (picked || now - connected_at >= 3000000)) {
      int early = trick && trick < CHANGED && trick != PORTS, free_port = 0;
      const uint8_t* setup = early ? bad_setup(g, trick, &len) : omc_record_setup(g, &len);
      while (free_port < OMC_MAX_PORTS && ((own >> free_port & 1) || free_port == guest)) free_port++;
      if (free_port == OMC_MAX_PORTS) free_port = ports[0];
      if (trick && trick < CHANGED) tricked = now;
      omc_setup(s, setup, len, own, (uint8_t)(1 << (trick == PORTS ? free_port : guest)));
      sent = 1;
    }
    if (!ended && status(&game) != RUNNING) ended = now;
    if (ended && now - ended > 1000000) { /* its last packets have arrived by now */
      if (!done) snprintf(why, sizeof why, connected ? "the adapter exited during the match" : "the adapter exited");
      done = 1;
    }
    if (tricked && now - tricked > 30000000) snprintf(why, sizeof why, "it stayed for 30 seconds"), done = 1;
    if (now - began > (connected ? 600 : 300) * 1000000ull + last * 34000ull) done = 1;
  }
  for (n = 0; n < 60; n++) { /* the other side still needs our last messages */
    uint8_t b[OMC_PACKET];
    int k, ignored;
    while ((len = omc_udp_read(udp, b, 0))) omc_receive(s, b, len, omc_now_us());
    omc_update(s, omc_now_us(), &ignored);
    for (k = 0; k < n_air; k++)
      if (!air[k].in) omc_udp_send(udp, air[k].b, air[k].len);
    n_air = 0;
    omc_udp_read(udp, b, 16000);
  }
  n = finish(game, 30);
  back = omc_record_load_file(out);
  if (!connected && n == SKIP) result = SKIP, why[0] = 0;
  else if (trick) result |= n == KILLED || n == NOT_STARTED;
  else if (!result && n) result = 1, snprintf(why, sizeof why, "finished, but %s", ending(n, b64));
  else if (!result && !back) result = 1, snprintf(why, sizeof why, "finished, but no record came back");
  else if (!result) {
    omc_compare k;
    uint32_t want = omc_record_hash_count(g);
    omc_record_compare(g, back, &k);
    if (k.start_l1 == 1 || k.hash_mismatch || k.compared_hashes != want)
      result = 1, snprintf(why, sizeof why, "its record has %u of %u checkpoints right", k.compared_hashes, want);
  }
  omc_record_free(back);
  say("C4", name, result, why);
  omc_session_free(s), omc_udp_free(udp);
}

/* ---- C8 fingerprint ---- */

static int put_file(const char* root, const char* path, const char* text) {
  char p[1200], *q;
  FILE* f;
  snprintf(p, sizeof p, "%s/%s", root, path);
  for (q = p + strlen(root); *q; q++)
    if (*q == '/') *q = 0, make_dir(p), *q = '/';
  f = fopen(p, "wb");
  if (!f) return 1;
  fputs(text, f);
  return fclose(f);
}

static void fingerprints(const char* profile) {
  static const char* const name[] = {"as is", "skin changed", "move changed", "unknown file"};
  uint8_t h[4][32];
  int i, k, r = 0;
  if (!profile) return;
  for (i = 0; i < 4; i++) {
    char root[900], out[1000], args[2200], got[80] = "", want[65], *q;
    FILE* f;
    snprintf(root, sizeof root, "%s/fp%d", dir, i);
    snprintf(out, sizeof out, "%s/fp%d.txt", dir, i);
    remove(out);
    put_file(root, "pf/fighter/mario/FitMario.pac", i == 2 ? "moves 2" : "moves");
    put_file(root, "pf/fighter/mario/FitMario00.pac", i == 1 ? "skin 2" : "skin");
    put_file(root, "NETPLAY.GCT", "codes");
    if (i == 3) put_file(root, "pf/new/thing.bin", "?");
    omc_fp_folder(profile, omc_bpp0_fp_rules, root, NULL, NULL, h[i]);
    for (k = 0; k < 32; k++) snprintf(want + k * 2, 3, "%02x", h[i][k]);
    snprintf(args, sizeof args, "fp \"%s\" \"%s\"", root, out);
    if (r != SKIP) r = finish(start(args), 600);
    f = fopen(out, "rb");
    if (f) {
      if (!fgets(got, sizeof got, f)) got[0] = 0;
      fclose(f);
    }
    got[64] = 0;
    for (q = got; *q; q++)
      if (*q >= 'A' && *q <= 'F') *q |= 32;
    say("C8", name[i], r == SKIP ? SKIP : r || strcmp(got, want) != 0, r == SKIP ? "" : want);
  }
}

/* ---- the playback check: replay a folder of recordings, write playback.json (docs/PLAYBACK.md) ---- */

static int is_omr(const char* name) {
  size_t n = strlen(name);
  return n > 4 && !strcmp(name + n - 4, ".omr");
}

/* The names go into a shell command line, so only plain ones: other builds' recordings may be downloaded. */
static int plain_name(const char* name) {
  for (; *name; name++)
    if (!((*name >= 'a' && *name <= 'z') || (*name >= 'A' && *name <= 'Z') || (*name >= '0' && *name <= '9') ||
          strchr("._-+@ ()[],=", *name)))
      return 0;
  return 1;
}

static int by_text(const void* a, const void* b) {
  return strcmp(*(char* const*)a, *(char* const*)b);
}

/* Every .omr in the folder (not below it), sorted, as "folder/name". */
static int list_omr(const char* folder, char*** out) {
  char** v = NULL;
  int n = 0, cap = 0;
#ifdef _WIN32
  WIN32_FIND_DATAA e;
  char pattern[1100];
  HANDLE h;
  snprintf(pattern, sizeof pattern, "%s/*.omr", folder);
  h = FindFirstFileA(pattern, &e);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      const char* name = e.cFileName;
#else
  struct dirent* e;
  DIR* h = opendir(folder);
  if (h) {
    while ((e = readdir(h))) {
      const char* name = e->d_name;
#endif
      size_t len = strlen(folder) + strlen(name) + 2;
      if (!is_omr(name)) continue;
      if (n == cap) {
        char** w = (char**)realloc(v, (size_t)(cap = cap ? cap * 2 : 16) * sizeof *v);
        if (!w) break;
        v = w;
      }
      if (!(v[n] = (char*)malloc(len))) break;
      snprintf(v[n++], len, "%s/%s", folder, name);
#ifdef _WIN32
    } while (FindNextFileA(h, &e));
    FindClose(h);
  }
#else
    }
    closedir(h);
  }
#endif
  if (n) qsort(v, (size_t)n, sizeof *v, by_text);
  *out = v;
  return n;
}

static uint8_t* read_all(const char* path, size_t* len) {
  FILE* f = fopen(path, "rb");
  uint8_t* b = NULL;
  long n;
  *len = 0;
  if (!f) return NULL;
  if (!fseek(f, 0, SEEK_END) && (n = ftell(f)) > 0 && !fseek(f, 0, SEEK_SET) && (b = (uint8_t*)malloc((size_t)n)) &&
      fread(b, 1, (size_t)n, f) == (size_t)n)
    *len = (size_t)n;
  else
    free(b), b = NULL;
  fclose(f);
  return b;
}

/* The adapter may list the files it opened during a replay beside the record it wrote: one path per line,
 * relative to its game folder. */
/* The adapter refused this recording (docs/HARNESS.md): `<out.omr>.skip`, one line saying why. */
static int refusal(const char* record, char* why, size_t cap) {
  char path[1100];
  size_t n;
  FILE* f;
  snprintf(path, sizeof path, "%s.skip", record);
  if (!(f = fopen(path, "rb"))) return 0;
  if (!fgets(why, (int)cap, f)) *why = 0;
  fclose(f);
  n = strlen(why);
  while (n && (why[n - 1] == '\n' || why[n - 1] == '\r')) why[--n] = 0;
  if (!n) snprintf(why, cap, "this build refused it");
  return 1;
}

static void opens(omc_playback* p, const char* record) {
  char path[1100], line[1024];
  FILE* f;
  snprintf(path, sizeof path, "%s.files", record);
  if (!(f = fopen(path, "rb"))) return;
  omc_playback_opened(p, NULL);
  while (fgets(line, sizeof line, f)) {
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (n) omc_playback_opened(p, line);
  }
  fclose(f);
}

#define BATCH 40

/* A 64-hex lower-case gameplay fingerprint, not all zeros: the playback's name_tag. */
static int tag_ok(const char* t) {
  int i, zero = 1;
  for (i = 0; t && i < 64; i++) {
    if (!((t[i] >= '0' && t[i] <= '9') || (t[i] >= 'a' && t[i] <= 'f'))) return 0;
    if (t[i] != '0') zero = 0;
  }
  return t && !t[64] && !zero; /* all zeros = a build that had no fingerprint */
}

/* A recording's sha256, hex: what pairs it with its replay output on a rescore. */
static void omr_sha(const char* path, char hex[65]) {
  size_t len, i;
  uint8_t* b = read_all(path, &len);
  uint8_t h[32];
  omc_sha256_ctx c;
  *hex = 0;
  if (!b) return;
  omc_sha256_init(&c), omc_sha256_update(&c, b, len), omc_sha256_final(&c, h);
  for (i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", h[i]);
  free(b);
}

/* Two replays with the same checkpoints: either one judges the recording the same way. */
static int same_checkpoints(const omc_record* a, const omc_record* b) {
  uint32_t i, fa, fb;
  uint64_t ha, hb;
  if (omc_record_hash_count(a) != omc_record_hash_count(b)) return 0;
  for (i = 0; !omc_record_hash_at(a, i, &fa, &ha); i++)
    if (omc_record_hash_at(b, i, &fb, &hb) || fa != fb || ha != hb) return 0;
  ha = hb = 0;
  return omc_record_start_l1(a, &ha) == omc_record_start_l1(b, &hb) && ha == hb;
}

/* Which replay<k>.omr an earlier run wrote for this recording. With `dir`/replays.tsv ("k<TAB>sha<TAB>file",
 * written by --playback since 12-08): by the recording's sha. For a run from before it: by content, the replay
 * whose inputs equal the recording's over the frames both hold, the longest such (two equally long: -3); positions are
 * never trusted, the recordings folder may have changed since the run. -1: none of that run's. -3: two fit. */
static int earlier_k(const char* path, const char* sha) {
  static int loaded = 0, n = 0, manifest = 0;
  static char (*list)[65] = NULL;
  static int* ks = NULL;
  static omc_record** rep = NULL;
  int i, best = -1, best_len = 0, tie = 0;
  omc_record* a;
  if (!loaded) {
    char file[1100], line[1200];
    FILE* f;
    loaded = 1;
    snprintf(file, sizeof file, "%s/replays.tsv", dir);
    if ((f = fopen(file, "rb"))) {
      manifest = 1;
      while (fgets(line, sizeof line, f)) {
        int k;
        char h[65];
        if (sscanf(line, "%d\t%64[0-9a-f]", &k, h) != 2 || strlen(h) != 64) continue;
        list = realloc(list, (size_t)(n + 1) * sizeof *list), ks = (int*)realloc(ks, (size_t)(n + 1) * sizeof *ks);
        if (!list || !ks) return -1;
        memcpy(list[n], h, 65), ks[n++] = k;
      }
      fclose(f);
    } else {
      int gap = 0; /* replay0.omr up: a missing one (or its .skip) is a gap; stop after 64 in a row */
      for (i = 0; gap < 64; i++) {
        omc_record** r2 = (omc_record**)realloc(rep, (size_t)(i + 1) * sizeof *rep);
        if (!r2) break;
        rep = r2;
        snprintf(file, sizeof file, "%s/replay%d.omr", dir, i);
        rep[i] = omc_record_load_file(file);
        gap = rep[i] ? 0 : gap + 1;
        n = i + 1;
      }
    }
  }
  if (manifest) {
    for (i = 0; i < n; i++)
      if (!strcmp(list[i], sha)) return ks[i];
    return -1;
  }
  if (!(a = omc_record_load_file(path))) return -1;
  {
    uint32_t af = 0, an = 0, bf, bn, last;
    omc_record_inputs(a, &af, &an, NULL, NULL, NULL);
    for (i = 0; an && i < n; i++) {
      if (!rep[i]) continue;
      bf = 0, bn = 0;
      omc_record_inputs(rep[i], &bf, &bn, NULL, NULL, NULL);
      if (!bn || bf != af) continue; /* setups aren't compared: each build encodes its own */
      last = af + (an < bn ? an : bn) - 1;
      if (omc_record_input_hash(a, last) != omc_record_input_hash(rep[i], last)) continue;
      if ((int)(last - af + 1) > best_len) best = i, best_len = (int)(last - af + 1), tie = 0;
      else if ((int)(last - af + 1) == best_len && !same_checkpoints(rep[best], rep[i])) tie = 1;
    }
  }
  omc_record_free(a);
  return tie ? -3 : best;
}

/* rescore: judge the replays already in `dir` (an earlier --playback run's, same folder of recordings)
 * without starting the adapter. */
static int playback(const char* folder, const char* build, const char* game, const char* given_tag, int rescore) {
  char** in = NULL;
  int i, r, n = list_omr(folder, &in), c[3];
  char tag[65] = "", out[1100], ran_at[32], b64[64], *json = NULL;
  size_t len;
  time_t now = time(NULL);
  omc_playback* p;
  char profile_text[256] = "", mode_text[256] = "", *profile = NULL;
  FILE* f;
  /* Profile and mode: the first readable recording's. */
  for (i = 0; i < n && !profile; i++) {
    omc_record* a = omc_record_load_file(in[i]);
    const char *pr = a ? omc_record_get(a, "profile") : NULL, *mo = a ? omc_record_get(a, "mode") : NULL;
    if (pr && mo) {
      snprintf(profile_text, sizeof profile_text, "%s", pr), snprintf(mode_text, sizeof mode_text, "%s", mo);
      profile = profile_text;
    }
    omc_record_free(a);
  }
  if (!n) {
    fprintf(stderr, "%s: no .omr recordings in it\n", folder);
    return 2;
  }
  /* The build under test's name_tag: --tag, else its game folder's fingerprint (--game), else the
   * fingerprint its own replays recorded when they all agree (below). Without one, proves stays false. */
  if (given_tag && tag_ok(given_tag)) snprintf(tag, sizeof tag, "%s", given_tag);
  else if (given_tag) fprintf(stderr, "--tag: want 64 lower-case hex digits; ignored\n");
  if (!*tag && game && profile && !strcmp(profile, OMC_BPP0_PROFILE)) {
    uint8_t h[32];
    if (!omc_fp_folder(profile, omc_bpp0_fp_rules, game, NULL, NULL, h))
      for (i = 0; i < 32; i++) snprintf(tag + i * 2, 3, "%02x", h[i]);
  }
  /* Only recordings the check will judge go to the adapter, BATCH per start (Windows command lines stop
   * at 8191 characters). Each one's own replay counts: one the adapter couldn't play is skipped alone. */
  {
    char** go = (char**)malloc((size_t)n * sizeof *go);
    int* at = (int*)malloc((size_t)n * sizeof *at);
    int* code = (int*)malloc((size_t)n * sizeof *code);
    int* rk = (int*)malloc((size_t)n * sizeof *rk); /* replay<rk>.omr: at[i] for a run, the earlier run's on a rescore */
    char** shas = (char**)calloc((size_t)n + 1, sizeof *shas);
    int k, m = 0;
    for (i = 0; go && at && code && i < n; i++) {
      omc_record* a = omc_record_load_file(in[i]);
      const char *pr = a ? omc_record_get(a, "profile") : NULL, *mo = a ? omc_record_get(a, "mode") : NULL;
      at[i] = -1;
      if (a && plain_name(strrchr(in[i], '/') + 1) && pr && mo && profile && !strcmp(pr, profile) &&
          !strcmp(mo, mode_text))
        at[i] = m, go[m++] = in[i];
      omc_record_free(a);
    }
    for (i = 0; rk && shas && at && i < n; i++) {
      rk[i] = at[i];
      if (at[i] >= 0 && (shas[at[i]] = (char*)malloc(65))) omr_sha(in[i], shas[at[i]]);
    }
    if (!rescore && go && shas && m) { /* which replay<k>.omr is which recording, for a later --rescore */
      FILE* t;
      snprintf(out, sizeof out, "%s/replays.tsv", dir);
      if ((t = fopen(out, "wb"))) {
        for (k = 0; k < m; k++) fprintf(t, "%d\t%s\t%s\n", k, shas[k] ? shas[k] : "", strrchr(go[k], '/') + 1);
        fclose(t);
      }
    }
    if (rescore)
      for (i = 0; rk && shas && at && i < n; i++)
        if (at[i] >= 0) rk[i] = earlier_k(in[i], shas[at[i]] ? shas[at[i]] : "");
    for (k = 0; go && at && code && k < m; k += BATCH) {
      int j, r = rescore ? 0 : run_replays(go + k, m - k < BATCH ? m - k : BATCH, k);
      for (j = k; j < m && j < k + BATCH; j++) code[j] = r;
    }
    if (rescore) {
      int found = 0;
      for (k = 0; k < m && !found; k++) {
        FILE* t;
        snprintf(out, sizeof out, "%s/replay%d.omr", dir, k);
        if ((t = fopen(out, "rb"))) found = 1, fclose(t);
        snprintf(out, sizeof out, "%s/replay%d.omr.skip", dir, k);
        if (!found && (t = fopen(out, "rb"))) found = 1, fclose(t);
      }
      if (m && !found) fprintf(stderr, "%s: no replay<n>.omr from an earlier --playback run in it (pass its --out)\n", dir);
    }
    if (!*tag) {
      /* No tag given: the fingerprint this build wrote into its replays, when every one agrees. */
      int mixed = 0;
      for (i = 0; !mixed && at && code && i < n; i++) {
        omc_record* b;
        const char* fp;
        if (at[i] < 0 || !rk || rk[i] < 0) continue;
        snprintf(out, sizeof out, "%s/replay%d.omr", dir, rk[i]);
        b = omc_record_load_file(out);
        fp = b ? omc_record_get(b, "fingerprint") : NULL;
        if (fp && tag_ok(fp)) {
          if (!*tag) snprintf(tag, sizeof tag, "%s", fp);
          else if (strcmp(tag, fp)) mixed = 1;
        }
        omc_record_free(b);
      }
      if (mixed) *tag = 0, fprintf(stderr, "this build's replays recorded different fingerprints: pass --tag\n");
    }
    if (!*tag) fprintf(stderr, "no name_tag for this build (pass --tag or --game): proves stays false\n");
    p = omc_playback_new(profile, mode_text, build, tag);
    if (!p) {
      for (i = 0; i < n; i++) free(in[i]);
      free(go), free(at), free(code), free(in);
      return 2;
    }
    for (i = 0; i < n; i++) {
      size_t blen;
      uint8_t* bytes = read_all(in[i], &blen);
      omc_record* b = NULL;
      const char* name = strrchr(in[i], '/') + 1;
      const char* why = NULL;
      char refused[512];
      if (rescore && at && rk && at[i] >= 0 && rk[i] < 0) {
        why = rk[i] == -3 ? "two of the earlier run's replays fit it: replay it"
                          : "not one of the earlier run's recordings: replay it";
      } else if (at && code && rk && at[i] >= 0) {
        snprintf(out, sizeof out, "%s/replay%d.omr", dir, rk[i]);
        b = omc_record_load_file(out);
        r = code[at[i]];
        why = r == SKIP ? "the adapter has no replay" : r ? ending(r, b64) : NULL;
        if (b) opens(p, out);
        if (refusal(out, refused, sizeof refused)) {
          omc_playback_refused(p, name, bytes, blen, refused);
          omc_record_free(b), free(bytes), free(in[i]);
          continue;
        }
      } else if (!plain_name(name)) {
        why = "file name has characters the kit won't pass to a shell; rename it";
      }
      omc_playback_add(p, name, bytes, blen, b, why);
      omc_record_free(b), free(bytes), free(in[i]);
    }
    for (i = 0; shas && i < m; i++) free(shas[i]);
    free(go), free(at), free(code), free(rk), free(shas);
  }
  free(in);
  strftime(ran_at, sizeof ran_at, "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
  snprintf(out, sizeof out, "%s/playback.json", dir);
  if (omc_playback_json(p, ran_at, &json, &len) || !(f = fopen(out, "wb"))) {
    omc_playback_free(p), omc_free(json);
    fprintf(stderr, "could not write %s\n", out);
    return 2;
  }
  fwrite(json, 1, len, f), fclose(f);
  omc_playback_counts(p, &c[0], &c[1], &c[2]);
  printf("%d passed, %d failed, %d skipped. Result: %s\n", c[0], c[1], c[2], out);
  omc_playback_free(p), omc_free(json);
  return c[1] != 0 || !c[0];
}

int kit(int argc, char** argv) {
  static const net nets[] = {{"same room", 0, 0, 0},
                             {"40 ms, 1% loss", 20000, 10000, 10},
                             {"100 ms, 3% loss", 50000, 10000, 30},
                             {"200 ms, 5% loss", 100000, 10000, 50}};
  char in[1024], log[1024];
  char** records = argv + 1;
  uint32_t frames = 1800, last;
  int i, n = 0, with_net = 1, rescore = 0;
  const char *folder = NULL, *build = "", *game = NULL, *tag = NULL;
  omc_record *a, *g;
  adapter = argv[0];
  if (!strcmp(argv[0], "--rescore") && argc > 1) adapter = NULL, rescore = 1, folder = argv[1];
  for (i = rescore ? 2 : 1; i < argc; i++) {
    if (!strcmp(argv[i], "--out") && i + 1 < argc) dir = argv[++i];
    else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = (uint32_t)atoi(argv[++i]);
    else if (!strcmp(argv[i], "--no-net")) with_net = 0;
    else if (!strcmp(argv[i], "--playback") && i + 1 < argc) folder = argv[++i];
    else if (!strcmp(argv[i], "--build") && i + 1 < argc) build = argv[++i];
    else if (!strcmp(argv[i], "--game") && i + 1 < argc) game = argv[++i];
    else if (!strcmp(argv[i], "--tag") && i + 1 < argc) tag = argv[++i];
    else records[n++] = argv[i];
  }
  make_dir(dir);
  if (rescore) return playback(folder, build, game, tag, 1); /* keeps the run's adapter.log */
  snprintf(log, sizeof log, "%s/adapter.log", dir);
  remove(log);
  if (folder) return playback(folder, build, game, tag, 0);
  if (!n || !(a = omc_record_load_file(records[0]))) {
    fprintf(stderr, "%s: not a readable .omr record\n", n ? records[0] : "(none)");
    return 2;
  }
  replays(records, n);
  if (with_net) {
    uint8_t ports[OMC_MAX_PORTS];
    int np = 0;
    g = cut(a, frames, &last);
    snprintf(in, sizeof in, "%s/cut.omr", dir);
    remove(in); /* generated scratch input, like replay<n>.omr above */
    omc_record_inputs(g, &last, &last, ports, &np, NULL);
    omc_record_hash_at(g, omc_record_hash_count(g) - 1, &last, NULL);
    if (np < 2 || np > OMC_MAX_PORTS || omc_record_save_file(g, in))
      say("C4", "net play", 1, "needs a writable record with at least two occupied ports");
    else {
      const char* profile = omc_record_get(a, "profile");
      int brawl = profile && !strcmp(profile, OMC_BPP0_PROFILE);
      for (i = 0; i < 4; i++) net_play(g, in, last, &nets[i], HONEST);
      for (i = 1; i < TRICKS; i++)
        if (brawl || (i != STOCKS && i != NEVER && i != UNCLEAN)) net_play(g, in, last, &nets[0], i);
    }
    omc_record_free(g);
  }
  fingerprints(omc_record_get(a, "profile"));
  omc_record_free(a);
  printf("%d passed, %d failed, %d skipped. Records and the adapter's output: %s\n", passed, failures,
         skipped, dir);
  return failures != 0;
}
