// Joint-pool owner. The host records holds and decisions. Only the game ranks.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitPoolInternal.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "../../src/evidence.h"
#include "omc/identity.h"

namespace OmcKitPool::detail
{
// Go encoding/json, including HTML escapes, struct field order and zeroes.
constexpr char HEX[] = "0123456789abcdef";
std::string Quote(std::string_view s)
{
  std::string out = "\"";
  for (size_t i = 0; i < s.size(); ++i)
  {
    const unsigned char ch = s[i];
    switch (ch)
    {
    case '"': case '\\': out += '\\'; out += ch; break;
    case '\b': out += "\\b"; break;
    case '\f': out += "\\f"; break;
    case '\n': out += "\\n"; break;
    case '\r': out += "\\r"; break;
    case '\t': out += "\\t"; break;
    default:
      if (ch < 32 || ch == '<' || ch == '>' || ch == '&')
      {
        out += "\\u00";
        out += HEX[ch >> 4];
        out += HEX[ch & 15];
      }
      else if (ch == 0xe2 && (s.substr(i, 3) == "\xe2\x80\xa8" || s.substr(i, 3) == "\xe2\x80\xa9"))
      {
        out += s[i + 2] == '\xa8' ? "\\u2028" : "\\u2029";
        i += 2;
      }
      else
        out += ch;
    }
  }
  return out + '"';
}

std::string Wire(const Entry& e)
{
  return "{\"ID\":" + Quote(e.id) + ",\"Owner\":" + Quote(e.owner) +
         ",\"Declaration\":" + Quote(e.declaration) + ",\"Region\":" + Quote(e.region) +
         ",\"Rating\":" + std::to_string(e.rating) + ",\"Seq\":" + std::to_string(e.seq) +
         ",\"Until\":" + std::to_string(e.until) + ",\"Withdraw\":" + (e.withdraw ? "true}" : "false}");
}

std::string Wire(const Offer& offer)
{
  std::string out = "{\"ID\":" + Quote(offer.id) + ",\"Member\":" +
                    Quote(offer.member) + ",\"Roster\":[";
  for (const Entry& e : offer.roster)
  {
    if (out.back() != '[')
      out += ',';
    out += Wire(e);
  }
  return out + "],\"Until\":" + std::to_string(offer.until) + "}";
}

namespace
{
std::string Ballot(const Offer& offer, const Entry& seat, bool yes)
{
  return "{\"Offer\":" + Wire(offer) + ",\"Seat\":" +
         Quote(seat.id) + ",\"Yes\":" + (yes ? "true}" : "false}");
}

std::string Message(std::string_view path, const std::string& member, const std::string& body)
{
  return "[\"pool-proof-1\"," + Quote(path) + "," + Quote(member) + "," + body + "]";
}

constexpr double INF = std::numeric_limits<double>::infinity();
double Distance(const Profile& a, const Profile& b, const std::string& name, const Attribute& rule)
{
  const auto x = a.values.find(name), y = b.values.find(name);
  if (x == a.values.end() || y == b.values.end() || x->second.index() != y->second.index())
    return INF;
  if (rule.match == Attribute::Close)
  {
    const double* n = std::get_if<double>(&x->second);
    if (!n)
      return INF;
    const double gap = std::abs(*n - std::get<double>(y->second));
    return gap <= rule.within ? 0 : gap;
  }
  if (rule.match == Attribute::Overlap)
  {
    const auto* set = std::get_if<Set>(&x->second);
    if (!set)
      return INF;
    for (const auto& v : *set)
      if (std::get<Set>(y->second).contains(v))
        return 0;
    return 1;
  }
  return (x->second == y->second) == (rule.match == Attribute::Same) ? 0 : 1;
}

using Score = std::vector<double>;
std::optional<Score> Rank(Service& service, const Entry& self, const Offer& offer, int64_t now,
                          int64_t& since)
{
  if (offer.id.empty() || offer.member.empty() || offer.until <= now || offer.until > now + 5000 ||
      offer.roster.size() < 2)
    return {};
  std::vector<Profile> profiles;
  Set seen, overlaps;
  size_t anchor = offer.roster.size();
  bool reciprocal = false;
  for (const auto& e : offer.roster)
  {
    if (e.id.empty() || e.owner.empty() || e.declaration.empty() || e.withdraw || e.seq <= 0 ||
        e.until < offer.until || !seen.insert(e.id).second)
      return {};
    auto p = service.Describe(e);
    if (!p || p->declaration != e.declaration || p->blocked || p->players != offer.roster.size() ||
        p->pool.empty() || (p->ping_ms && (!std::isfinite(*p->ping_ms) || *p->ping_ms < 0)))
      return {};
    if (e == self)
    {
      anchor = profiles.size();
      if (p->since > 0 && (!since || p->since < since))
        since = p->since;
      p->since = since;
    }
    reciprocal |= e.owner == offer.member;
    profiles.push_back(std::move(*p));
  }
  if (!reciprocal || anchor == profiles.size())
    return {};
  const Profile& me = profiles[anchor];
  for (size_t i = 0; i < profiles.size(); ++i)
  {
    const Profile& p = profiles[i];
    const Entry& e = offer.roster[i];
    if (p.pool != me.pool || p.engine_release != me.engine_release)
      return {};
    if (i != anchor && (p.max_ping_ms || me.max_ping_ms) &&
        (!p.ping_ms || *p.ping_ms > std::min(p.max_ping_ms.value_or(INF), me.max_ping_ms.value_or(INF))))
      return {};
    // Every owner's limits apply against every other seat, including
    // pairs that do not contain the local player.
    for (size_t j = 0; j < profiles.size(); ++j)
    {
      if (i == j)
        continue;
      const auto& other = offer.roster[j];
      if (std::abs(double(e.rating) - other.rating) > p.max_gap.value_or(INF) ||
          (p.require_build && p.build != profiles[j].build) ||
          (p.require_region && e.region != other.region))
        return {};
      for (const auto& [name, rule] : p.attributes)
      {
        if (!rule.require)
          continue;
        if (rule.match == Attribute::Overlap)
          overlaps.insert(name);
        else if (Distance(p, profiles[j], name, rule) != 0)
          return {};
      }
    }
  }
  // Pairwise intersections do not imply a common stage for the roster.
  for (const auto& name : overlaps)
  {
    Set common;
    for (const auto& p : profiles)
    {
      const auto it = p.values.find(name);
      const Set* values = it == p.values.end() ? nullptr : std::get_if<Set>(&it->second);
      if (!values)
        return {};
      if (&p == &profiles.front())
        common = *values;
      else
        std::erase_if(common, [&](const auto& v) { return !values->contains(v); });
      if (common.empty())
        return {};
    }
  }
  auto priorities = me.prefer;
  for (const auto& [name, rule] : me.attributes)
    if (!rule.require && std::find(priorities.begin(), priorities.end(), name) == priorities.end())
      priorities.push_back(name);
  const auto window = [now](const Profile& p) {
    const double waited = p.since > 0 ? std::max(0.0, double(now) - p.since) : 0;
    return p.window + p.widen * waited / 60000;
  };
  Score score;
  for (const auto& name : priorities)
  {
    double total = 0;
    for (size_t j = 0; j < profiles.size(); ++j)
    {
      if (j == anchor)
        continue;
      const Profile& p = profiles[j];
      const Entry& e = offer.roster[j];
      if (name == "rating")
      {
        const double gap = std::abs(double(self.rating) - e.rating);
        if (gap > std::max(window(me), window(p)))
          total += gap;
      }
      else if (name == "build")
        total += me.build != p.build;
      else if (name == "region")
        total += self.region != e.region;
      else if (name == "speed")
        total += p.ping_ms.value_or(INF);
      else if (auto it = me.attributes.find(name); it != me.attributes.end())
        total += Distance(me, p, name, it->second);
    }
    score.push_back(total);
  }
  return score;
}
}  // namespace

void Owner::Post(std::string_view path, std::string body)
{
  const auto signature = m_service->Sign(Message(path, m_seat.owner, body));
  m_service->Post(path, m_seat.owner, std::move(body), signature);
}

bool Owner::Publish(bool withdraw)
{
  const int64_t now = m_service->Now();
  // Rooms retires expired aliases permanently. A long outage or recovery
  // starts a new listing rather than refreshing the expired ID.
  if (!withdraw && (m_seat.id.empty() || now >= m_seat.until))
  {
    char alias[33];
    if (omc_random_id(alias))
      return false;
    m_seat.id = alias;
    m_seat.seq = 0;
  }
  ++m_seat.seq;
  m_seat.until = now + 30000;
  m_seat.withdraw = withdraw;
  Post("/entries", Wire(m_seat));
  m_refresh = now + 10000;
  return true;
}

void Owner::Vote(const Offer& offer, bool yes)
{
  Post("/votes", Ballot(offer, m_seat, yes));
}

bool Owner::Committed(const Claim& c) const
{
  if (c.votes.size() != c.offer.roster.size())
    return false;
  for (const auto& e : c.offer.roster)
  {
    const auto sig = c.votes.find(e.id);
    const auto bytes = Message("/votes", e.owner, Ballot(c.offer, e, true));
    if (sig == c.votes.end() || omc_verify(m_service->PublicKey(e.owner).data(), "",
                                          bytes.data(), bytes.size(), sig->second.data()))
      return false;
  }
  return true;
}

void Owner::Pause(bool pause)
{
  if (!m_dual.pause || m_other_done || m_paused == pause)
    return;
  m_paused = pause;
  (pause ? m_dual.pause : m_dual.resume)();
}

bool Owner::Install(Service& service, DualSearch dual)
{
  std::optional<Reservation> saved;
  if (Active() || bool(dual.pause) != bool(dual.resume) || !service.Load(saved))
    return false;
  if (saved && (saved->seat.id.empty() || saved->offer.id.empty() ||
                std::find(saved->offer.roster.begin(), saved->offer.roster.end(), saved->seat) ==
                    saved->offer.roster.end()))
    return false;
  m_service = &service;
  m_installed = std::move(dual);
  m_dual = m_installed;
  if (saved)
  {
    m_hold = std::move(saved);
    m_seat = m_hold->seat;
    m_admission = m_hold->admission;
    m_since = m_hold->since;
    if (!m_hold->cancelled && !m_hold->handed_off)
      Pause(true);
  }
  return true;
}

Owner::Start Owner::Begin(std::string_view target, const OmcKit::Admission& admission)
{
  if (Active())
    return Start::Failed;
  if (!m_service)
    return Start::Ordinary;
  auto seat = m_service->Select(target, admission);
  if (!seat)
    return Start::Ordinary;
  if (seat->owner.empty() || seat->declaration.empty())
    return Start::Failed;
  m_dual = m_installed;
  m_admission = admission;
  m_since = m_service->Now();
  m_seat = std::move(*seat);
  m_seat.id.clear();
  if (!Publish(false))
    return Start::Failed;
  if (m_service->Failed())
  {
    Clear();
    return Start::Failed;
  }
  return Start::Pool;
}

// Keep the lock through failed storage operations, including a failed erase.
bool Owner::Clear()
{
  if (m_hold && !m_service->Save(std::nullopt))
    return false;
  m_hold.reset();
  m_choice.reset();
  m_seat = {};
  m_paused = m_committed = m_ended = m_other_done = m_requeue = false;
  m_refresh = m_recover = m_since = 0;
  return true;
}

void Owner::Exit(bool failed)
{
  if (m_service->SignedExit())
    Post(failed ? "/didnt-start" : "/exit",
         "{\"ID\":" + Quote(m_hold->offer.id) + ",\"Seat\":" + Quote(m_seat.id) + "}");
  if (failed)
    m_service->Reply(m_hold->offer, "didnt-start");
}

void Owner::End(bool failed)
{
  // Record a lost race before queueing the reliable release. On restart
  // handed_off alone would otherwise recover it as a normal exit.
  if (failed && !m_hold->cancelled)
  {
    m_hold->cancelled = true;
    m_service->Save(m_hold);
  }
  Exit(failed);
  m_ended = true;
  Clear();
}

bool Owner::ServerBusy() const
{
  return m_hold && !m_hold->cancelled && !m_other_done && !m_dual.pause &&
         m_dual.still_here && !m_dual.still_here();
}

void Owner::Connected()
{
  if (m_other_done)
    return;
  m_other_done = true;
  m_paused = false;
  if (m_dual.leave)
    m_dual.leave();  // can report Busy if the atomic generation check lost
}

void Owner::Recover(int64_t now)
{
  if (now < m_recover)
    return;
  const int64_t until = now + 10000;
  const auto proof = Message("/claims/" + m_hold->offer.id, m_seat.owner,
                             "{\"Until\":" + std::to_string(until) + "}");
  m_service->Recover(m_hold->offer.id, until, m_service->Sign(proof));
  m_recover = now + 500;
}

Owner::Event Owner::Requeue(bool report_failure)
{
  // A failed start releases pending seats. An owner that confirmed go
  // still owes its own exit. The host retired every alias at commit.
  if (!m_requeue)
    Exit(report_failure);
  m_requeue = true;
  m_committed = false;
  if (!m_service->Save(std::nullopt))
    return Event::Released;  // leave the driver now, retry storage before relisting
  m_hold.reset();
  m_requeue = false;
  m_recover = 0;
  if (!m_other_done)
    Pause(false);
  m_seat.id.clear();
  return Publish(false) ? Event::Released : Event::Stopped;
}

void Owner::Stop(bool busy)
{
  if (!Active() || m_ended)
    return;
  if (m_requeue)
  {
    m_ended = true;
    Clear();
    return;
  }
  if (m_committed)
    return End(true);
  if (m_hold)
  {
    // A yes may already have committed. Withdrawal can cancel a hold,
    // but only recovery tells us which happened.
    if (!m_hold->cancelled)
    {
      m_hold->cancelled = true;
      m_service->Save(m_hold);
      if (busy)
        m_service->Reply(m_hold->offer, "busy");
      else if (m_paused && m_dual.leave)
        m_dual.leave();
      Publish(true);
    }
    return;
  }
  if (busy)
  {
    // The other matchmaker can win between two polls, before we have
    // chosen or even seen the offer. Tell each proposer exactly once.
    Set sent;
    const auto reply = [&](const Offer& offer, bool held) {
      if (std::find(offer.roster.begin(), offer.roster.end(), m_seat) == offer.roster.end())
        return;
      if (held)
        Vote(offer, false);
      if (sent.insert(offer.id).second)
        m_service->Reply(offer, "busy");
    };
    const auto inbox = m_service->Read(m_seat);
    if (inbox.claim && inbox.claim->status == "held")
      reply(inbox.claim->offer, true);
    if (m_choice)
      reply(*m_choice, false);
    for (const auto& offer : inbox.offers)
      reply(offer, false);
  }
  if (m_paused && !busy && m_dual.leave)
    m_dual.leave();
  Publish(true);
  Clear();
}

Owner::Event Owner::Poll(Go& go)
{
  if (m_ended)
    return Clear() ? Event::Stopped : Event::Waiting;
  if (m_requeue)
    return Requeue();
  const int64_t now = m_service->Now();
  if (m_committed)
  {
    const auto decision = m_service->Read(m_seat).claim;
    if (decision && decision->offer == m_hold->offer && decision->status == "cancelled")
      return Requeue();
    Recover(now);
    if (m_hold->handed_off)
      return Event::Waiting;
    if (auto ready = m_service->TakeGo(m_hold->offer))
    {
      const auto& entries = m_hold->offer.roster;
      bool matches = entries.size() == 2;
#if OMC_KIT_V4
      if (ready->group)
      {
        const auto& c = *ready->group;
        matches = c.roster.n_peers == entries.size() && c.local_peer < entries.size() &&
                  entries[c.local_peer].id == m_hold->seat.id;
      }
#endif
      m_hold->handed_off = true;
      if (!matches || !m_service->Save(m_hold))
      {
#if OMC_KIT_V4
        if (ready->group && ready->links.done)
          ready->links.done(ready->links.ctx);
        else
#endif
        if (ready->link.done)
          ready->link.done(ready->link.ctx);
        End(true);
        return Event::Stopped;
      }
      go = std::move(*ready);
      return Event::Ready;
    }
    if (m_service->Failed())
    {
      End(true);
      return Event::Stopped;
    }
    return Event::Waiting;
  }
  const auto inbox = m_service->Read(m_seat);
  const auto& c = inbox.claim;
  if (!m_hold && m_service->Failed())
  {
    Stop(false);
    return Event::Stopped;
  }
  if (m_hold)
  {
    // A stale, unrelated or malformed decision never releases the seat.
    if (c && c->offer == m_hold->offer)
    {
      if (c->status == "committed" && Committed(*c))
      {
        m_committed = true;  // commit atomically consumes the host listing
        if (m_hold->cancelled || m_hold->handed_off)
        {
          End(m_hold->cancelled);
          return Event::Stopped;
        }
        if (m_dual.pause || !m_dual.still_here)
          Connected();
        return Event::Committed;
      }
      if (c->status == "expired" || c->status == "declined" || c->status == "cancelled")
      {
        if (c->status == "cancelled" && c->reason == "failed_start")
        {
          if (!m_hold->cancelled)
            return Requeue();
          Exit(false);
        }
        if (m_hold->cancelled)
        {
          m_ended = true;  // a signed exit may not have been acknowledged yet
          return Clear() ? Event::Stopped : Event::Waiting;
        }
        if (!m_service->Save(std::nullopt))
          return Event::Waiting;
        m_hold.reset();
        Pause(false);
        if (now >= m_refresh)
          Publish(false);
        return Event::Released;
      }
    }
    if (now >= m_recover)
    {
      if (c && c->offer == m_hold->offer && c->status == "held" && !m_hold->cancelled &&
          now < c->offer.until && !c->votes.contains(m_seat.id))
        Vote(c->offer, true);  // identical retry after a dropped POST
      Recover(now);
    }
    return Event::Waiting;
  }

  if (m_choice && (now >= m_choice->until ||
                   (c && c->offer == *m_choice && (c->status == "expired" ||
                    c->status == "declined" || c->status == "cancelled"))))
  {
    m_choice.reset();
    Pause(false);
  }
  const bool held = c && c->status == "held" &&
      std::find(c->offer.roster.begin(), c->offer.roster.end(), m_seat) != c->offer.roster.end();
  // A host hold wins a tie. On a direct proposal choose at most once until
  // that choice expires. Recheck all runtime limits just before the yes.
  const Offer* best = nullptr;
  std::optional<Score> score;
  const auto consider = [&](const Offer& offer) {
    if (m_choice && offer != *m_choice)
      return;
    auto next = Rank(*m_service, m_seat, offer, now, m_since);
    if (next && (!score || *next < *score))
    {
      best = &offer;
      score = std::move(next);
    }
  };
  if (held)
    consider(c->offer);
  for (const auto& offer : inbox.offers)
    consider(offer);
  if (held && (!best || *best != c->offer))
    Vote(c->offer, false);

  if (best && (!m_choice || held))
  {
    const auto& offer = *best;
    Pause(true);
    if (!m_other_done && m_dual.still_here && !m_dual.still_here())
    {
      if (held && offer == c->offer)
        Vote(offer, false);
      m_service->Reply(offer, "busy");
      Publish(true);
      Clear();
      return Event::Busy;
    }
    if (!held || offer != c->offer)
    {
      if (!m_choice)
      {
        m_choice = offer;
        const auto proof = Message("/choices", m_seat.owner, Ballot(offer, m_seat, true));
        m_service->Choose(offer, m_service->Sign(proof));
      }
      return Event::Waiting;
    }
    m_choice.reset();
    m_hold = Reservation{m_seat, offer, m_admission, false, false, m_since};
    if (!m_service->Save(m_hold))
    {
      m_hold.reset();
      Vote(offer, false);
      Pause(false);
      return Event::Waiting;
    }
    Vote(offer, true);
    m_recover = now + 500;
  }
  else if (!m_choice && now >= m_refresh)
    Publish(false);
  return Event::Waiting;
}
}  // namespace OmcKitPool::detail
