// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/MatchSet.h"

#include <algorithm>
#include <bit>
#include <mutex>
#include <random>

#include "Core/Omc/Picks.h"
#include "Core/Orca/UX/RankedSteps.h"

namespace Omc
{
namespace
{
namespace Ranked = Orca::UX::Ranked;
using Kind = SetTurn::Kind;

std::mutex s_mutex;
SetTurn s_view;
std::optional<u8> s_choice;
std::optional<bool> s_answer;

int Index(u8 stage)
{
  constexpr auto stages = SetTurn{}.stages;
  return static_cast<int>(std::find(stages.begin(), stages.end(), stage) - stages.begin());
}

const Ranked::Ruleset& Rules()
{
  static const auto rules = [] {
    Ranked::Ruleset r;
    r.stage_count = 9;
    r.starters = 0x1f;
    r.counterpicks = 0x1e0;
    r.later_kind = Ranked::StepKind::Ban;
    return r;
  }();
  return rules;
}
}  // namespace

SetTurn CurrentSetTurn()
{
  std::lock_guard lock(s_mutex);
  return s_view;
}

void ClearSetTurn(bool disconnected)
{
  std::lock_guard lock(s_mutex);
  s_view = {};
  if (disconnected)
    s_view.kind = Kind::Disconnected;
  s_choice.reset();
  s_answer.reset();
}

bool ChooseSetStage(u8 stage)
{
  std::lock_guard lock(s_mutex);
  if (!s_view.mine || !(s_view.allowed & (1u << Index(stage))) || s_choice)
    return false;
  s_choice = stage;
  return true;
}

bool AnswerSetPing(bool play)
{
  std::lock_guard lock(s_mutex);
  if (s_view.kind != Kind::Ping || !s_view.mine || s_answer)
    return false;
  s_answer = play;
  return true;
}

void SetSteps::Menu(std::array<u32, 2> wins)
{
  std::lock_guard lock(s_mutex);
  if (s_view.game == m_turn.game)
  {
    if (s_choice)
      Choose(*s_choice);
    if (s_answer)
      Answer(*s_answer);
  }
  s_answer.reset();
  s_choice.reset();
  s_view = m_turn;
  // Only Done releases the game's own stage pad. Keep it closed through the final echo.
  if (s_view.kind == Kind::Done && !Ready())
    s_view.kind = Kind::Pick;
  s_view.wins = wins;
}

void SetSteps::Begin(u8 local, u32 game, int winner, std::array<u8, 2> last_stages,
                     bool draw, u8 restart)
{
  *this = {};
  m_turn.local = local;
  m_turn.game = game;
  m_winner = winner;
  m_last_stages = last_stages;
  m_draw = draw;
  m_restart = restart;
  Evaluate();
}

std::vector<u8> SetSteps::Packet() const
{
  const auto& p = m_picks[m_turn.local];
  std::vector<u8> out{0x42, 0x53, 1, static_cast<u8>(m_turn.game), m_turn.local,
                      p.fighter, p.costume, p.css, static_cast<u8>(p.ping >> 8),
                      static_cast<u8>(p.ping), p.answer, m_turn.stage,
                      static_cast<u8>(p.actions.size())};
  out.insert(out.end(), p.actions.begin(), p.actions.end());
  return out;
}

bool SetSteps::Receive(std::span<const u8> b)
{
  if (b.size() < 13 || b[0] != 0x42 || b[1] != 0x53 || b[2] != 1 || b[3] != m_turn.game ||
      b[4] != 1 - m_turn.local || b[12] > 2 || b.size() != 13u + b[12] || b[10] > 2 ||
      (b[5] != 0xff && !ValidCharacter(b[5])) || (b[11] != 0xff && Index(b[11]) >= 9))
    return false;
  const u16 ping = static_cast<u16>((b[8] << 8) | b[9]);
  if ((ping > 9999 && ping != 0xffff) || (m_turn.game > 1 && (ping != 0xffff || b[10])))
    return false;
  auto& peer = m_picks[b[4]];
  if ((peer.fighter != 0xff && (peer.fighter != b[5] || peer.costume != b[6] || peer.css != b[7])) ||
      (peer.ping != 0xffff && ping != peer.ping) || (peer.answer && b[10] != peer.answer) ||
      (peer.stage != 0xff && b[11] != peer.stage) || peer.actions.size() > b[12] ||
      !std::equal(peer.actions.begin(), peer.actions.end(), b.begin() + 13))
    return false;
  const auto old = peer;
  const auto old_turn = m_turn;
  const bool seen = m_seen;
  m_seen = true;
  peer = {b[5], b[6], b[7], ping, b[10], b[11], {b.begin() + 13, b.end()}};
  if (!Evaluate())
  {
    peer = old;
    m_seen = seen;
    m_turn = old_turn;
    return false;
  }
  if (peer.stage != 0xff && peer.stage != m_turn.stage)
    m_conflict = true;
  return true;
}

void SetSteps::Measure(u16 ping)
{
  auto& own = m_picks[m_turn.local];
  if (m_turn.game == 1 && own.ping == 0xffff && ping <= 9999)
  {
    own.ping = ping;
    Evaluate();
  }
}

bool SetSteps::PingCheck() const
{
  return m_turn.game == 1 && (m_turn.ping_ms == 0xffff ||
      (m_turn.ping_ms >= 180 && (m_picks[0].answer != 1 || m_picks[1].answer != 1)));
}

bool SetSteps::Answer(bool play)
{
  if (m_turn.kind != Kind::Ping || !m_turn.mine)
    return false;
  m_picks[m_turn.local].answer = play ? 1 : 2;
  return Evaluate();
}

std::string SetSteps::DeclineText(const std::string& opponent) const
{
  if (m_picks[m_turn.local].answer == 2)
    return "You cancelled the match";
  if (m_picks[1 - m_turn.local].answer == 2)
    return opponent + " chose not to play at " + std::to_string(m_turn.ping_ms) + " ms";
  return "Connection check timed out";
}

bool SetSteps::Lock(u8 fighter, u8 costume, u8 css)
{
  if (m_turn.kind != Kind::Fighter || !m_turn.mine || !ValidCharacter(fighter))
    return false;
  auto& own = m_picks[m_turn.local];
  own.fighter = fighter;
  own.costume = costume;
  own.css = css;
  return Evaluate();
}

bool SetSteps::Choose(u8 stage)
{
  if (!m_turn.mine || !(m_turn.allowed & (1u << Index(stage))))
    return false;
  auto& actions = m_picks[m_turn.local].actions;
  if (actions.size() >= 2)
    return false;
  actions.push_back(stage);
  return Evaluate();
}

bool SetSteps::Ready() const
{
  return !m_conflict && m_turn.stage != 0xff &&
         (m_proposed || m_picks[1 - m_turn.local].stage == m_turn.stage);
}

bool SetSteps::Proposal(u8 fighter, u16 stage)
{
  if (m_turn.stage == 0xff || stage != m_turn.stage ||
      fighter != m_picks[1 - m_turn.local].fighter)
    return false;
  m_proposed = true;
  return true;
}

bool SetSteps::FinalPick(Picks* mine) const
{
  if (!Ready() || mine->character != LocalFighter())
    return false;
  mine->ready = true;
  mine->stage = m_turn.stage;
  return true;
}

bool SetSteps::Matches(u8 host, u8 guest, u32 stage) const
{
  return Ready() && stage == m_turn.stage && m_picks[0].fighter == host && m_picks[1].fighter == guest;
}

// Fold complete lists in turn order, never arrival order. The last starter action removes
// the penultimate stage (native Orca asks for the stage to keep).
bool SetSteps::Evaluate()
{
  auto& v = m_turn;
  const auto& own = m_picks[v.local];
  const auto& peer = m_picks[1 - v.local];
  v.mine = v.auto_lock = false;
  v.allowed = v.struck = v.left = 0;
  v.opponent = v.stage = 0xff;
  v.ping_ms = std::max(own.ping, peer.ping);
  if (!m_seen || PingCheck())
  {
    v.kind = Kind::Ping;
    v.mine = m_seen && v.ping_ms != 0xffff && v.ping_ms >= 180 && !own.answer;
    return peer.actions.empty();
  }
  const bool ordered = !m_draw && m_restart == 0xff && m_winner >= 0;
  if (own.fighter == 0xff || peer.fighter == 0xff)
  {
    if (ordered && m_picks[m_winner].fighter == 0xff && m_picks[1 - m_winner].fighter != 0xff)
      return false;
    v.kind = Kind::Fighter;
    v.mine = own.fighter == 0xff && (!ordered || m_winner == v.local || peer.fighter != 0xff);
    v.auto_lock = v.mine && m_draw;
    if (ordered && m_winner != v.local)
      v.opponent = peer.fighter;
    return peer.actions.empty();
  }
  v.opponent = peer.fighter;
  if (m_restart != 0xff)
  {
    v.stage = m_restart;
    v.kind = Kind::Done;
    return peer.actions.empty();
  }

  Ranked::SetView view;
  if (ordered)
  {
    view.game = 2;
    view.last_winner = m_winner;
    const int last = Index(m_last_stages[1 - m_winner]);
    if (last < 9)
      view.won_on[1 - m_winner] = static_cast<u16>(1u << last);
  }
  const auto& rules = Rules();
  auto plan = Ranked::PlanGame(rules, view);
  if (!ordered)
    plan.steps.back().kind = Ranked::StepKind::Strike;
  auto progress = Ranked::Begin(rules, plan);
  std::array<size_t, 2> used{};
  while (const auto* step = Ranked::Current(plan, progress))
  {
    const auto& actions = m_picks[step->port].actions;
    const bool pick = step->kind == Ranked::StepKind::Pick;
    if (used[step->port] == actions.size())
    {
      v.kind = pick ? Kind::Pick : ordered ? Kind::Ban : Kind::Strike;
      v.mine = step->port == v.local;
      v.left = step->count - progress.done;
      v.allowed = Ranked::Allowed(plan, progress);
      break;
    }
    const int index = Index(actions[used[step->port]++]);
    if (!(pick ? Ranked::Pick(plan, &progress, index) : Ranked::Strike(rules, plan, &progress, index)))
      return false;
  }
  if (used[0] != m_picks[0].actions.size() || used[1] != m_picks[1].actions.size())
    return false;
  v.struck = progress.struck;
  if (!v.allowed)
  {
    const unsigned remaining = plan.available & ~progress.struck;
    if (progress.picked < 0 && !std::has_single_bit(remaining))
      return false;
    v.stage = v.stages[progress.picked >= 0 ? progress.picked : std::countr_zero(remaining)];
    v.kind = Kind::Done;
  }
  return true;
}

SetSteps::Outcome SetSteps::Tick(u64 now_us)
{
  if (m_conflict || m_turn.game > 255)
    return Outcome::Conflict;
  if (Ready())
    return Outcome::Ready;
  if (m_picks[0].answer == 2 || m_picks[1].answer == 2)
    return Outcome::Declined;

  // A double strike shares one clock. Both blind locks also share one clock.
  const auto& v = m_turn;
  const bool ping = v.kind == Kind::Ping;
  const bool barrier = v.kind == Kind::Done;
  const bool ordered = !m_draw && m_restart == 0xff && m_winner >= 0;
  const int timer = ping ? (m_seen && v.ping_ms != 0xffff ? 1 : 0) :
                    v.kind == Kind::Fighter ? (ordered && m_picks[m_winner].fighter != 0xff ? 3 : 2) :
                    v.kind == Kind::Strike ? (v.struck == 0 ? 4 : std::popcount(v.struck) < 3 ? 5 : 6) :
                    v.kind == Kind::Ban ? 7 : v.kind == Kind::Pick ? 8 : 9;
  if (!m_start || m_timer != timer)
  {
    m_timer = timer;
    m_start = now_us;
  }
  const int duration = ping || barrier ? 15 : v.kind == Kind::Fighter ? 45 : timer == 6 ? 10 : 30;
  const int elapsed = static_cast<int>((now_us - *m_start) / 1'000'000);
  m_turn.seconds = static_cast<u8>(std::max(0, duration - elapsed));
  if ((ping || barrier) && elapsed >= duration)
    return timer == 1 ? Outcome::Declined : Outcome::Gone;
  if (elapsed >= duration + 3)
  {
    if (v.mine && v.allowed)
    {
      std::uniform_int_distribution<int> random(0, std::popcount(v.allowed) - 1);
      static thread_local std::mt19937 rng(std::random_device{}());
      int n = random(rng);
      for (int i = 0; i < 9; ++i)
      {
        if ((v.allowed & (1u << i)) && n-- == 0)
        {
          Choose(v.stages[i]);
          break;
        }
      }
    }
    else if (elapsed >= duration + 18)
      return Outcome::Gone;
    else if (v.mine && v.kind == Kind::Fighter)
      m_turn.auto_lock = true;
  }
  return Outcome::Waiting;
}
}  // namespace Omc
