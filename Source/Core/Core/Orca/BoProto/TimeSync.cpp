// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/TimeSync.h"

#include <algorithm>
#include <utility>

namespace Orca::BoProto
{
void TimeSync::Sample(int port, int input_frame, std::int8_t local, std::int8_t remote)
{
  if (port < 0 || port >= 4 || input_frame < 0)
    return;
  auto& h = m_history[port];
  h.active = true;
  auto& sample = h.differences[input_frame % h.differences.size()];
  h.sum -= sample;
  sample = local - remote;
  h.sum += sample;
}

double TimeSync::FramesAhead() const
{
  double most = 0, least = 0;
  bool found = false;
  for (const auto& h : m_history)
  {
    if (!h.active)
      continue;
    const double gap = h.sum / (2.0 * h.differences.size());
    most = found ? std::max(most, gap) : gap;
    least = found ? std::min(least, gap) : gap;
    found = true;
  }
  return most > 0.5 ? most : least;
}

double TimeSync::Speed(double gap)
{
  const double offset = gap * FRAME_US;
  if (offset > -250 && offset < 8000)
    return 1;
  return 1 - std::clamp(gap / 3, -1.0, 1.0) * (gap < 0 ? 0.01 : 0.005);
}

Pace TimeSync::Update(int frame, Clock::time_point now, int delay, const LinkTiming& link,
                      bool own_late)
{
  m_pace.advance = false;
  if (frame <= m_last_frame)
    return m_pace;
  m_last_frame = frame;
  m_late += own_late;
  if (frame % 30 == 0)
  {
    const double gap = FramesAhead();
    const double change = gap - std::exchange(m_previous_gap, gap);
    const double elapsed = std::chrono::duration<double>(now - m_previous).count();
    const int frames = frame - m_last_interval;
    const int late = std::exchange(m_late, 0);
    if (frame > 120 && m_last_interval >= 0 && elapsed > 0)
    {
      m_pace.behind = late * 2 > frames;
      const double fps = std::max(0.0, (frames - change) / elapsed);
      m_peer_fps = m_peer_fps > 0 ? (m_peer_fps + fps) / 2 : fps;
      const double target = link.ping_ms > 0 ?
                                std::clamp((link.ping_ms / 2 + link.jitter_ms) * 1000 / FRAME_US -
                                               delay, 0.5, 2.5) :
                                1.0;
      const double over = gap - target;
      const bool peer_late = link.behind.value_or(true);
      if (!m_following && peer_late && over > 1 && change >= -0.25 && !m_pace.behind)
      {
        m_following = true;
        m_follow_speed = 1;
        m_release = 0;
      }
      if (m_following)
      {
        const double peer_speed = m_peer_fps * FRAME_US / 1e6;
        const double want = peer_speed - std::clamp(over, -1.0, 4.0) * 0.02;
        m_follow_speed = std::clamp(
            std::clamp(want, m_follow_speed - 0.05, m_follow_speed + 0.05), 0.5, 1.0);
        if (!peer_late || (peer_speed >= 1 && m_follow_speed >= 1 && over <= 0))
          ++m_release;
        else
          m_release = 0;
        if (m_release >= 4)
          m_following = false;
      }
    }
    m_last_interval = frame;
    m_previous = now;
    m_pace.speed = m_following ? m_follow_speed : Speed(gap);
    if (frame > 120 && gap * FRAME_US < -(FRAME_US + 10000))
      m_catch_up = std::min(static_cast<int>(-gap - 10000 / FRAME_US) + 1, 3);
  }
  if (m_catch_up && frame % 5 == 0)
  {
    --m_catch_up;
    m_pace.advance = true;
  }
  return m_pace;
}
}  // namespace Orca::BoProto
