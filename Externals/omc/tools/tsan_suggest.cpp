// ThreadSanitizer check for input suggestions (not built by CMake; run by hand, see the line below).
// Two sessions play on this thread. A second thread builds SUGGEST packets the way Orca's pad sampler does: from a
// context prepared on the session's thread after each omc_update (omc_suggest_prepare), copied under a lock, with no
// session access. Any data race between the two threads is reported by TSan.
//   c++ -std=c++20 -fsanitize=thread -g -O1 -Iinclude tools/tsan_suggest.cpp src/*.c -o /tmp/tsan_suggest
// (src/*.c compiled as C99 with -D_POSIX_C_SOURCE=200809L on POSIX; see the run script beside it.)
// SPDX-License-Identifier: MIT OR Apache-2.0
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "omc/session.h"

namespace
{
constexpr unsigned FIRST = 100, EVERY = 10, LAST = 1200;

struct Side
{
  omc_session* s = nullptr;
  Side* peer = nullptr;
  int port = 0;
  bool over = false;
  unsigned long long state = 0;
  std::array<unsigned long long, 64> saved{};
  std::mutex box_lock;  // the "socket": both threads put packets in it
  std::deque<std::vector<uint8_t>> box;
  std::mutex ctx_lock;
  omc_suggest_ctx ctx{};
  std::atomic<int> next_input{1};
};

void Put(Side* to, const void* p, size_t n)
{
  std::lock_guard lock(to->box_lock);
  to->box.emplace_back(static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
}

void SendTo(void* ctx, const void* p, size_t n)
{
  Put(static_cast<Side*>(ctx)->peer, p, n);
}

void Frame(Side* d, unsigned long long now, int tick)
{
  static const uint8_t setup[8] = {0, 0, 0, 7, 0, 0, 0, 99};
  std::deque<std::vector<uint8_t>> in;
  {
    std::lock_guard lock(d->box_lock);
    in.swap(d->box);
  }
  for (const auto& packet : in)
    omc_receive(d->s, packet.data(), packet.size(), now);
  const uint8_t input[4] = {static_cast<uint8_t>(1 + d->port * 10 + (tick / 7) % 5), 0, 0, 0};
  d->next_input.store(1 + d->port * 10 + ((tick + 1) / 7) % 5);
  if (!d->over)
    omc_add_input(d->s, d->port, input);
  int n = 0;
  const omc_event* e = omc_update(d->s, now, &n);
  {
    std::lock_guard lock(d->ctx_lock);
    omc_suggest_prepare(d->s, &d->ctx);
  }
  for (; n--; ++e)
  {
    switch (e->type)
    {
    case OMC_CONNECTED:
      if (d->port == 0)
        omc_setup(d->s, setup, sizeof setup, 1, 2);
      break;
    case OMC_SETUP:
      if (d->port != 0)
        break;
      omc_barrier(d->s, e->data, e->len);
      [[fallthrough]];
    case OMC_BARRIER:
      d->state = 7;
      omc_ready(d->s, 7);
      break;
    case OMC_SAVE:
      d->saved[e->frame % 64] = d->state;
      break;
    case OMC_LOAD:
      d->state = d->saved[e->frame % 64];
      break;
    case OMC_ADVANCE:
      d->state = d->state * 31 + e->inputs[0] + e->inputs[4] * 7;
      if (e->frame % EVERY == 0)
        omc_add_hash(d->s, e->frame, d->state);
      if (e->frame == LAST)
      {
        omc_result r{};
        r.final_frame = LAST;
        r.final_l1 = d->state;
        r.n_ports = 2;
        r.ports[0].placement = 1;
        r.ports[1].port = 1;
        r.ports[1].placement = 2;
        omc_finish(d->s, &r);
      }
      break;
    case OMC_RESULT:
    case OMC_DESYNC:
    case OMC_LEFT:
      d->over = true;
      break;
    default:
      break;
    }
  }
}
}  // namespace

int main()
{
  static const uint8_t fp[32] = {1, 2, 3};
  Side h, g;
  g.port = 1;
  h.peer = &g, g.peer = &h;
  for (int i = 0; i < 2; ++i)
  {
    Side* const d = i ? &g : &h;
    omc_config c{};
    c.host = i == 0;
    c.secret = "tsan suggest";
    c.secret_len = 12;
    c.profile = "test@0";
    c.build = "test";
    c.input_bytes = 4;
    c.first_frame = FIRST;
    c.hash_every = EVERY;
    c.frame_us = 16683;
    c.delay = 1;
    c.max_prediction = 7;
    c.send = SendTo;
    c.ctx = d;
    c.suggest = 1;
    d->s = omc_session_new(&c);
    omc_offer_mode(d->s, "1v1", fp);
  }
  std::atomic<bool> stop{false};
  std::atomic<unsigned> built{0};
  std::thread sampler([&] {
    std::array<uint8_t, 1200> packet;
    while (!stop.load())
      for (Side* d : {&h, &g})
      {
        const uint8_t input[4] = {static_cast<uint8_t>(d->next_input.load()), 0, 0, 0};
        size_t n = 0;
        {
          std::lock_guard lock(d->ctx_lock);
          n = omc_suggest_build(&d->ctx, d->port, input, packet.data(), packet.size());
        }
        if (n)
          Put(d->peer, packet.data(), n), built++;
      }
  });
  unsigned long long now = 0;
  for (int tick = 0; tick < 4000 && !(h.over && g.over); ++tick, now += 16683)
  {
    Frame(&h, now, tick);
    Frame(&g, now, tick);
  }
  stop.store(true);
  sampler.join();
  omc_suggest_stats sh{}, sg{};
  omc_get_suggest(h.s, &sh), omc_get_suggest(g.s, &sg);
  std::printf("done %d %d; built %u; host received %u used %u helped %u hurt %u; guest received %u\n",
              h.over, g.over, built.load(), sh.received, sh.used, sh.helped, sh.hurt, sg.received);
  omc_session_free(h.s);
  omc_session_free(g.s);
  return h.over && g.over ? 0 : 1;
}
