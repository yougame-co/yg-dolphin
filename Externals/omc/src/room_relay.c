/* Room relay (include/omc/room_relay.h): the decision, the frames and the one lock libomc has.
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* clock_gettime, pthread_condattr_setclock under a strict -std=c99 */
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE /* pthread_cond_timedwait_relative_np, under the build's _POSIX_C_SOURCE */
#endif
#include <pthread.h>
#include <time.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "omc/room_relay.h"
#include "omc/mesh.h"

enum {
  PACKET_MAX = OMC_PACKET, /* the most an omc_link carries */
  OUT_MAX = 64,            /* packets waiting for the room thread; past it the oldest go (a stall: too late anyway) */
  IN_MAX = 256,            /* packets waiting for the match */
  ID_MAX = 128,            /* a room player id */
  D_MAX = 2048             /* the room's longest `d` (rooms omc-relay.ts OMC_MAX_CHARS) */
};

/* ---- the lock: only here, never held while a host callback runs ---- */
#ifdef _WIN32
typedef SRWLOCK rr_mutex;
typedef CONDITION_VARIABLE rr_cond;
static void mutex_init(rr_mutex* m) { InitializeSRWLock(m); }
static void mutex_done(rr_mutex* m) { (void)m; }
static void lock(rr_mutex* m) { AcquireSRWLockExclusive(m); }
static void unlock(rr_mutex* m) { ReleaseSRWLockExclusive(m); }
static void cond_init(rr_cond* c) { InitializeConditionVariable(c); }
static void cond_done(rr_cond* c) { (void)c; }
static void cond_wake(rr_cond* c) { WakeAllConditionVariable(c); }
static void cond_wait(rr_cond* c, rr_mutex* m, uint32_t us) {
  SleepConditionVariableSRW(c, m, (DWORD)(((uint64_t)us + 999) / 1000), 0);
}
#else
typedef pthread_mutex_t rr_mutex;
typedef pthread_cond_t rr_cond;
static void mutex_init(rr_mutex* m) { pthread_mutex_init(m, NULL); }
static void mutex_done(rr_mutex* m) { pthread_mutex_destroy(m); }
static void lock(rr_mutex* m) { pthread_mutex_lock(m); }
static void unlock(rr_mutex* m) { pthread_mutex_unlock(m); }
/* A wait measured on the monotonic clock: a wall clock stepped back never stretches a link read. */
#ifdef __APPLE__
static void cond_init(rr_cond* c) { pthread_cond_init(c, NULL); }
#else
static void cond_init(rr_cond* c) {
  pthread_condattr_t a;
  pthread_condattr_init(&a);
  pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
  pthread_cond_init(c, &a);
  pthread_condattr_destroy(&a);
}
#endif
static void cond_done(rr_cond* c) { pthread_cond_destroy(c); }
static void cond_wake(rr_cond* c) { pthread_cond_broadcast(c); }
static void cond_wait(rr_cond* c, rr_mutex* m, uint32_t us) {
  struct timespec at;
#ifdef __APPLE__
  at.tv_sec = us / 1000000u;
  at.tv_nsec = (long)(us % 1000000u) * 1000;
  pthread_cond_timedwait_relative_np(c, m, &at);
#else
  clock_gettime(CLOCK_MONOTONIC, &at);
  at.tv_sec += us / 1000000u;
  at.tv_nsec += (long)(us % 1000000u) * 1000;
  if (at.tv_nsec >= 1000000000L) at.tv_sec++, at.tv_nsec -= 1000000000L;
  pthread_cond_timedwait(c, m, &at);
#endif
}
#endif

/* Microseconds on a monotonic clock. Its own, so this file builds alone beside libomc's headers (the online library
 * vendors it). */
static uint64_t now_us(void) {
#ifdef _WIN32
  LARGE_INTEGER f, c;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&c);
  return (uint64_t)(c.QuadPart / f.QuadPart) * 1000000u + (uint64_t)(c.QuadPart % f.QuadPart) * 1000000u / (uint64_t)f.QuadPart;
#else
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
#endif
}

/* One relayed match's packets, shared by the room thread and the match's link. */
typedef struct {
  rr_mutex m;
  rr_cond arrived;
  int refs;   /* the room side's, and the link's until its done() */
  int closed; /* no more packets either way */
  void (*wake)(void*);
  void* wake_ctx;
  uint8_t out[OUT_MAX][PACKET_MAX];
  uint16_t out_len[OUT_MAX];
  int out_at, out_n;
  uint8_t in[IN_MAX][PACKET_MAX];
  uint16_t in_len[IN_MAX];
  int in_at, in_n;
  omc_rr_stats stats;
  uint64_t start_us;
} pipe_t;

static void pipe_release(pipe_t* p) {
  int last;
  lock(&p->m);
  last = --p->refs == 0;
  unlock(&p->m);
  if (!last) return;
  cond_done(&p->arrived);
  mutex_done(&p->m);
  free(p);
}

static void pipe_close(pipe_t* p) {
  lock(&p->m);
  p->closed = 1;
  p->out_n = p->in_n = 0;
  unlock(&p->m);
  cond_wake(&p->arrived);
}

/* ---- the match's link (the match thread) ---- */
static void link_send(void* ctx, const void* packet, size_t len) {
  pipe_t* p = ctx;
  int first;
  void (*wake)(void*);
  if (!len || len > PACKET_MAX) return;
  lock(&p->m);
  if (p->closed) {
    unlock(&p->m);
    return;
  }
  if (p->out_n == OUT_MAX) p->out_at = (p->out_at + 1) % OUT_MAX, p->out_n--, p->stats.dropped++;
  {
    const int at = (p->out_at + p->out_n++) % OUT_MAX;
    memcpy(p->out[at], packet, len);
    p->out_len[at] = (uint16_t)len;
  }
  first = p->out_n == 1; /* one wake for a batch: the room thread takes everything waiting */
  wake = p->wake;
  unlock(&p->m);
  if (first && wake) wake(p->wake_ctx);
}

static size_t link_read(void* ctx, uint8_t packet[OMC_PACKET], uint32_t wait_us) {
  pipe_t* p = ctx;
  size_t n = 0;
  lock(&p->m);
  if (!p->in_n && !p->closed && wait_us) cond_wait(&p->arrived, &p->m, wait_us);
  if (p->in_n) {
    n = p->in_len[p->in_at];
    memcpy(packet, p->in[p->in_at], n);
    p->in_at = (p->in_at + 1) % IN_MAX, p->in_n--;
  }
  unlock(&p->m);
  return n;
}

static void link_done(void* ctx) {
  pipe_close(ctx);
  pipe_release(ctx);
}

/* ---- the room side ---- */
struct omc_room_relay {
  omc_room_host host;
  int up, room_relay, peer_relay, peer_left_said, failed_send_said;
  int mesh;
  uint8_t local_id, remote_id;
  char peer[ID_MAX + 1];
  char said_relay[ID_MAX + 1]; /* a capability that came before its sender was the peer */
  const char* fail;
  pipe_t* pipe; /* while relaying */
  /* room thread scratch */
  uint8_t take[OUT_MAX][PACKET_MAX];
  uint16_t take_len[OUT_MAX];
  char frame[D_MAX + 8 * ID_MAX + 64];
};

static void say(omc_room_relay* r, const char* line) {
  if (r->host.log) r->host.log(r->host.ctx, line);
  else fprintf(stderr, "%s\n", line);
}

static int send_text(omc_room_relay* r, const char* frame) {
  return r->host.send_frame(r->host.ctx, frame, strlen(frame));
}

/* ---- just enough JSON: the room's frames are objects; only a few keys matter ---- */
static const char* ws(const char* p, const char* e) {
  while (p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
  return p;
}
/* Past one value; NULL when it doesn't parse. */
static const char* skip(const char* p, const char* e) {
  int depth = 0;
  p = ws(p, e);
  if (p >= e) return NULL;
  do {
    if (p >= e) return NULL;
    if (*p == '"') {
      for (p++; p < e && *p != '"'; p++)
        if (*p == '\\') p++;
      if (p >= e) return NULL;
      p++;
    } else if (*p == '{' || *p == '[') {
      depth++, p++;
    } else if (*p == '}' || *p == ']') {
      if (!depth) return NULL;
      depth--, p++;
    } else if (depth) {
      p++;
    } else {
      while (p < e && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\n' && *p != '\r' && *p != '\t')
        p++;
    }
  } while (depth);
  return p;
}
/* In the object at *p: key's value, [*vb, *ve). 1 = found. */
static int find(const char* p, const char* e, const char* key, const char** vb, const char** ve) {
  const size_t kn = strlen(key);
  p = ws(p, e);
  if (p >= e || *p != '{') return 0;
  p = ws(p + 1, e);
  while (p < e && *p == '"') {
    const char *kb = p + 1, *q = skip(p, e), *v;
    if (!q) return 0;
    {
      const int same = (size_t)(q - 1 - kb) == kn && !memcmp(kb, key, kn); /* keys here never hold escapes */
      q = ws(q, e);
      if (q >= e || *q != ':') return 0;
      v = ws(q + 1, e);
      q = skip(v, e);
      if (!q) return 0;
      if (same) {
        *vb = v, *ve = q;
        return 1;
      }
    }
    p = ws(q, e);
    if (p < e && *p == ',') p = ws(p + 1, e);
    else break;
  }
  return 0;
}
/* A JSON string value into out (plain ASCII escapes only). Its length, or -1 when it isn't one or doesn't fit. */
static int text(const char* vb, const char* ve, char* out, size_t cap) {
  size_t n = 0;
  if (ve - vb < 2 || *vb != '"' || ve[-1] != '"') return -1;
  for (vb++, ve--; vb < ve; vb++) {
    char c = *vb;
    if (c == '\\') {
      if (++vb >= ve) return -1;
      c = *vb == 'n' ? '\n' : *vb == 't' ? '\t' : *vb == 'r' ? '\r' : *vb == '"' || *vb == '\\' || *vb == '/' ? *vb : 0;
      if (!c) return -1; /* \u and friends: never in an id, a kind or base64 */
    }
    if (!c || n + 1 >= cap) return -1;
    out[n++] = c;
  }
  out[n] = 0;
  return (int)n;
}
static int key_text(const char* f, const char* e, const char* key, char* out, size_t cap) {
  const char *vb, *ve;
  return find(f, e, key, &vb, &ve) ? text(vb, ve, out, cap) : -1;
}
/* An id as a JSON string. */
static void quote(char* out, const char* s) {
  *out++ = '"';
  for (; *s; s++) {
    if (*s == '"' || *s == '\\') *out++ = '\\', *out++ = *s;
    else if ((unsigned char)*s < 0x20) {
      static const char hex[] = "0123456789abcdef";
      *out++ = '\\', *out++ = 'u', *out++ = '0', *out++ = '0';
      *out++ = hex[(unsigned char)*s >> 4], *out++ = hex[*s & 15];
    }
    else *out++ = *s;
  }
  *out++ = '"', *out = 0;
}

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static size_t b64_encode(const uint8_t* b, size_t n, char* out) {
  size_t i, o = 0;
  for (i = 0; i < n; i += 3) {
    const uint32_t v = (uint32_t)b[i] << 16 | (i + 1 < n ? (uint32_t)b[i + 1] << 8 : 0) | (i + 2 < n ? b[i + 2] : 0);
    out[o++] = B64[v >> 18 & 63], out[o++] = B64[v >> 12 & 63];
    out[o++] = i + 1 < n ? B64[v >> 6 & 63] : '=';
    out[o++] = i + 2 < n ? B64[v & 63] : '=';
  }
  out[o] = 0;
  return o;
}
static int b64_value(char c) {
  return c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52
       : c == '+' ? 62 : c == '/' ? 63 : -1;
}
/* 0 when it isn't base64 or decodes to more than PACKET_MAX. */
static size_t b64_decode(const char* s, size_t n, uint8_t* out) {
  size_t i, o = 0;
  if (!n || n % 4 || n / 4 * 3 > PACKET_MAX + 2) return 0;
  for (i = 0; i < n; i += 4) {
    const int last = i + 4 == n, pad = last ? (s[i + 3] == '=') + (s[i + 2] == '=') : 0;
    int v[4] = {0, 0, 0, 0}, j;
    if (pad == 1 && s[i + 2] == '=') return 0;
    for (j = 0; j < 4 - pad; j++)
      if ((v[j] = b64_value(s[i + j])) < 0) return 0;
    {
      const uint32_t x = (uint32_t)v[0] << 18 | (uint32_t)v[1] << 12 | (uint32_t)v[2] << 6 | (uint32_t)v[3];
      if (o + 3 - pad > PACKET_MAX) return 0;
      out[o++] = (uint8_t)(x >> 16);
      if (pad < 2) out[o++] = (uint8_t)(x >> 8);
      if (pad < 1) out[o++] = (uint8_t)x;
    }
  }
  return o;
}

/* ---- the room relay ---- */
omc_room_relay* omc_rr_new(const omc_room_host* host) {
  omc_room_relay* r;
  if (!host || !host->send_frame) return NULL;
  r = calloc(1, sizeof *r);
  if (!r) return NULL;
  r->host = *host;
  return r;
}

void omc_rr_free(omc_room_relay* r) {
  if (!r) return;
  omc_rr_end(r);
  free(r);
}

void omc_rr_socket(omc_room_relay* r, int up) {
  r->up = up != 0;
  if (!r->up) r->room_relay = 0; /* the next socket's welcome says again */
}

void omc_rr_peer(omc_room_relay* r, const char* peer) {
  if (peer && strlen(peer) > ID_MAX) peer = NULL;
  if (peer && !strcmp(peer, r->peer)) return;
  r->peer_relay = peer && r->said_relay[0] && !strcmp(peer, r->said_relay);
  r->said_relay[0] = 0;
  r->peer_left_said = 0;
  if (!peer) {
    r->peer[0] = 0;
    return;
  }
  strcpy(r->peer, peer);
  /* Before the host's LINK: the room keeps one socket's frames in order, so the other copy knows this before it
   * hears whether this side's link works. Orca 0.3.36m's SendToPeer(RELAY, "1"). */
  if (r->room_relay && r->up) send_text(r, "{\"t\":\"msg\",\"d\":{\"k\":\"relay\",\"v\":\"1\"}}");
}

int omc_rr_can_relay(const omc_room_relay* r) {
  return r->room_relay && r->peer_relay && r->peer[0];
}

int omc_rr_relaying(const omc_room_relay* r) { return r->pipe != NULL; }

const char* omc_rr_fail_reason(const omc_room_relay* r) { return r->fail; }

static void carrier(omc_room_relay* r, const char* c, const char* why) {
  char f[96];
  if (!r->room_relay || !r->up) return; /* only a room that relays logs carriers */
  if (why) snprintf(f, sizeof f, "{\"t\":\"carrier\",\"c\":\"%s\",\"why\":\"%s\"}", c, why);
  else snprintf(f, sizeof f, "{\"t\":\"carrier\",\"c\":\"%s\"}", c);
  send_text(r, f);
}

int omc_rr_start(omc_room_relay* r, int mine, int theirs, const char* link_close, omc_link* out) {
  /* The carrier's why is the link's close code alone, as Orca's in-tree relay says it (f877e0105c). */
  const int closed_silent = link_close && !strcmp(link_close, "peer_silent");
  const int silent = theirs == OMC_RR_SILENT || closed_silent;
  const char* why;
  char line[96];
  pipe_t* p;
  if (r->pipe) return -1; /* a match is on: omc_rr_end first */
  if (mine == OMC_RR_YES && theirs == OMC_RR_YES) {
    r->fail = NULL;
    say(r, "omc: match carrier direct");
    carrier(r, "direct", NULL);
    return 0;
  }
  r->fail = mine != OMC_RR_YES ? "link_no" : silent ? "peer_silent" : "peer_no";
  /* Both copies decide the same from the same two answers; one that never answered never switches. */
  if (theirs == OMC_RR_SILENT || !omc_rr_can_relay(r) || !r->up || !out) return -1;
  p = calloc(1, sizeof *p);
  if (!p) return -1;
  mutex_init(&p->m);
  cond_init(&p->arrived);
  p->refs = 2;
  p->wake = r->host.wake, p->wake_ctx = r->host.ctx;
  p->start_us = now_us();
  r->pipe = p;
  r->peer_left_said = r->failed_send_said = 0;
  why = closed_silent ? "peer_silent" : "no_direct";
  snprintf(line, sizeof line, "omc: match carrier room-relay (%s)", why);
  say(r, line);
  carrier(r, "relay", why);
  out->ctx = p, out->send = link_send, out->read = link_read, out->done = link_done;
  return 1;
}

void omc_rr_pump(omc_room_relay* r) {
  pipe_t* p = r->pipe;
  int n = 0, i;
  char head[6 * ID_MAX + 32]; /* quote() writes a control byte as \u00XX: six for one */
  size_t hn;
  if (!p) return;
  lock(&p->m);
  while (p->out_n) {
    memcpy(r->take[n], p->out[p->out_at], p->out_len[p->out_at]);
    r->take_len[n++] = p->out_len[p->out_at];
    p->out_at = (p->out_at + 1) % OUT_MAX, p->out_n--;
  }
  if (n && (!r->up || !r->peer[0])) p->stats.dropped += (uint64_t)n, n = 0; /* as a link drops them */
  if (n) p->refs++; /* this pump's own: a send_frame that ends the match can't free p under it */
  unlock(&p->m);
  if (!n) return;
  strcpy(head, "{\"t\":\"omc\",\"to\":");
  quote(head + strlen(head), r->peer);
  strcat(head, ",\"d\":\"");
  hn = strlen(head);
  for (i = 0; i < n; i++) {
    size_t fn = hn;
    memcpy(r->frame, head, hn);
    fn += b64_encode(r->take[i], r->take_len[i], r->frame + fn);
    memcpy(r->frame + fn, "\"}", 3);
    fn += 2;
    if (r->host.send_frame(r->host.ctx, r->frame, fn) != 0) {
      lock(&p->m), p->stats.dropped++, unlock(&p->m);
      if (!r->failed_send_said) r->failed_send_said = 1, say(r, "omc: YouGame: a relayed packet did not go out");
    } else {
      lock(&p->m), p->stats.sent++, p->stats.sent_bytes += r->take_len[i], unlock(&p->m);
    }
    if (r->pipe != p) break; /* the host ended the match from its callback: the rest go nowhere */
  }
  pipe_release(p);
}

/* A relayed packet in from the room. */
static void arrived(omc_room_relay* r, const char* d, size_t n) {
  pipe_t* p = r->pipe;
  uint8_t b[PACKET_MAX];
  const size_t len = b64_decode(d, n, b);
  if (!len) return;
  if (r->mesh && (len < 34 || memcmp(b, "OMC1", 4) || b[24] != r->remote_id || b[25] != r->local_id)) return;
  lock(&p->m);
  if (p->closed) {
    unlock(&p->m);
    return;
  }
  if (p->in_n == IN_MAX) p->in_at = (p->in_at + 1) % IN_MAX, p->in_n--, p->stats.dropped++;
  {
    const int at = (p->in_at + p->in_n++) % IN_MAX;
    memcpy(p->in[at], b, len);
    p->in_len[at] = (uint16_t)len;
  }
  p->stats.got++, p->stats.got_bytes += len;
  unlock(&p->m);
  cond_wake(&p->arrived);
}

int omc_rr_frame(omc_room_relay* r, const char* frame, size_t len) {
  const char *e = frame + len, *vb, *ve;
  char t[16], from[ID_MAX + 1];
  if (!frame || key_text(frame, e, "t", t, sizeof t) < 0) t[0] = 0;
  if (!strcmp(t, "omc")) {
    if (r->pipe && r->peer[0] && key_text(frame, e, "from", from, sizeof from) >= 0 && !strcmp(from, r->peer) &&
        find(frame, e, "d", &vb, &ve) && ve - vb >= 2 && ve - vb <= D_MAX + 2 && *vb == '"' && ve[-1] == '"')
      arrived(r, vb + 1, (size_t)(ve - vb - 2));
    return OMC_RR_TAKEN;
  }
  if (!strcmp(t, "msg")) {
    char k[16], v[8];
    if (!find(frame, e, "d", &vb, &ve) || key_text(vb, ve, "k", k, sizeof k) < 0 || strcmp(k, "relay")) return OMC_RR_HOST;
    if (key_text(frame, e, "from", from, sizeof from) < 0) return OMC_RR_TAKEN;
    if (key_text(vb, ve, "v", v, sizeof v) < 0) v[0] = 0;
    if (r->peer[0] && !strcmp(from, r->peer)) r->peer_relay = !strcmp(v, "1");
    else if (!strcmp(v, "1")) strcpy(r->said_relay, from); /* its sender may become the peer: omc_rr_peer */
    return OMC_RR_TAKEN;
  }
  if (!strcmp(t, "welcome")) {
    const char *rb, *re, *ob, *oe;
    r->up = 1;
    /* Only a rooms Worker that says so takes omc frames; an older one counts them as messages. */
    r->room_relay = find(frame, e, "room", &rb, &re) && find(rb, re, "omc", &ob, &oe) && *ob == '{' &&
                    ws(ob + 1, oe) < oe && *ws(ob + 1, oe) != '}';
  }
  /* A relayed match has no link to say the other player left: the room's players do. */
  if (r->pipe && r->peer[0] && find(frame, e, "players", &vb, &ve) && *vb == '[') {
    const char* p = ws(vb + 1, ve);
    int here = 0, whole = 1;
    while (p < ve && *p != ']') {
      const char* q = skip(p, ve);
      if (!q) {
        whole = 0; /* a list this file can't read says nothing about who left */
        break;
      }
      if (*p == '{' && key_text(p, q, "id", from, sizeof from) >= 0 && !strcmp(from, r->peer)) here = 1;
      p = ws(q, ve);
      if (p < ve && *p == ',') p = ws(p + 1, ve);
    }
    if (whole && !here) {
      if (!r->peer_left_said) r->peer_left_said = 1, say(r, "omc: YouGame: the other player left the relayed match");
      return OMC_RR_PEER_LEFT;
    }
  }
  return OMC_RR_HOST;
}

int omc_rr_stats_get(const omc_room_relay* r, omc_rr_stats* s) {
  pipe_t* p = r->pipe;
  if (!p || !s) return -1;
  lock(&p->m);
  *s = p->stats;
  unlock(&p->m);
  s->us = now_us() - p->start_us;
  return 0;
}

void omc_rr_end(omc_room_relay* r) {
  omc_rr_stats s;
  if (omc_rr_stats_get(r, &s) == 0) {
    char line[320];
    const double sec = (double)s.us / 1e6, d = sec > 0.001 ? sec : 0.001;
    snprintf(line, sizeof line,
             "omc: match carrier room-relay: %llu packets %llu bytes out, %llu packets %llu bytes in, %llu dropped, "
             "over %.1f s (%.0f/%.0f packets/s, %.0f/%.0f bytes/s out/in)",
             (unsigned long long)s.sent, (unsigned long long)s.sent_bytes, (unsigned long long)s.got,
             (unsigned long long)s.got_bytes, (unsigned long long)s.dropped, sec, (double)s.sent / d,
             (double)s.got / d, (double)s.sent_bytes / d, (double)s.got_bytes / d);
    say(r, line);
    pipe_close(r->pipe);
    pipe_release(r->pipe);
    r->pipe = NULL;
  }
  r->peer[0] = r->said_relay[0] = 0;
  r->peer_relay = r->peer_left_said = 0;
  r->fail = NULL;
}

/* Keep the existing room-thread queues and link lifetimes, one per relayed
 * pair. The match side owns only links and never dereferences the room. */
struct omc_room_mesh_v4 {
  uint8_t local, n;
  int started;
  char ids[OMC_MAX_PEERS][ID_MAX + 1];
  omc_room_relay* pair[OMC_MAX_PEERS];
};

typedef struct {
  uint8_t local, n, next, path[OMC_MAX_PEERS];
  omc_link link[OMC_MAX_PEERS];
} room_links;

static void room_send(void* ctx, uint8_t to, const void* packet, size_t len) {
  room_links* l = ctx;
  const uint8_t* b = packet;
  if (to >= l->n || to == l->local || !b || len < 34 || len > PACKET_MAX ||
      memcmp(b, "OMC1", 4) || b[24] != l->local || b[25] != to) return;
  l->link[to].send(l->link[to].ctx, b, len);
}

static size_t room_read(void* ctx, uint8_t* from, uint8_t* path, void* packet, size_t cap) {
  room_links* l = ctx;
  uint8_t b[PACKET_MAX];
  int tried;
  if (!packet || !from || !path) return 0;
  for (tried = 0; tried < l->n; tried++) {
    uint8_t i = l->next;
    size_t n;
    l->next = (uint8_t)((i + 1) % l->n);
    if (i == l->local) continue;
    n = l->link[i].read(l->link[i].ctx, b, 0);
    if (n < 34 || n > cap || n > PACKET_MAX || memcmp(b, "OMC1", 4) || b[24] != i || b[25] != l->local) continue;
    memcpy(packet, b, n);
    *from = i, *path = l->path[i];
    return n;
  }
  return 0;
}

static void room_done(void* ctx) {
  room_links* l = ctx;
  int i;
  for (i = 0; i < l->n; i++)
    if (l->link[i].done) l->link[i].done(l->link[i].ctx);
  free(l);
}

void omc_room_mesh_free_v4(omc_room_mesh_v4* r) {
  int i;
  if (!r) return;
  for (i = 0; i < r->n; i++) omc_rr_free(r->pair[i]);
  free(r);
}

omc_room_mesh_v4* omc_room_mesh_new_v4(const omc_room_host* host, uint8_t local, uint8_t n,
                                        const char* const ids[]) {
  omc_room_mesh_v4* r;
  int i, j;
  if (!ids || n < 2 || n > OMC_MAX_PEERS || local >= n) return NULL;
  for (i = 0; i < n; i++) {
    if (!ids[i] || !*ids[i] || strlen(ids[i]) > ID_MAX) return NULL;
    for (j = 0; j < i; j++) if (!strcmp(ids[j], ids[i])) return NULL;
  }
  r = calloc(1, sizeof *r);
  if (!r) return NULL;
  r->local = local, r->n = n;
  for (i = 0; i < n; i++) {
    omc_room_relay* p;
    strcpy(r->ids[i], ids[i]);
    if (i == local) continue;
    if (!(p = r->pair[i] = omc_rr_new(host))) {
      omc_room_mesh_free_v4(r);
      return NULL;
    }
    p->mesh = 1, p->local_id = local, p->remote_id = (uint8_t)i;
    omc_rr_peer(p, ids[i]);
  }
  return r;
}

void omc_room_mesh_socket_v4(omc_room_mesh_v4* r, int up) {
  int i;
  for (i = 0; i < r->n; i++) if (r->pair[i]) {
    omc_rr_socket(r->pair[i], up);
    if (!up) r->pair[i]->peer_relay = 0;
  }
}

int omc_room_mesh_can_relay_v4(const omc_room_mesh_v4* r, uint8_t peer) {
  return r && peer < r->n && r->pair[peer] && omc_rr_can_relay(r->pair[peer]);
}

int omc_room_mesh_frame_v4(omc_room_mesh_v4* r, const char* frame, size_t len) {
  char t[16], id[ID_MAX + 1];
  const char *e, *v, *end;
  int i, result = OMC_RR_HOST;
  if (!r || !frame) return result;
  e = frame + len;
  if (key_text(frame, e, "t", t, sizeof t) < 0) return result;
  if (!strcmp(t, "omc") || !strcmp(t, "msg")) {
    if (!strcmp(t, "msg")) {
      char k[16];
      if (!find(frame, e, "d", &v, &end) || key_text(v, end, "k", k, sizeof k) < 0 ||
          strcmp(k, "relay")) return OMC_RR_HOST;
      /* Some rooms broadcast msg. Never apply a capability for another pair. */
      if (key_text(v, end, "to", id, sizeof id) < 0 || strcmp(id, r->ids[r->local])) return OMC_RR_TAKEN;
    }
    if (key_text(frame, e, "from", id, sizeof id) > 0)
      for (i = 0; i < r->n; i++)
        if (r->pair[i] && !strcmp(id, r->ids[i])) return omc_rr_frame(r->pair[i], frame, len);
    return OMC_RR_TAKEN;
  }
  for (i = 0; i < r->n; i++) {
    omc_room_relay* p = r->pair[i];
    if (!p) continue;
    if (omc_rr_frame(p, frame, len) == OMC_RR_PEER_LEFT) result = OMC_RR_PEER_LEFT;
    if (!strcmp(t, "welcome") && p->room_relay) {
      char to[6 * ID_MAX + 3];
      quote(to, p->peer);
      snprintf(p->frame, sizeof p->frame, "{\"t\":\"msg\",\"d\":{\"k\":\"relay\",\"v\":\"1\",\"to\":%s}}", to);
      send_text(p, p->frame);
    }
  }
  return result;
}

int omc_room_mesh_start_v4(omc_room_mesh_v4* r, const omc_link_choice_v4 c[], omc_callbacks_v4* cb) {
  room_links* l;
  int i;
  if (!r || r->started || !c || !cb || cb->struct_size != sizeof *cb) return -1;
  for (i = 0; i < r->n; i++) if (r->pair[i]) {
    if ((c[i].mine != OMC_RR_YES && c[i].mine != OMC_RR_NO) ||
        (c[i].theirs != OMC_RR_YES && c[i].theirs != OMC_RR_NO)) return -1;
    if (c[i].mine && c[i].theirs) {
      if (!c[i].direct.send || !c[i].direct.read) return -1;
    } else if (!omc_rr_can_relay(r->pair[i])) return -1;
  }
  l = calloc(1, sizeof *l);
  if (!l) return -1;
  l->local = r->local, l->n = r->n;
  for (i = 0; i < r->n; i++) if (r->pair[i]) {
    int relay = omc_rr_start(r->pair[i], c[i].mine, c[i].theirs, c[i].link_close, &l->link[i]);
    if (relay < 0) {
      /* Release only the pipes acquired here. Direct links still belong to the caller. */
      int j;
      for (j = 0; j < i; j++) if (l->path[j] == OMC_PATH_RELAY) {
        link_done(l->link[j].ctx);
        pipe_release(r->pair[j]->pipe);
        r->pair[j]->pipe = NULL;
      }
      free(l);
      return -1;
    }
    if (!relay) l->link[i] = c[i].direct;
    l->path[i] = relay ? OMC_PATH_RELAY : OMC_PATH_DIRECT;
  }
  r->started = 1;
  cb->ctx = l, cb->send = room_send, cb->read = room_read, cb->done = room_done;
  return 0;
}

void omc_room_mesh_pump_v4(omc_room_mesh_v4* r) {
  int i;
  for (i = 0; i < r->n; i++) if (r->pair[i]) omc_rr_pump(r->pair[i]);
}
