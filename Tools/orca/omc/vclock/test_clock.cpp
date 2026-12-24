// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/VirtualLink.h"
#include "omc/driver.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string_view>

namespace
{
void Check(bool ok, int line)
{
  if (!ok)
  {
    std::fprintf(stderr, "virtual clock test failed at line %d\n", line);
    std::exit(1);
  }
}
#define CHECK(condition) Check((condition), __LINE__)

void Clocks()
{
  CHECK(!Omc::VirtualLink::Enabled());
  CHECK(!Omc::VirtualLink::Open(1, 0, 60, 1));
  const auto start = omc0_now_us();
  CHECK(omc0_clock_now_us({}) >= start);
  Rollback::TickClock clock(60, 1);
  const auto source = clock.Source();
  CHECK(source.NowUs() == 0);
  for (unsigned tick = 1; tick <= 7200; ++tick)
  {
    CHECK(clock.Commit(tick));
    CHECK(source.NowUs() == tick * 1000000ULL / 60);
    CHECK(source.NowUs() == clock.NowUs());
  }
  CHECK(!clock.Commit(7199) && !clock.Commit(7200) && !clock.Commit(7202));
  CHECK(clock.Tick() == 7200 && clock.NowUs() == 120000000);
  CHECK(!Rollback::TickClock(0, 1).Commit(1));
  CHECK(!Rollback::TickClock(60, 0).Commit(1));
  Rollback::TickClock fractional(60000, 1001);
  for (unsigned tick = 1; tick <= 60000; ++tick)
    CHECK(fractional.Commit(tick));
  CHECK(fractional.NowUs() == 1001000000);
}

// The higher-level libomc driver must expire a custom link on the same clock as its packets.
// The test process has an empty launcher environment and the sink never opens a socket.
void DriverClock()
{
  omc_drv_config config{};
  config.size = sizeof(config);
  config.profile = "test@0";
  config.pad_bytes = 1;
  omc_drv_host host{};
  host.size = sizeof(host);
  host.load = [](void*, const std::uint8_t*, std::size_t) { return 0; };
  host.hash = [](void*) { return std::uint64_t{7}; };
  host.over = [](void*, std::uint32_t, omc_result*) { return 0; };
  Rollback::TickClock clock(60, 1);
  config.pacing = 1;
  host.ctx = &clock;
  host.session_clock_us = [](void* ctx) { return static_cast<Rollback::TickClock*>(ctx)->NowUs(); };
  unsigned sent = 0;
  omc_link sink{};
  sink.ctx = &sent;
  sink.send = [](void* ctx, const void*, std::size_t) { ++*static_cast<unsigned*>(ctx); };
  sink.read = [](void*, std::uint8_t*, std::uint32_t) { return std::size_t{0}; };
  std::unique_ptr<omc_drv, decltype(&omc_drv_free)> driver(omc_drv_new(&config, &host, nullptr),
                                                         omc_drv_free);
  auto* d = driver.get();
  CHECK(d && !omc_drv_link(d, &sink));
  constexpr char fixture[] = "OMC_MACHINE=0\nOMC_SECRET=00000000000000000000\n";
  CHECK(!omc_drv_ticket(d, fixture, sizeof(fixture) - 1));
  CHECK(omc_drv_frame(d, nullptr)->active && sent);
  omc_drv_leave(d);
  for (unsigned tick = 1; tick <= 60; ++tick)
  {
    CHECK(clock.Commit(tick));
    CHECK(omc_drv_frame(d, nullptr)->active == (tick < 60));
  }
}

constexpr unsigned LAST = 7200, EVERY = 30;
std::uint8_t Input(unsigned frame, unsigned seat)
{
  return static_cast<std::uint8_t>(frame / 5 + 13 * seat);
}

std::uint64_t Advance(std::uint64_t state, std::uint8_t a, std::uint8_t b)
{
  return state * 31 + a + 7 * b;
}

// Two independent processes run libomc's real handshake, prediction, rollback and result protocol.
// Check every confirmed hash against an independent run with both inputs known in advance.
void Seat(unsigned port, unsigned seat, bool corrupt)
{
  auto link = Omc::VirtualLink::Open(port, seat, 60000, 1001);
  CHECK(link != nullptr);
  omc0_config config{};
  link->Configure(&config);
  config.host = seat == 0;
  config.profile = "test@0";
  config.build = "virtual";
  config.input_bytes = 1;
  config.first_frame = 1;
  config.hash_every = EVERY;
  config.frame_us = 16683;
  config.max_prediction = 7;
  std::unique_ptr<omc0_session, decltype(&omc0_session_free)> session(omc0_session_new(&config),
                                                                 omc0_session_free);
  auto* s = session.get();
  const std::uint8_t fp[32]{1}, setup[8]{7};
  CHECK(s && !omc0_offer_mode(s, "1v1", fp));
  unsigned first_tick = 0;
  unsigned ended = 0;
  std::uint64_t state = 7;
  std::array<std::uint64_t, 16> saved{};
  omc0_stats stats{};
  for (unsigned tick = 1; tick <= 20000; ++tick)
  {
    if (link->BothReady() && !ended)
    {
      omc0_get_stats(s, &stats);
      const auto input = Input(stats.frame, seat);
      CHECK(!omc0_add_input(s, seat, &input));
    }
    CHECK(link->Step(s, ended && tick >= ended + 60 + seat * 3));
    const auto now = omc0_clock_now_us(link->Source());
    CHECK(now == tick * 1001000000ULL / 60000);
    if (link->Finished())
      break;
    int n = 0;
    for (const omc0_event* e = omc0_update(s, now, &n); n--; ++e)
    {
      switch (e->type)
      {
      case OMC0_CONNECTED:
        if (!seat)
          CHECK(!omc0_setup(s, setup, sizeof(setup), 1, 2));
        break;
      case OMC0_SETUP:
        if (seat)
        {
          CHECK(!omc0_accept(s));
          break;
        }
        CHECK(!omc0_barrier(s, e->data, e->len));
        [[fallthrough]];
      case OMC0_BARRIER:
        CHECK(!omc0_ready(s, state));
        break;
      case OMC0_START:
        link->Ready();
        break;
      case OMC0_SAVE:
        saved[e->frame % saved.size()] = state;
        break;
      case OMC0_LOAD:
        state = saved[e->frame % saved.size()];
        break;
      case OMC0_ADVANCE:
        CHECK(link->BothReady());
        if (!first_tick)
          first_tick = tick;
        state = Advance(state, e->inputs[0], e->inputs[1]);
        if (!(e->frame % EVERY))
          CHECK(!omc0_add_hash(s, e->frame, state ^ (corrupt && seat && e->frame == 90)));
        if (e->frame == LAST)
        {
          omc_result result{};
          result.final_frame = LAST;
          result.final_l1 = state;
          result.n_ports = 2;
          result.ports[0].placement = 1;
          result.ports[1].port = 1;
          result.ports[1].placement = 2;
          CHECK(!omc0_finish(s, &result));
        }
        break;
      case OMC0_DESYNC:
        CHECK(corrupt && e->frame == 90);
        ended = tick;
        break;
      case OMC0_RESULT:
        CHECK(!corrupt);
        ended = tick;
        break;
      default:
        CHECK(false);
      }
    }
    CHECK(omc0_clock_now_us(link->Source()) == now);
  }
  CHECK(ended && link->Finished());
  omc0_get_stats(s, &stats);
  CHECK(stats.rollbacks && stats.rtt_count);
  if (!corrupt)
  {
    const auto* record = omc0_session_record(s);
    CHECK(stats.checks_equal == LAST / EVERY);
    CHECK(record && omc_record_hash_count(record) == LAST / EVERY);
    std::uint64_t oracle = 7;
    for (unsigned f = 1; f <= LAST; ++f)
    {
      oracle = Advance(oracle, Input(f, 0), Input(f, 1));
      if (f % EVERY == 0)
      {
        std::uint32_t frame;
        std::uint64_t hash;
        CHECK(!omc_record_hash_at(record, f / EVERY - 1, &frame, &hash));
        CHECK(frame == f && hash == oracle);
      }
    }
  }
  std::printf("%llu %u %u %u %u %u\n", static_cast<unsigned long long>(link->Clock().Tick()),
              stats.checks_equal, stats.rollbacks, stats.rtt_median_us, stats.waits, first_tick);
}
}  // namespace

int main(int argc, char** argv)
{
  if (argc == 1)
    Clocks();
  else if (argc == 2 && std::string_view(argv[1]) == "--driver")
    DriverClock();
  else
  {
    CHECK(argc == 4);
    Seat(std::atoi(argv[1]), std::atoi(argv[2]), std::string_view(argv[3]) == "corrupt");
  }
}
