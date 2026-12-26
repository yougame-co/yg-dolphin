// How long, and whether at all, a feed may be sent that somebody else decides about: a room that knows whether
// anyone is watching and whether both players still allow it (docs/LIVE.md). Any thread.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>

namespace OmcKit
{
class LivePermit
{
public:
  using Clock = std::chrono::steady_clock;
  static constexpr std::chrono::seconds MOST{60};  // one word from the room never counts for longer

  // From now on, in place of what was left. A withdrawn permit stays withdrawn.
  void Allow(std::chrono::seconds time)
  {
    until = (Clock::now() + (std::clamp)(time, std::chrono::seconds(0), MOST)).time_since_epoch().count();
  }
  // A player said no: the feed is closed for everyone, for good.
  void Withdraw() { withdrawn = true; }
  bool Withdrawn() const { return withdrawn; }
  // Whether a byte may go out now. When the time runs out the feed only pauses.
  bool Open(Clock::time_point now = Clock::now()) const
  {
    return !withdrawn && now.time_since_epoch().count() < until;
  }

private:
  std::atomic<Clock::rep> until{(Clock::time_point::min)().time_since_epoch().count()};
  std::atomic<bool> withdrawn{false};
};
}  // namespace OmcKit
