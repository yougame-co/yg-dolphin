/* The room relay (omc/room_relay.h): the decision, the wire Orca 0.3.36m speaks, two copies relaying a match's
 * packets to each other through a fake room, and a stalled room socket that never stalls the match thread.
 * OMC_RR_SOAK_S=60 runs the stall part for 60 s (default 3).
 * SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "omc/room_relay.h"
#include "omc/driver.h"
#include "omc/mesh.h"

static int failed;
#define CHECK(x) \
  do { \
    if (!(x)) printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x), failed = 1; \
  } while (0)

static void nap_us(uint64_t us) {
#ifdef _WIN32
  Sleep((DWORD)((us + 999) / 1000));
#else
  struct timespec t;
  t.tv_sec = (time_t)(us / 1000000u), t.tv_nsec = (long)(us % 1000000u) * 1000;
  nanosleep(&t, NULL);
#endif
}

/* ---- a host that keeps what it was asked to send ---- */
typedef struct {
  char frames[32][2600];
  int n;
  char logs[16][400];
  int n_logs;
  int wakes, refuse;
  /* loopback: frames for the other copy, rewritten as the room does */
  omc_room_relay* other;
  const char* my_id;
} host_t;

static int h_send(void* ctx, const char* f, size_t len) {
  host_t* h = ctx;
  if (h->refuse) return -1;
  if (h->other && !strncmp(f, "{\"t\":\"omc\",", 11)) {
    /* the room: {"t":"omc","to":X,"d":D} -> {"t":"omc","from":me,"d":D} to X */
    const char* d = strstr(f, "\"d\":");
    char out[2700];
    int n = snprintf(out, sizeof out, "{\"t\":\"omc\",\"from\":\"%s\",%s", h->my_id, d);
    omc_rr_frame(h->other, out, (size_t)n);
    return 0;
  }
  if (h->n < 32 && len < sizeof h->frames[0]) memcpy(h->frames[h->n], f, len), h->frames[h->n++][len] = 0;
  return 0;
}
static void h_wake(void* ctx) { ((host_t*)ctx)->wakes++; }
static void h_log(void* ctx, const char* line) {
  host_t* h = ctx;
  if (h->n_logs < 16) snprintf(h->logs[h->n_logs++], sizeof h->logs[0], "%s", line);
}
static omc_room_relay* make(host_t* h) {
  omc_room_host x;
  memset(h, 0, sizeof *h);
  x.ctx = h, x.send_frame = h_send, x.wake = h_wake, x.log = h_log;
  return omc_rr_new(&x);
}
static int feed(omc_room_relay* r, const char* f) { return omc_rr_frame(r, f, strlen(f)); }

static const char* WELCOME_RELAY =
    "{\"t\":\"welcome\",\"me\":\"aa\",\"room\":{\"code\":\"x\",\"omc\":{\"fps\":150,\"bps\":327680,\"chars\":2048}},"
    "\"players\":[{\"id\":\"aa\"},{\"id\":\"bb\"}]}";
static const char* WELCOME_OLD = "{\"t\":\"welcome\",\"me\":\"aa\",\"room\":{\"code\":\"x\"},\"players\":[{\"id\":\"aa\"}]}";
static const char* RELAY_FROM_BB = "{\"t\":\"msg\",\"from\":\"bb\",\"d\":{\"k\":\"relay\",\"v\":\"1\"}}";

static void decision(void) {
  host_t h;
  omc_room_relay* r = make(&h);
  omc_link link;
  CHECK(r);
  /* An older rooms Worker: no capability goes out, no relay. */
  CHECK(feed(r, WELCOME_OLD) == OMC_RR_HOST);
  omc_rr_peer(r, "bb");
  CHECK(h.n == 0);
  CHECK(feed(r, RELAY_FROM_BB) == OMC_RR_TAKEN);
  CHECK(!omc_rr_can_relay(r));
  CHECK(omc_rr_start(r, OMC_RR_NO, OMC_RR_YES, NULL, &link) == -1);
  CHECK(!strcmp(omc_rr_fail_reason(r), "link_no"));
  CHECK(h.n == 0); /* no carrier report to a room that doesn't relay */
  omc_rr_end(r);
  CHECK(omc_rr_fail_reason(r) == NULL);

  /* A room that relays: the capability, exactly as Orca 0.3.36m sends it, once per peer. */
  omc_rr_socket(r, 0);
  CHECK(feed(r, WELCOME_RELAY) == OMC_RR_HOST);
  omc_rr_peer(r, "bb");
  omc_rr_peer(r, "bb");
  CHECK(h.n == 1 && !strcmp(h.frames[0], "{\"t\":\"msg\",\"d\":{\"k\":\"relay\",\"v\":\"1\"}}"));
  CHECK(!omc_rr_can_relay(r)); /* not until the other copy says it can */
  CHECK(feed(r, "{\"t\":\"msg\",\"from\":\"bb\",\"d\":{\"k\":\"link\",\"v\":\"no\"}}") == OMC_RR_HOST);
  CHECK(feed(r, "{\"t\":\"msg\",\"from\":\"cc\",\"d\":{\"k\":\"relay\",\"v\":\"1\"}}") == OMC_RR_TAKEN);
  CHECK(!omc_rr_can_relay(r)); /* someone else's */
  CHECK(feed(r, RELAY_FROM_BB) == OMC_RR_TAKEN);
  CHECK(omc_rr_can_relay(r));

  /* Both links work: direct, and the room hears so. */
  h.n = 0;
  CHECK(omc_rr_start(r, OMC_RR_YES, OMC_RR_YES, NULL, &link) == 0);
  CHECK(omc_rr_fail_reason(r) == NULL && !omc_rr_relaying(r));
  CHECK(h.n == 1 && !strcmp(h.frames[0], "{\"t\":\"carrier\",\"c\":\"direct\"}"));
  CHECK(!strcmp(h.logs[h.n_logs - 1], "omc: match carrier direct"));

  /* The other copy's said no: relayed, no_direct. */
  h.n = 0;
  CHECK(omc_rr_start(r, OMC_RR_YES, OMC_RR_NO, "peer_left", &link) == 1);
  CHECK(omc_rr_relaying(r) && !strcmp(omc_rr_fail_reason(r), "peer_no"));
  CHECK(h.n == 1 && !strcmp(h.frames[0], "{\"t\":\"carrier\",\"c\":\"relay\",\"why\":\"no_direct\"}"));
  CHECK(!strcmp(h.logs[h.n_logs - 1], "omc: match carrier room-relay (no_direct)"));
  CHECK(omc_rr_start(r, OMC_RR_NO, OMC_RR_NO, NULL, &link) == -1); /* one at a time */

  /* The room's players: the peer is there, then gone. */
  CHECK(feed(r, "{\"t\":\"join\",\"players\":[{\"id\":\"aa\",\"name\":\"A\"},{\"id\":\"bb\"}]}") == OMC_RR_HOST);
  /* An entry that isn't an object is skipped, not read as the peer gone; a list that doesn't parse says nothing. */
  CHECK(feed(r, "{\"t\":\"join\",\"players\":[\"x\",7,null,{\"id\":\"bb\"}]}") == OMC_RR_HOST);
  CHECK(feed(r, "{\"t\":\"join\",\"players\":[{\"id\":\"aa\"},{\"id\":") == OMC_RR_HOST);
  CHECK(feed(r, "{\"t\":\"leave\",\"players\":[{\"id\":\"aa\"}]}") == OMC_RR_PEER_LEFT);
  CHECK(feed(r, "{\"t\":\"leave\",\"players\":[]}") == OMC_RR_PEER_LEFT);
  {
    int said = 0, i;
    for (i = 0; i < h.n_logs; i++) said += !strcmp(h.logs[i], "omc: YouGame: the other player left the relayed match");
    CHECK(said == 1);
  }
  link.done(link.ctx);
  omc_rr_end(r);
  CHECK(!omc_rr_relaying(r));
  CHECK(!strncmp(h.logs[h.n_logs - 1], "omc: match carrier room-relay: 0 packets 0 bytes out", 52));
  CHECK(!omc_rr_can_relay(r)); /* end forgets the peer and its capability */

  /* A capability that came before its sender was the peer still counts; peer_silent from the link's close. */
  CHECK(feed(r, RELAY_FROM_BB) == OMC_RR_TAKEN);
  omc_rr_peer(r, "bb");
  CHECK(omc_rr_can_relay(r));
  h.n = 0;
  CHECK(omc_rr_start(r, OMC_RR_YES, OMC_RR_NO, "peer_silent", &link) == 1);
  CHECK(!strcmp(omc_rr_fail_reason(r), "peer_silent"));
  CHECK(h.n == 1 && !strcmp(h.frames[0], "{\"t\":\"carrier\",\"c\":\"relay\",\"why\":\"peer_silent\"}"));
  omc_rr_end(r); /* before the link's done: the link stays valid and quiet */
  {
    uint8_t b[OMC_PACKET];
    link.send(link.ctx, "x", 1);
    CHECK(link.read(link.ctx, b, 1000) == 0);
  }
  link.done(link.ctx);
  /* A peer that never answered. */
  omc_rr_peer(r, "bb");
  CHECK(feed(r, RELAY_FROM_BB) == OMC_RR_TAKEN);
  h.n = 0;
  /* It never switches, so neither does this copy: Orca relays only once both answers are in. */
  CHECK(omc_rr_start(r, OMC_RR_YES, OMC_RR_SILENT, NULL, &link) == -1);
  CHECK(!strcmp(omc_rr_fail_reason(r), "peer_silent"));
  CHECK(h.n == 0);
  /* The peer said NO and our link closed some other way: the carrier's why is the close code's, no_direct. */
  CHECK(omc_rr_start(r, OMC_RR_YES, OMC_RR_NO, "timeout", &link) == 1);
  CHECK(!strcmp(omc_rr_fail_reason(r), "peer_no"));
  CHECK(h.n == 1 && !strcmp(h.frames[0], "{\"t\":\"carrier\",\"c\":\"relay\",\"why\":\"no_direct\"}"));
  /* The socket closes: packets the match sends are dropped, as a link drops them. */
  omc_rr_socket(r, 0);
  link.send(link.ctx, "abc", 3);
  omc_rr_pump(r);
  {
    omc_rr_stats s;
    CHECK(omc_rr_stats_get(r, &s) == 0 && s.dropped == 1 && s.sent == 0);
  }
  omc_rr_end(r);
  link.done(link.ctx);
  omc_rr_free(r);
}

/* A peer id of control bytes (quoted six bytes each) fits; a host that ends the match from send_frame stops the pump. */
static omc_room_relay* ending;
static int end_send(void* ctx, const char* f, size_t len) {
  (void)ctx, (void)f, (void)len;
  if (ending && !strncmp(f, "{\"t\":\"omc\",", 11)) omc_rr_end(ending);
  return 0;
}
static void reentry(void) {
  omc_room_host x;
  omc_room_relay* r;
  omc_link link;
  char id[129], cap[300];
  int i;
  memset(&x, 0, sizeof x);
  x.send_frame = end_send;
  r = omc_rr_new(&x);
  CHECK(r);
  for (i = 0; i < 128; i++) id[i] = 1;
  id[128] = 0;
  feed(r, WELCOME_RELAY);
  omc_rr_peer(r, id);
  snprintf(cap, sizeof cap, "{\"t\":\"msg\",\"from\":\"%s\",\"d\":{\"k\":\"relay\",\"v\":\"1\"}}", id);
  feed(r, cap);
  CHECK(omc_rr_start(r, OMC_RR_NO, OMC_RR_YES, NULL, &link) == 1);
  link.send(link.ctx, "a", 1);
  link.send(link.ctx, "b", 1);
  ending = r;
  omc_rr_pump(r); /* ends on the first packet: p stays alive under the pump */
  ending = NULL;
  CHECK(!omc_rr_relaying(r));
  CHECK(link.read(link.ctx, (uint8_t*)cap, 0) == 0);
  link.done(link.ctx);
  omc_rr_free(r);
}

static void pair_relays(host_t* ha, host_t* hb, omc_room_relay* a, omc_room_relay* b, omc_link* la, omc_link* lb) {
  ha->other = b, ha->my_id = "aa";
  hb->other = a, hb->my_id = "bb";
  feed(a, WELCOME_RELAY), feed(b, WELCOME_RELAY);
  omc_rr_peer(a, "bb"), omc_rr_peer(b, "aa");
  feed(a, RELAY_FROM_BB);
  feed(b, "{\"t\":\"msg\",\"from\":\"aa\",\"d\":{\"k\":\"relay\",\"v\":\"1\"}}");
  CHECK(omc_rr_start(a, OMC_RR_NO, OMC_RR_YES, NULL, la) == 1);
  CHECK(omc_rr_start(b, OMC_RR_YES, OMC_RR_NO, NULL, lb) == 1);
}

static uint64_t relay_time(const void* ctx) { return *(const uint64_t*)ctx; }
static size_t pick(void* ctx, uint8_t* out, size_t cap) {
  (void)ctx;
  CHECK(cap);
  out[0] = 1;
  return 1;
}
static int load_game(void* ctx, const uint8_t* bytes, size_t len) {
  (void)ctx;
  return len != 1 || bytes[0] != 1;
}
static uint64_t game_hash(void* ctx) { (void)ctx; return 1; }
static int game_over(void* ctx, uint32_t frame, omc_result* r) {
  (void)ctx, (void)frame, (void)r;
  return 0;
}

static void journal(void* ctx, const char* what, const char* text) {
  if (!strcmp(what, "journal")) snprintf((char*)ctx, 1024, "%s", text);
}

/* Real drivers on relay-only links, from GO through the Dolphin countdown,
 * first inputs and a mid-game pause. Only the room pump may write the socket. */
static void countdown(void) {
  host_t h[2];
  omc_room_relay* r[] = {make(&h[0]), make(&h[1])};
  omc_link link[2];
  omc_drv* d[2];
  omc_drv_config c = {0};
  omc_drv_host host = {0};
  uint64_t now = 1000000, last[2], sent[2] = {0}, worst = 0;
  omc_clock clock = {relay_time, &now};
  int i, tick, playing = 0, advanced[2] = {0};
  uint8_t pad = 0;
  char logs[2][1024] = {{0}};
  pair_relays(h, h + 1, r[0], r[1], link, link + 1);
  c.size = sizeof c, c.profile = "toy@0", c.first_frame = 120, c.pad_bytes = 1, c.max_prediction = 4;
  host.size = sizeof host, host.picks = pick, host.load = load_game, host.hash = game_hash, host.over = game_over;
  for (i = 0; i < 2; ++i) {
    char ticket[100];
    snprintf(ticket, sizeof ticket, "OMC_SECRET=000102030405060708090a0b0c0d0e0f\nOMC_MACHINE=%d\n", i);
    host.note = journal, host.ctx = logs[i];
    d[i] = omc_drv_new(&c, &host, NULL);
    CHECK(d[i] && !omc_drv_link_clock(d[i], &link[i], clock));
    CHECK(!omc_drv_ticket(d[i], ticket, strlen(ticket)));
  }
  for (tick = 0; tick < 120 && playing != 3; ++tick) {
    now += 16683;
    for (i = 0; i < 2; ++i) {
      omc_drv_status st;
      if (!(playing & (1 << i))) omc_drv_frame(d[i], NULL);
      omc_drv_get_status(d[i], &st);
      if (!strcmp(st.state, "playing")) playing |= 1 << i;
      omc_rr_pump(r[i]);
    }
  }
  CHECK(playing == 3);
  last[0] = last[1] = now;
  for (tick = 0; tick < 340; ++tick) {
    now += 16683;
    for (i = 0; i < 2; ++i) {
      omc_rr_stats stats;
      if (tick < 118 || (tick >= 130 && tick < 320)) {
        omc_drv_poll(d[i]);
      } else {
        const omc_drv_plan* plan = omc_drv_frame(d[i], &pad);
        int j;
        CHECK(plan->active);
        for (j = 0; j < plan->n; ++j) {
          CHECK(plan->run[j].frame == 120u + advanced[i]);
          ++advanced[i];
          omc_drv_after(d[i], plan->run[j].frame);
        }
      }
      CHECK(!omc_rr_stats_get(r[i], &stats) && !stats.dropped);
      if (tick) CHECK(stats.sent == sent[i]);
      omc_rr_pump(r[i]);
      CHECK(!omc_rr_stats_get(r[i], &stats));
      if (now - last[i] > worst) worst = now - last[i];
      if (stats.sent != sent[i]) last[i] = now;
      sent[i] = stats.sent;
    }
    if (tick == 118) {
      printf("relay countdown through first input: worst gap %llu us\n", (unsigned long long)worst);
      CHECK(worst <= 100000 && advanced[0] == 1 && advanced[1] == 1);
    }
    if (tick == 129) CHECK(advanced[0] >= 10 && advanced[1] >= 10);
  }
  printf("relay including mid-game pause: worst gap %llu us\n", (unsigned long long)worst);
  CHECK(worst <= 100000 && advanced[0] >= 30 && advanced[1] >= 30);
  for (i = 0; i < 2; ++i) {
    char line[512];
    int gaps = 0;
    FILE* f;
    omc_drv_free(d[i]);
    omc_rr_free(r[i]);
    f = fopen(logs[i], "rb");
    CHECK(f);
    if (!f) continue;
    while (fgets(line, sizeof line, f))
      if (strstr(line, "update_gap ")) {
        CHECK(strstr(line, "gap_us=3186453 ") && !strstr(line, "poll_sends=0"));
        ++gaps;
      }
    fclose(f);
    CHECK(gaps == 1); /* the real pause, never the local countdown */
  }
}

/* Two copies, each with its relay, through a fake room: every packet arrives whole, in order; a frame from anyone
 * but the peer, or that isn't base64, is dropped. */
static void loopback(void) {
  host_t ha, hb;
  omc_room_relay *a = make(&ha), *b = make(&hb);
  omc_link la, lb;
  uint8_t p[OMC_PACKET], q[OMC_PACKET];
  size_t i, n;
  pair_relays(&ha, &hb, a, b, &la, &lb);
  for (n = 1; n <= OMC_PACKET; n += n < 8 ? 1 : 97) {
    for (i = 0; i < n; i++) p[i] = (uint8_t)(i * 31 + n);
    la.send(la.ctx, p, n);
    CHECK(ha.wakes > 0);
    omc_rr_pump(a);
    CHECK(lb.read(lb.ctx, q, 0) == n && !memcmp(p, q, n));
  }
  la.send(la.ctx, p, OMC_PACKET + 1); /* too long for a link: never sent */
  omc_rr_pump(a);
  CHECK(lb.read(lb.ctx, q, 0) == 0);
  CHECK(feed(b, "{\"t\":\"omc\",\"from\":\"cc\",\"d\":\"AAAA\"}") == OMC_RR_TAKEN);
  CHECK(feed(b, "{\"t\":\"omc\",\"from\":\"aa\",\"d\":\"A$AA\"}") == OMC_RR_TAKEN);
  CHECK(feed(b, "{\"t\":\"omc\",\"from\":\"aa\",\"d\":\"AA=A\"}") == OMC_RR_TAKEN);
  CHECK(lb.read(lb.ctx, q, 0) == 0);
  CHECK(feed(b, "{\"t\":\"omc\",\"from\":\"aa\",\"d\":\"AQID\"}") == OMC_RR_TAKEN);
  CHECK(lb.read(lb.ctx, q, 0) == 3 && q[0] == 1 && q[1] == 2 && q[2] == 3);
  /* A refused send is counted once in the log. */
  ha.refuse = 1;
  la.send(la.ctx, p, 10), la.send(la.ctx, p, 10);
  omc_rr_pump(a);
  {
    omc_rr_stats s;
    int i2, said = 0;
    CHECK(omc_rr_stats_get(a, &s) == 0 && s.dropped == 2);
    for (i2 = 0; i2 < ha.n_logs; i2++) said += !strcmp(ha.logs[i2], "omc: YouGame: a relayed packet did not go out");
    CHECK(said == 1);
  }
  la.done(la.ctx), lb.done(lb.ctx);
  omc_rr_free(a), omc_rr_free(b);
}

/* ---- a room socket that stalls: the match thread sends 120 packets a second and never waits on it ---- */
typedef struct {
  omc_room_relay* r;
  omc_link link;
  volatile int stop, wakes;
  uint64_t seconds, worst_send_us, sent;
} soak_t;
static soak_t soak;

static int stalled_send(void* ctx, const char* f, size_t len) {
  (void)ctx, (void)f, (void)len;
  if (soak.stop) return -1; /* the test is over: what is left counts as dropped */
  nap_us(400000);           /* a socket that takes 0.4 s per frame */
  return 0;
}
static void soak_wake(void* ctx) {
  (void)ctx;
  soak.wakes++;
}

#ifdef _WIN32
static DWORD WINAPI room_thread(LPVOID x)
#else
static void* room_thread(void* x)
#endif
{
  (void)x;
  while (!soak.stop) {
    omc_rr_pump(soak.r);
    nap_us(1000);
  }
  return 0;
}

static void stalled_room(void) {
  host_t h;
  omc_room_host x;
  const char* env = getenv("OMC_RR_SOAK_S");
  uint64_t start, i, frames;
  uint8_t packet[200];
  omc_rr_stats s;
#ifdef _WIN32
  HANDLE t;
#else
  pthread_t t;
#endif
  memset(&h, 0, sizeof h);
  memset(&x, 0, sizeof x);
  soak.seconds = env && atoi(env) > 0 ? (uint64_t)atoi(env) : 3;
  x.ctx = &h, x.send_frame = stalled_send, x.wake = soak_wake;
  x.log = h_log;
  soak.r = omc_rr_new(&x);
  feed(soak.r, WELCOME_RELAY);
  feed(soak.r, RELAY_FROM_BB);
  omc_rr_peer(soak.r, "bb");
  /* the capability went to the stalled socket: 0.4 s, on this (the room) thread, before any match */
  CHECK(omc_rr_start(soak.r, OMC_RR_NO, OMC_RR_YES, NULL, &soak.link) == 1);
#ifdef _WIN32
  t = CreateThread(NULL, 0, room_thread, NULL, 0, NULL);
#else
  pthread_create(&t, NULL, room_thread, NULL);
#endif
  memset(packet, 7, sizeof packet);
  frames = soak.seconds * 120;
  start = omc_now_us();
  for (i = 0; i < frames; i++) {
    const uint64_t due = start + i * 1000000u / 120, before = omc_now_us();
    uint64_t took;
    uint8_t in[OMC_PACKET];
    soak.link.send(soak.link.ctx, packet, sizeof packet);
    (void)soak.link.read(soak.link.ctx, in, 0);
    took = omc_now_us() - before;
    if (took > soak.worst_send_us) soak.worst_send_us = took;
    soak.sent++;
    {
      const uint64_t after = omc_now_us(), next = due + 1000000u / 120;
      if (after < next) nap_us(next - after); /* one clock sample: no unsigned underflow on preemption */
    }
  }
  soak.stop = 1;
#ifdef _WIN32
  WaitForSingleObject(t, INFINITE);
  CloseHandle(t);
#else
  pthread_join(t, NULL);
#endif
  CHECK(omc_rr_stats_get(soak.r, &s) == 0);
  printf("stalled room: %llu packets in %llu s from the match thread, worst send+read %llu us; room sent %llu, "
         "dropped %llu\n",
         (unsigned long long)soak.sent, (unsigned long long)soak.seconds, (unsigned long long)soak.worst_send_us,
         (unsigned long long)s.sent, (unsigned long long)s.dropped);
  CHECK(soak.sent == frames);
  CHECK(soak.worst_send_us < 100000); /* never waited on the 0.4 s socket (a loaded machine still schedules) */
  CHECK(s.dropped > 0 && s.sent + s.dropped <= frames && s.sent + s.dropped + 64 >= frames);
  soak.link.done(soak.link.ctx);
  omc_rr_free(soak.r);
}

static void direct_send(void* ctx, const void* b, size_t n) {
  CHECK(n == 34 && ((const uint8_t*)b)[25] == 1);
  ++*(int*)ctx;
}
static size_t direct_read(void* ctx, uint8_t* b, uint32_t wait) {
  (void)ctx, (void)b, (void)wait;
  return 0;
}

static void mesh_room(void) {
  const char* ids[] = {"aa","bb","cc","dd"};
  host_t h = {0};
  omc_room_host host = {&h, h_send, h_wake, h_log};
  omc_room_mesh_v4* r = omc_room_mesh_new_v4(&host, 0, 4, ids);
  omc_callbacks_v4 cb = {0};
  omc_link_choice_v4 c[4] = {0};
  uint8_t b[34] = {0}, in[34], from, path;
  char frame[1024];
  int direct = 0, i;
  CHECK(r);
  cb.struct_size = sizeof cb;
  omc_room_mesh_frame_v4(r, WELCOME_RELAY, strlen(WELCOME_RELAY));
  CHECK(h.n == 3 && strstr(h.frames[2], "\"to\":\"dd\""));
  c[1].mine = c[1].theirs = OMC_RR_YES;
  c[1].direct.ctx = &direct, c[1].direct.send = direct_send, c[1].direct.read = direct_read;
  c[2].mine = OMC_RR_YES;
  c[3].theirs = OMC_RR_YES;
  for (i = 1; i <= 3; i++) {
    snprintf(frame, sizeof frame, "{\"t\":\"msg\",\"from\":\"%s\",\"d\":{\"k\":\"relay\",\"v\":\"1\",\"to\":\"%s\"}}",
             ids[i], i == 1 ? "cc" : "aa");
    CHECK(omc_room_mesh_frame_v4(r, frame, strlen(frame)) == OMC_RR_TAKEN);
    CHECK(omc_room_mesh_can_relay_v4(r, (uint8_t)i) == (i != 1));
    if (i == 2) CHECK(omc_room_mesh_start_v4(r, c, &cb) < 0);
  }
  CHECK(!omc_room_mesh_start_v4(r, c, &cb));
  if (!cb.send) return;
  memcpy(b, "OMC1", 4);
  h.n = 0;
  for (i = 1; i < 4; i++) {
    b[25] = (uint8_t)i;
    cb.send(cb.ctx, (uint8_t)i, b, sizeof b);
  }
  cb.send(cb.ctx, 2, b, sizeof b); /* wrong destination */
  omc_room_mesh_pump_v4(r);
  CHECK(direct == 1 && h.n == 2 && strstr(h.frames[0], "\"to\":\"cc\"") && strstr(h.frames[1], "\"to\":\"dd\""));
  /* Re-encode a packet 2 -> 0 through peer 2's own room pipe. */
  {
    omc_room_mesh_v4* other = omc_room_mesh_new_v4(&host, 2, 3, ids);
    omc_callbacks_v4 oc = {0};
    const char* cap = "{\"t\":\"msg\",\"from\":\"aa\",\"d\":{\"k\":\"relay\",\"v\":\"1\",\"to\":\"cc\"}}";
    oc.struct_size = sizeof oc;
    omc_room_mesh_frame_v4(other, WELCOME_RELAY, strlen(WELCOME_RELAY));
    omc_room_mesh_frame_v4(other, cap, strlen(cap));
    CHECK(!omc_room_mesh_start_v4(other, c, &oc));
    b[24] = 2, b[25] = 0;
    oc.send(oc.ctx, 0, b, sizeof b);
    omc_room_mesh_pump_v4(other);
    for (i = 3; i >= 2; i--) {
      snprintf(frame, sizeof frame, "{\"t\":\"omc\",\"from\":\"%s\",%s", ids[i], strstr(h.frames[h.n-1], "\"d\":"));
      omc_room_mesh_frame_v4(r, frame, strlen(frame));
      CHECK(cb.read(cb.ctx, &from, &path, in, sizeof in) == (i == 2 ? sizeof b : 0));
    }
    CHECK(from == 2 && path == OMC_PATH_RELAY && !memcmp(in, b, sizeof b));
    oc.done(oc.ctx);
    omc_room_mesh_free_v4(other);
  }
  omc_room_mesh_free_v4(r);
  cb.done(cb.ctx);
}

int main(void) {
  mesh_room();
  decision();
  reentry();
  loopback();
  countdown();
  stalled_room();
  if (!failed) printf("room relay: ok\n");
  return failed;
}
