/* Started by the app over stdio: the online library's Find goes to the app through the game's own
 * stdin/stdout (yg_host relay), with ids from 0x100000000000, and its answers never reach the game. */
#define YOUGAME_IMPLEMENTATION
#include "yougame_online.h"
#include <assert.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

static int rfd, wfd, leaked, saw_hello;
static int peer(char *out, size_t cap, int ms) {
  size_t n = 0;
  while (n + 1 < cap) {
    struct pollfd p = {rfd, POLLIN, 0};
    char ch;
    if (poll(&p, 1, ms) <= 0 || read(rfd, &ch, 1) != 1) return 0;
    if (ch == '\n') break;
    out[n++] = ch;
  }
  out[n] = 0;
  return 1;
}
static void say(const char *s) { assert(write(wfd, s, strlen(s)) == (ssize_t)strlen(s)); }
static void on_line(void *u, const char *line, size_t len) {
  size_t i;
  (void)u;
  for (i = 0; i + 8 <= len; ++i)
    if (!memcmp(line + i, "\"re\":175", 8)) leaked = 1;
}
/* Waits for the game to write a line containing `has`, pumping both sides. */
static int expect(const yg_match_api *m, const char *has, char *line, size_t cap) {
  int i;
  for (i = 0; i < 200; ++i) {
    static yg_match_event ev;
    char link[64];
    yg_update();
    m->next(&ev, link);
    if (peer(line, cap, 20)) {
      if (strstr(line, "\"type\":\"hello\"")) saw_hello = 1;
      if (strstr(line, has)) return 1;
    }
  }
  m->status(line, cap);
  fprintf(stderr, "relay_test: no %s; status %s\n", has, line);
  return 0;
}
static void late_reply(void *to, const char *line, size_t len) {
  (void)to; (void)line; (void)len;
  assert(0 && "the caller detached during close");
}
static void bounded_close(void) {
  const yg_host *h = yg_online_host();
  const char hello[] = "yg {\"id\":1,\"type\":\"hello\",\"game\":\"stall-loop\"}";
  struct timespec begin, end;
  int i;
  assert(h && h->open(h->ctx, 1, late_reply, NULL));
  assert(h->write(h->ctx, hello, strlen(hello)));
  clock_gettime(CLOCK_MONOTONIC, &begin);
  h->close(h->ctx);
  clock_gettime(CLOCK_MONOTONIC, &end);
  assert((end.tv_sec - begin.tv_sec) * 1000 + (end.tv_nsec - begin.tv_nsec) / 1000000 < 3500);
  for (i = 0; i < 150 && !h->open(h->ctx, 1, late_reply, NULL); ++i) poll(NULL, 0, 20);
  assert(i < 150);
  h->close(h->ctx);
}
int main(void) {
  bounded_close();
  int to_game[2], from_game[2];
  char line[8192];
  yg_config c;
  const yg_match_api *m = yg_online_match();
  assert(m);
  assert(pipe(to_game) == 0 && pipe(from_game) == 0);
  dup2(to_game[0], STDIN_FILENO);
  dup2(from_game[1], STDOUT_FILENO);
  rfd = from_game[0];
  wfd = to_game[1];
  setenv("YOUGAME_STDIO", "1", 1);
  memset(&c, 0, sizeof c);
  c.game_slug = "relay-test";
  c.on_line = on_line;
  c.host = yg_online_host();
  assert(c.host && c.host->relay && c.host->heard);
  assert(yg_init(&c) == 0 && yg_transport_kind() == YG_TRANSPORT_STDIO);
  assert(peer(line, sizeof line, 2000) && strstr(line, "\"id\":1,\"type\":\"hello\""));
  say("yg {\"re\":1,\"ok\":true,\"result\":{\"game\":{\"id\":\"g\",\"slug\":\"relay-test\"},\"player\":{\"id\":\"p\",\"name\":\"Ada\"},"
      "\"netBroker\":{\"mode\":\"internet\"}}}\n");

  m->find(YG_MATCH_MODE_QUEUE, "{\"slug\":\"relay-test\",\"staging\":true}");
  /* The library never says hello to the app (the page would take it as the game starting over): it reads
   * the game's own hello answer, so its first request is the ticket, never a sign-in of its own. */
  assert(expect(m, "\"type\":\"mpTicket\"", line, sizeof line) && !saw_hello);
  {
    const char *at = strstr(line, "\"id\":");
    assert(at && strtoll(at + 5, NULL, 10) >= 0x100000000000LL && !strstr(line, "signIn"));
  }
  {
    int i;
    for (i = 0; i < 10; ++i) yg_update();
  }
  assert(!leaked);
  m->cancel();
  yg_shutdown();
  fprintf(stderr, "stdio relay: ok\n");
  return 0;
}
