// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/MatchSet.h"

#include <algorithm>

#include <mbedtls/base64.h>
#include <picojson.h>

#include "Core/Omc/QueueRules.h"

namespace Omc
{
namespace
{
bool NumberIs(const picojson::value& v, double expected)
{
  return v.is<double>() && v.get<double>() == expected;
}

bool TextIs(const picojson::value& v, std::string_view expected)
{
  return v.is<std::string>() && v.get<std::string>() == expected;
}

std::string GamesJson(const std::vector<u8>& games)
{
  std::string out = "[";
  for (u8 slot : games)
  {
    if (out.size() > 1)
      out += ',';
    out += static_cast<char>('0' + slot);
  }
  return out + "]";
}
}  // namespace

bool MatchSet::Begin(OnlineMode mode, int local, const std::string& grant, u64 epoch_ms,
                     u64 now_us)
{
  *this = {};
  m_needed = Info(mode).wins_needed;
  if (local == 0 || local == 1)
    m_local = static_cast<u8>(local);
  if (!Ranked())
    return true;
  picojson::value v;
  if (local < 0 || local > 1 || !picojson::parse(v, grant).empty() || !v.is<picojson::object>() ||
      !v.get("id").is<std::string>() || !QueueRules::ValidProposal(v.get("id").get<std::string>()) ||
      !NumberIs(v.get("winsRequired"), m_needed) || !NumberIs(v.get("bestOf"), 3) ||
      !v.get("expires").is<double>())
  {
    m_status = Status::Void;
    return false;
  }
  const u64 lifetime = QueueRules::SetLifetimeMs(v.get("expires").get<double>(), epoch_ms);
  if (!lifetime)
  {
    m_status = Status::Void;
    return false;
  }
  m_deadline = now_us + lifetime * 1000;
  m_id = v.get("id").get<std::string>();
  steps.Begin(m_local, 1, -1, m_last_stages);
  return true;
}

bool MatchSet::Game(const omc_receipt& r, u8 stage)
{
  if (m_needed == 1 || Ended() || r.kind != OMC_COMPLETE || r.signed_by != 3 ||
      r.count <= m_count || r.n_ports != 2 || r.result.n_ports != 2)
    return false;
  std::array<u8, 2> place{};
  for (int i = 0; i < 2; ++i)
  {
    const auto& p = r.result.ports[i];
    if (p.port > 1 || p.placement < 1 || p.placement > 2 || place[p.port] ||
        r.ports[i].port != p.port || r.ports[i].machine != p.port)
      return false;
    place[p.port] = p.placement;
  }
  if ((place[0] != 1 && place[1] != 1) || (Ranked() && r.count != m_count + 1))
    return false;
  m_count = r.count;
  m_repeat = place[0] == place[1];
  if (!m_repeat)
  {
    m_winner = place[0] == 1 ? 0 : 1;
    m_last_stages[m_winner] = stage;
    ++m_wins[m_winner];
    if (Ranked())
    {
      m_games.push_back(static_cast<u8>(m_winner));
      if (m_wins[m_winner] == m_needed)
        m_status = Status::Pending;
    }
    locked = {};
  }
  if (Ranked() && !Ended())
    steps.Begin(m_local, m_count + 1, m_winner, m_last_stages, m_repeat);
  return true;
}

void MatchSet::Desync(u8 stage)
{
  if (!Ranked() || Ended())
    return;
  if (++m_desyncs == 3)
  {
    m_status = Status::Void;
    m_reason = "Game cancelled";
    return;
  }
  m_repeat = true;
  ++m_count;
  steps.Begin(m_local, m_count + 1, m_winner, m_last_stages, false, stage);
}

std::string MatchSet::Score() const
{
  const std::string score = std::to_string(m_wins[m_local]) + " - " + std::to_string(m_wins[1 - m_local]);
  switch (m_status)
  {
  case Status::Confirmed:
    return (m_winner == m_local ? "You won the set  " : "You lost the set  ") + score;
  case Status::Pending:
    return "Confirming set  " + score;
  case Status::Void:
    return m_reason.empty() ? "Set didn't count" : m_reason;
  case Status::NoAnswer:
    return "This set couldn't be confirmed, so it won't count.";
  default:
    return (m_repeat ? "Draw  " : "Set  ") + score;
  }
}

std::string MatchSet::SigningText() const
{
  return "[\"omc set1\",\"" + m_id + "\"," + GamesJson(m_games) + "]";
}

std::string MatchSet::Report(const omc_identity* me, u64 now_us)
{
  if (m_status != Status::Pending || m_sent || Expire(now_us))
    return {};
  const auto text = SigningText();
  std::array<u8, 64> sig{};
  std::array<u8, 89> base64{};
  size_t n = 0;
  // The canonical JSON already includes the signature domain. No prefix or trailing NUL.
  if (!me || omc_sign(&me->session, "", text.data(), text.size(), sig.data()) ||
      mbedtls_base64_encode(base64.data(), base64.size(), &n, sig.data(), sig.size()) || n != 88)
    return Abort();
  m_sent = true;
  return "{\"t\":\"set-report\",\"id\":\"" + m_id + "\",\"games\":" + GamesJson(m_games) +
         ",\"sig\":\"" + std::string(reinterpret_cast<const char*>(base64.data()), n) + "\"}";
}

bool MatchSet::Expire(u64 now_us)
{
  if (!Ranked() || (Ended() && m_status != Status::Pending) || now_us < m_deadline)
    return false;
  m_status = Status::NoAnswer;
  return true;
}

void MatchSet::Disconnect(bool peer, bool link_lost)
{
  if (!Ranked() || Ended())
    return;
  m_link_lost = link_lost;
  m_disconnected = peer && (m_count || steps.Turn().kind == SetTurn::Kind::Done ||
                            steps.Turn().allowed != 0);
  if (m_disconnected)
    m_reason = "DISCONNECTED";
  m_status = Status::Void;
}

std::string MatchSet::Abort()
{
  if (m_sent || m_id.empty() || m_link_lost || m_status == Status::NoAnswer)
    return {};
  m_status = Status::Void;
  m_sent = true;
  return "{\"t\":\"set-abort\",\"id\":\"" + m_id + "\"}";
}

void MatchSet::Reply(const std::string& frame, u64 now_us)
{
  if (!Ranked() || (Ended() && m_status != Status::Pending))
    return;
  picojson::value v;
  if (!frame.empty() && picojson::parse(v, frame).empty() && v.is<picojson::object>() &&
      TextIs(v.get("t"), "set-result") && TextIs(v.get("id"), m_id))
  {
    if (TextIs(v.get("status"), "void"))
    {
      m_reason = "Set didn't count. Results didn't agree or were missing.";
      m_status = Status::Void;
      m_sent = true;
      return;
    }
    if (m_status == Status::Pending && m_sent && TextIs(v.get("status"), "confirmed"))
    {
      const bool agrees = (!v.contains("winner") || NumberIs(v.get("winner"), m_winner)) &&
                          (!v.contains("games") || v.get("games").serialize() == GamesJson(m_games));
      m_status = agrees ? Status::Confirmed : Status::Void;
      if (!agrees)
        m_reason = "Set didn't count. Results didn't agree.";
      return;
    }
  }
  Expire(now_us);
}
}  // namespace Omc
