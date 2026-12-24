// Internal Find lifecycle, one owner per local seat.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once
#include "OmcKitPool.h"

#include <utility>

namespace OmcKitPool::detail
{
std::string Wire(const Entry&);
std::string Wire(const Offer&);
Offer ParseOffer(const char* json);  // native pool, untrusted until member->Offer
std::string Quote(std::string_view);

class Owner
{
public:
  void Idle() { if (m_service && !Active()) m_service->Idle(); }
  void Shutdown() { if (m_service) m_service->Shutdown(); }
  bool Install(Service& service, DualSearch dual);
  enum class Start { Ordinary, Pool, Failed };
  Start Begin(std::string_view target, const OmcKit::Admission& admission);
  // For this search only. A subsequent standalone Find keeps the installed policy.
  void Follow(DualSearch dual) { m_dual = std::move(dual); }
  enum class Event { Waiting, Released, Committed, Ready, Stopped, Busy };
  Event Poll(Go& go);
  bool ServerBusy() const;
  void Connected();
  Event PeerLeft() { return Requeue(true); }
  Event VoidMatch() { return Requeue(false); }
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
  void Recover(int64_t now);
  void Exit(bool failed);
  Event Requeue(bool report_failure = false);
  bool Committed(const Claim& claim) const;
  void Pause(bool pause);
  bool Clear();
  Service* m_service = nullptr;
  DualSearch m_installed, m_dual;
  Entry m_seat;
  OmcKit::Admission m_admission;
  std::optional<Offer> m_choice;
  std::optional<Reservation> m_hold;
  int64_t m_refresh = 0, m_recover = 0, m_since = 0;
  bool m_other_done = false, m_requeue = false;
  bool m_paused = false, m_committed = false, m_ended = false;
};
}  // namespace OmcKitPool::detail
