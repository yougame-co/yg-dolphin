// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/MatchSet.h"

#include <algorithm>
#include <utility>

#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/OMC0/session.h"
#include "Core/Omc/SecondSeat.h"
#include "Core/Omc/YouGameMatch.h"

namespace Omc
{
void MatchSet::StartFailed()
{
  if (!Ranked() || Ended())
    return;
  Disconnect(false);
  YouGame::LeaveFailedStart(m_id);
}

void MatchSet::SendAbort()
{
  if (auto frame = Abort(); !frame.empty())
    YouGame::SendSet(std::move(frame));
}

void MatchSet::SendReport(const omc_identity* me, u64 now_us)
{
  if (auto frame = Report(me, now_us); !frame.empty())
    YouGame::SendSet(std::move(frame));
}

void MatchSet::PollRoom(u64 now_us)
{
  if (!HasSet())
    return;
  if ((!Ended() || m_status == Status::Pending) && YouGame::SetRoomLost(m_id))
  {
    m_status = Status::NoAnswer;
    return;
  }
  Reply(YouGame::TakeSetResult(), now_us);
}

bool MatchSet::FinishedGame(omc0_session* session, u8 stage)
{
  size_t len = 0;
  const void* bytes = omc0_session_receipt(session, &len);
  omc_receipt receipt{};
  return bytes && !omc_receipt_read(&receipt, bytes, len) && Game(receipt, stage);
}

// Nonblocking. The pad gate lets Start through on our fighter turn, and keeps the
// stage screen alive (including B) until the other side has echoed our decision.
std::string MatchSet::Select(omc0_session* session, const Guest& g, u8 port, u64 now_us,
                             const std::string& opponent, std::optional<Picks>* preview)
{
  if (Ended())
    return {};
  const bool css = CurrentScene(g, "scSelctCharacter").has_value();
  const bool stage = CurrentScene(g, "scSelStage").has_value();
  omc0_stats stats{};
  omc0_get_stats(session, &stats);
  if (stats.rtt_us)
    steps.Measure(static_cast<u16>(std::min<u32>(9999, stats.rtt_us / 1000)));

  const auto& turn = steps.Turn();
  if (stage && turn.kind == SetTurn::Kind::Fighter && turn.mine)
  {
    if (!m_repeat)
    {
      const auto player = SelectedPlayer(g, port);
      locked.character = player.character;
      locked.costume = player.costume;
    }
    if (!steps.Lock(locked.character))
      return "Couldn't lock the fighter. Try again.";
  }
  // Send even while crossing results or entering Versus. Start the clock only on select.
  const auto outcome = css || stage ? steps.Tick(now_us) : SetSteps::Outcome::Waiting;
  if (css && turn.auto_lock && turn.mine && !SecondSeat::OwnRestoring())
  {
    const auto panel = ReadSelectPanel(g, port);
    if (!SecondSeat::OwnTokenDown(panel))
    {
      if (const auto pick = SecondSeat::SearchPick())
      {
        if (const auto character = SlotCharacter(g, pick->slot))
        {
          if (!m_repeat)
          {
            locked.character = *character;
            locked.costume = CostumeFile(g, *character, static_cast<u8>(pick->costume));
          }
          SecondSeat::RestoreSearchPick();
        }
      }
    }
  }
  if (turn.opponent == 0xff)
    preview->reset();
  else
  {
    Picks shown;
    shown.character = turn.opponent;
    *preview = shown;
  }
  if (css || stage)
    steps.Menu(m_wins);
  const auto packet = steps.Packet();
  omc0_select(session, packet.data(), packet.size());
  switch (outcome)
  {
  case SetSteps::Outcome::Declined:
    m_reason = steps.DeclineText(opponent);
    // Only an explicit local No is a quit. Give a peer's abort the usual
    // linger to reach Rooms. A timeout goes through StartFailed.
    if (steps.DeclinedThere() && !steps.DeclinedHere())
      Disconnect(false);
    return m_reason;
  case SetSteps::Outcome::Gone:
    // No BS1 reply is not evidence of a deliberate leave.
    Disconnect(true, true);
    return "The other player left the match";
  case SetSteps::Outcome::Conflict:
    return "Game cancelled";
  default:
    return {};
  }
}
}  // namespace Omc
