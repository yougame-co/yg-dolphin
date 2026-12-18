// Internal Find lifecycle, one owner per local seat.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once
#include "OmcKitPool.h"

namespace OmcKitPool::detail
{
class Owner
{
public:
  bool Install(Service& service, DualSearch dual);
  enum class Start { Ordinary, Pool, Failed };
  Start Begin(std::string_view target, const OmcKit::Admission& admission);
  enum class Event { Waiting, Released, Committed, Ready, Stopped, Busy };
  Event Poll(Go& go);
  void Stop(bool busy);
  void End(bool failed);
  bool Installed() const { return m_service != nullptr; }
  bool Active() const { return !m_seat.id.empty(); }
  bool HandedOff() const { return m_committed && m_hold && m_hold->handed_off && !m_ended; }
  bool RecoveringStop() const { return m_ended || (m_hold && m_hold->cancelled); }
  bool Locked() const { return m_hold.has_value(); }
  const Reservation& Held() const { return *m_hold; }

private:
  bool Publish(bool withdraw);
  void Vote(const Offer& offer, bool yes);
  void Post(std::string_view path, std::string body);
  bool Committed(const Claim& claim) const;
  void Pause(bool pause);
  bool Clear();
  Service* m_service = nullptr;
  DualSearch m_dual;
  Entry m_seat;
  OmcKit::Admission m_admission;
  std::optional<Offer> m_choice;
  std::optional<Reservation> m_hold;
  int64_t m_refresh = 0, m_recover = 0;
  bool m_paused = false, m_committed = false, m_ended = false;
};
}  // namespace OmcKitPool::detail
