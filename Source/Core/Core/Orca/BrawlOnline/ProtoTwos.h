// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <optional>
#include <string>
#include <utility>

#include "BrawlOnline/Rollback/GameplaySession.h"

namespace Orca::BoProto::Backend
{
// One per admitted Twos ticket. Only MatchOff runs on the Rooms thread. The
// old ticket's notice, timer and cancellation cannot affect its replacement.
class TwosGroup
{
public:
  using Clock = std::chrono::steady_clock;
  using Kind = Gprb::Session::TwosEndKind;
  using End = Gprb::Session::TwosEnd;

  explicit TwosGroup(std::string id) : m_id(std::move(id)) {}

  bool MatchOff(const std::string& id)
  {
    auto before = Start::Waiting;
    return !id.empty() && id == m_id && m_start.compare_exchange_strong(before, Start::Off);
  }
  bool Off() const { return m_start == Start::Off; }
  bool EnterBarrier()
  {
    auto before = Start::Waiting;
    m_start.compare_exchange_strong(before, Start::Playing);
    return !Off();
  }

  void ReadyUp(Clock::time_point now)
  {
    if (!m_until)
      m_until = now + std::chrono::seconds(45);
  }
  u8 Seconds(Clock::time_point now) const
  {
    return m_until ? static_cast<u8>(std::clamp<long long>(
                         std::chrono::ceil<std::chrono::seconds>(*m_until - now).count(), 0, 45)) :
                     0;
  }
  bool Expired(Clock::time_point now, bool ready) const
  {
    return m_until && now >= *m_until && !ready;
  }
  void Locked() { m_until.reset(); }

  static End LostPeer(u32 game, bool ready, std::string text)
  {
    return {game <= 1 || ready ? Kind::Search : Kind::Idle, std::move(text), 0};
  }
  static End Failed(u8 unheard) { return {Kind::Search, "Couldn't connect", unheard}; }

private:
  enum class Start { Waiting, Off, Playing };
  const std::string m_id;
  std::atomic<Start> m_start{Start::Waiting};
  std::optional<Clock::time_point> m_until;
};
}  // namespace Orca::BoProto::Backend
