// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/MatchSet.h"

#include <algorithm>

#include <mbedtls/base64.h>
#include <picojson.h>

#include "Core/Omc/QueueRules.h"
#include "Core/Orca/Engine/StrictJson.h"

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

// go.cup.games counts the entire match. The receipt counter belongs to this link
// only, so a replacement connection starts at receipt 1 even in game five.
bool MatchSet::RestoreCup(const std::string& cup)
{
  picojson::value data;
  if (!picojson::parse(data, cup).empty() || !data.is<picojson::object>() ||
      !data.get("games").is<picojson::array>())
    return false;
  // go.cup.live alone authorizes this connection. A bad address never rejects a game.
  const auto& live = data.get("live");
  if (live.is<std::string>() && live.get<std::string>().size() <= 200)
    m_live_base = live.get<std::string>();
  if (data.contains("names"))
  {
    const auto& names = data.get("names");
    if (!names.is<picojson::array>() || names.get<picojson::array>().size() != 2)
      return false;
    for (size_t i = 0; i < 2; ++i)
    {
      const auto& name = names.get<picojson::array>()[i];
      if (!name.is<std::string>())
        return false;
      m_names[i] = name.get<std::string>();
    }
  }
  const auto& games = data.get("games").get<picojson::array>();
  if (games.size() > 2u * (m_needed - 1))
    return false;
  for (const auto& game : games)
  {
    if (!NumberIs(game, 0) && !NumberIs(game, 1))
      return false;
    const u8 winner = NumberIs(game, 0) ? 0 : 1;
    if (++m_wins[winner] >= m_needed)
      return false;  // a finished set cannot start another game
    m_winner = winner;
    m_games.push_back(winner);
  }
  return true;
}

bool MatchSet::Begin(OnlineMode mode, int local, const std::string& grant, u64 now_us,
                     const std::string& cup)
{
  *this = {};
  m_needed = Info(mode).wins_needed;
  m_cup = mode == OnlineMode::Cup;
  if (local == 0 || local == 1)
    m_local = static_cast<u8>(local);
  if (!HasSet())
    return true;
  picojson::value v;
  if (local < 0 || local > 1 || !picojson::parse(v, grant).empty() || !v.is<picojson::object>() ||
      !v.get("id").is<std::string>() || !QueueRules::ValidProposal(v.get("id").get<std::string>()) ||
      !v.get("expires").is<double>() ||
      !QueueRules::ServerTimeMs(v.get("expires").get<double>()))
  {
    m_status = Status::Void;
    return false;
  }
  if (Cup() && NumberIs(v.get("bestOf"), 5))
    m_needed = 3;
  if (!NumberIs(v.get("bestOf"), 2 * m_needed - 1) ||
      !NumberIs(v.get("winsRequired"), m_needed) || (Cup() && !RestoreCup(cup)))
  {
    m_status = Status::Void;
    return false;
  }
  m_deadline = now_us + QueueRules::SET_WAIT_MS * 1000;
  m_id = v.get("id").get<std::string>();
  if (Ranked())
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
  if ((place[0] != 1 && place[1] != 1) || (HasSet() && r.count != m_count + 1))
    return false;
  m_count = r.count;
  m_repeat = place[0] == place[1];
  if (!m_repeat)
  {
    m_winner = place[0] == 1 ? 0 : 1;
    m_last_stages[m_winner] = stage;
    ++m_wins[m_winner];
    if (HasSet())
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
  case Status::Organizer:
    return "The organizer will decide this match.";
  case Status::Void:
    return m_reason.empty() ? "Set didn't count" : m_reason;
  case Status::NoAnswer:
    if (Cup())
      return "This match has ended. Check your bracket.";
    return "This set couldn't be confirmed, so it won't count.";
  default:
    // The game quits a drawn match, so its own results screen says NO CONTEST: the same words here.
    return (m_repeat ? "No contest  " : "Set  ") + score;
  }
}

void RankedSetNote::Read(std::string_view frame)
{
  if (id.empty() || reason != Reason::None)
    return;
  // Read the original bytes so duplicate keys and fractional slots can't be lost in decoding.
  const auto v = Orca::Engine::ReadStrictJson(frame, 1024, 2, nullptr);
  if (!v || !v->is<picojson::object>() || !TextIs(v->get("t"), "set-note") ||
      !TextIs(v->get("id"), id) || !v->get("rated").is<bool>())
    return;
  const auto& word = v->get("reason");
  const bool rated = v->get("rated").get<bool>();
  if (TextIs(word, "left"))
  {
    if (!confirmed && rated && v->get<picojson::object>().size() == 5)
    {
      if (NumberIs(v->get("left"), 0))
        reason = Reason::Left0;
      else if (NumberIs(v->get("left"), 1))
        reason = Reason::Left1;
    }
    return;
  }
  if (v->get<picojson::object>().size() != 4)
    return;
  if (rated && confirmed && TextIs(word, "played"))
    reason = Reason::Played;
  else if (!rated && TextIs(word, "account"))
    reason = Reason::Account;
  else if (!rated && TextIs(word, "files"))
    reason = Reason::Files;
  else if (!rated && TextIs(word, "other"))
    reason = Reason::Other;
  else if (!rated && !confirmed && TextIs(word, "unfinished"))
    reason = Reason::Unfinished;
}

std::string MatchSet::ResultNote(const RankedSetNote& note, bool left_page) const
{
  if (left_page || !Ranked() || m_id.empty() || note.id != m_id ||
      m_status != (note.confirmed ? Status::Confirmed : Status::Void))
    return {};
  using Reason = RankedSetNote::Reason;
  switch (note.reason)
  {
  case Reason::Left0:
  case Reason::Left1:
    // m_local is go.slot on both the direct and relay paths, independent of controller port.
    return m_local == (note.reason == Reason::Left0 ? 0 : 1) ?
               "You left, so this set counts as a loss." :
               "You won. Your opponent left.";
  case Reason::Account:
    return "This set wasn't rated. Both players need a YouGame account.";
  case Reason::Files:
    return "This set wasn't rated. It only counts with the standard game files.";
  case Reason::Other:
    return "This set wasn't rated.";
  case Reason::Unfinished:
    return "This set wasn't rated. It didn't finish.";
  default:
    return {};
  }
}

std::string MatchSet::ResultsHint() const
{
  if (!HasSet() || Ended() || !m_count)
    return {};
  if (m_repeat && !Cup())
    return "Same fighters   START to replay";
  return Score() + "   START for game " + std::to_string(m_games.size() + 1);
}

std::string MatchSet::SigningText() const
{
  return "[\"omc set1\",\"" + m_id + "\"," + GamesJson(m_games) + "]";
}

std::string MatchSet::Report(const omc_identity* me, u64 now_us)
{
  // The server still takes a finished cup report after the organizer has the match.
  const bool decided = m_status == Status::Organizer;
  if ((m_status != Status::Pending && !decided) || m_sent || now_us >= m_deadline)
  {
    Expire(now_us);
    return {};
  }
  const auto text = SigningText();
  std::array<u8, 64> sig{};
  std::array<u8, 89> base64{};
  size_t n = 0;
  // The canonical JSON already includes the signature domain. No prefix or trailing NUL.
  if (!me || omc_sign(&me->session, "", text.data(), text.size(), sig.data()) ||
      mbedtls_base64_encode(base64.data(), base64.size(), &n, sig.data(), sig.size()) || n != 88)
  {
    if (!Ranked())
      return decided ? std::string{} : Abort();
    m_status = Status::Void;  // A signing failure isn't the player's choice to quit.
    return {};
  }
  m_sent = true;
  return "{\"t\":\"set-report\",\"id\":\"" + m_id + "\",\"games\":" + GamesJson(m_games) +
         ",\"sig\":\"" + std::string(reinterpret_cast<const char*>(base64.data()), n) + "\"}";
}

bool MatchSet::Expire(u64 now_us)
{
  if (!HasSet() || (Ended() && m_status != Status::Pending) || now_us < m_deadline)
    return false;
  m_status = Status::NoAnswer;
  return true;
}

void MatchSet::Disconnect(bool peer, bool link_lost)
{
  if (!HasSet() || Ended())
    return;
  m_link_lost = link_lost;
  m_broken_off = Cup() && !link_lost;
  m_disconnected = peer && (Cup() || m_count || steps.Turn().kind == SetTurn::Kind::Done ||
                            steps.Turn().allowed != 0);
  if (m_disconnected)
    m_reason = Cup() ? "Your opponent left the match." : "DISCONNECTED";
  m_status = Status::Void;
}

std::string MatchSet::Abort()
{
  // App quit can race a peer departure or a technical failure during the result linger.
  if ((Ranked() && Ended()) || m_sent || m_id.empty() || m_link_lost || m_status == Status::NoAnswer ||
      m_status == Status::Organizer)
    return {};
  m_status = Status::Void;
  m_sent = true;
  return "{\"t\":\"set-abort\",\"id\":\"" + m_id + "\"}";
}

void MatchSet::Reply(const std::string& frame, u64 now_us)
{
  if (!HasSet() || (Ended() && m_status != Status::Pending))
    return;
  picojson::value v;
  if (!frame.empty() && picojson::parse(v, frame).empty() && v.is<picojson::object>() &&
      TextIs(v.get("t"), "set-result") && TextIs(v.get("id"), m_id))
  {
    if (Cup() && TextIs(v.get("status"), "organizer"))
    {
      // Only a finished match still has something to send (Report).
      m_sent |= m_status != Status::Pending;
      m_status = Status::Organizer;
      return;
    }
    if (!Cup() && TextIs(v.get("status"), "void"))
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
