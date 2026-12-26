// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitEvents.h"
#include "OmcKitPacing.h"
#include "ring/check.h"

using namespace OmcKit;

static void Results()
{
  auto* record = omc_record_new();
  CHECK(record);
  auto check = [&](uint8_t ports, std::string_view expected) {
    const auto text = detail::SinglesResult(record, ports, "Match over");
    std::any setup;
    detail::DriverNote("meeting", "", true, {}, setup);
    detail::DriverNote("playing", "", true, {}, setup);
    detail::DriverNote("over", text, true, {}, setup, "", OMC_END_RESULT);
    const auto end = detail::MatchEnd();
    CHECK(end.outcome.text == expected && end.outcome.reason == "ended" && !end.ResumeQueue());
    CHECK(detail::game.text == expected && detail::game.driver == DriverState::Over);
  };
  check(1, "Match over");  // a proposal alone has no agreed record
  omc_result r{};
  r.n_ports = 2;
  r.ports[0] = {0, 1, 1, 0};
  r.ports[1] = {1, 2, 0, 0};
  CHECK(!omc_record_set_result(record, &r));
  check(1, "You won");
  check(2, "Your opponent won");
  check(3, "Match over");
  std::swap(r.ports[0], r.ports[1]);
  r.ports[0].placement = 1;
  r.ports[1].placement = 2;
  CHECK(!omc_record_set_result(record, &r));
  check(1, "Your opponent won");
  check(2, "You won");
  r.ports[1].placement = 1;
  CHECK(!omc_record_set_result(record, &r));
  check(2, "Draw");
  r.ports[0].port = r.ports[1].port;
  CHECK(!omc_record_set_result(record, &r));
  check(1, "Match over");
  omc_record_free(record);
}

static void Wait()
{
  using namespace std::chrono_literals;
  const auto start = FrameWait::Clock::time_point{};
  FrameWait wait;
  CHECK(!wait.Due(start));
  CHECK(!wait.Due(start + 999ms));
  CHECK(wait.Due(start + 1s));
  CHECK(!wait.Due(start + 1249ms));
  CHECK(wait.Due(start + 1250ms));
  CHECK(wait.Due(start + 6904ms));
  CHECK(!FrameWait{}.Due(start + 6905ms));  // another boundary, no stale wait
}

int main(int argc, char** argv)
{
  if (argc == 1 || std::string_view(argv[1]) == "result")
    Results();
  if (argc == 1 || std::string_view(argv[1]) == "wait")
    Wait();
}
