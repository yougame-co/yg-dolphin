// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>

namespace Orca::BoProto
{
struct LinkTiming
{
  double ping_ms = 0;
  double jitter_ms = 0;
  std::optional<bool> behind;
  bool sleep_poll = false;
};

struct Pace
{
  double speed = 1;
  bool advance = false;
  bool behind = false;
};

class TimeSync
{
public:
  using Clock = std::chrono::steady_clock;
  static constexpr double FRAME_US = 1001000.0 / 60;

  // Record once per new local input, even if the game stalls or rolls back.
  void Sample(int port, int input_frame, std::int8_t local, std::int8_t remote);
  void Remove(int port) { m_history.at(port) = {}; }
  double FramesAhead() const;
  // link is the worst active link. behind is true if any peer is late or omitted it.
  Pace Update(int frame, Clock::time_point now, int delay, const LinkTiming& link, bool own_late);
  static double Speed(double gap);
  // Following a slower peer's speed (her follow rule), for logs.
  bool Following() const { return m_following; }
  // The port FramesAhead reads: its averaged local and remote advantages (GekkoNet's avg_local and
  // avg_remote), and catch-up frames still to run.
  double AverageLocal() const;
  double AverageRemote() const;
  int CatchUpLeft() const { return m_catch_up; }
  double PeerFps() const { return m_peer_fps; }

private:
  struct History
  {
    std::array<int, 26> differences{};
    int sum = 0;
    // GekkoNet's two averages, kept apart for the logs (differences is their difference).
    std::array<int, 26> local{}, remote{};
    int local_sum = 0, remote_sum = 0;
    bool active = false;
  };
  std::array<History, 4> m_history{};
  int m_last_frame = -1;
  int m_last_interval = -1;
  Clock::time_point m_previous{};
  double m_previous_gap = 0;
  int m_late = 0;
  int m_catch_up = 0;
  double m_peer_fps = 0;
  bool m_following = false;
  double m_follow_speed = 1;
  int m_release = 0;
  Pace m_pace;
};
}  // namespace Orca::BoProto
