// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <string_view>

#include <picojson.h>

namespace Orca::BoProto
{
// One exchange per engine launch. The platform thread owns negotiation and the deadline.
// The core's login watcher takes the object once, and can race a sign-out.
class Account
{
public:
  using Clock = std::chrono::steady_clock;
  ~Account();

  void Begin();
  void Offered(Clock::time_point now);
  std::string_view Agree(bool agreed, Clock::time_point now);
  std::string_view Command(std::string& line, Clock::time_point now);
  std::string_view Tick(Clock::time_point now);
  void Drop();

  bool Waiting() const;
  bool InMemory() const;
  bool SignedIn() const;
  // The app agreed to hand over an account, then none arrived (timeout, bad data, a drop before
  // it came, or a withdrawn agreement). Identity then uses the linked sign-in file, as with Legacy.
  bool FellBack() const;
  bool Take(picojson::value& root);

private:
  enum class State
  {
    Legacy,
    Starting,
    Offered,
    Requested,
    Received,
    SignedOut,
  };
  std::atomic<State> m_state{State::Legacy};
  std::atomic<bool> m_fell_back{false};
  Clock::time_point m_deadline{};
  std::mutex m_mutex;
  picojson::value m_root;
};

Account& AppAccount();
void WipeAccountString(std::string& value);
void WipeAccountJson(picojson::value& value);
}  // namespace Orca::BoProto
