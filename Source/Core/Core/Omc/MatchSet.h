// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Omc/OnlineModes.h"
#include "Core/Omc/Picks.h"
#include "omc/identity.h"

struct omc0_session;

namespace Omc
{
class Guest;
// One copy for the menu. Stage masks index stages, actions take actual srStageKind values.
// Fighter is gmCharacterKind. 0xff means unknown. Scores are in host, guest order.
struct SetTurn
{
  enum class Kind { Off, Ping, Fighter, Strike, Ban, Pick, Done, Disconnected };
  Kind kind = Kind::Off;
  u32 game = 0;
  bool mine = false;
  u8 left = 0;
  u8 seconds = 0;
  std::array<u8, 9> stages{1, 4, 9, 33, 46, 12, 31, 35, 45};
  u16 allowed = 0;
  u16 struck = 0;
  u8 stage = 0xff;
  u8 opponent = 0xff;
  std::array<u32, 2> wins{};
  u16 ping_ms = 0xffff;
  bool auto_lock = false;  // press Start with the fighter shown (also on a draw)
  u8 local = 0;
};

SetTurn CurrentSetTurn();
bool ChooseSetStage(u8 stage);
bool AnswerSetPing(bool play);
void ClearSetTurn(bool disconnected = false);

// One sender's cumulative BS1 SELECT. Only a new game can release a lock or remove an action.
struct SetPick
{
  u8 fighter = 0xff, costume = 0, css = 0xff;
  u16 ping = 0xffff;
  u8 answer = 0, stage = 0xff;
  std::vector<u8> actions;
};

class SetSteps
{
public:
  enum class Outcome { Waiting, Ready, Declined, Gone, Conflict };
  void Begin(u8 local, u32 game, int winner, std::array<u8, 2> last_stages,
             bool draw = false, u8 restart = 0xff);
  void Measure(u16 ping);
  bool Answer(bool play);
  bool DeclinedHere() const { return m_picks[m_turn.local].answer == 2; }
  bool DeclinedThere() const { return m_picks[1 - m_turn.local].answer == 2; }
  std::string DeclineText(const std::string& opponent) const;
  bool Lock(u8 fighter, u8 costume = 0, u8 css = 0xff);
  bool Choose(u8 stage);
  std::vector<u8> Packet() const;
  bool Receive(std::span<const u8> bytes);
  bool Proposal(u8 fighter, u16 stage);
  bool FinalPick(Picks* mine) const;
  bool Matches(u8 host, u8 guest, u32 stage) const;
  Outcome Tick(u64 now_us);
  void Menu(std::array<u32, 2> wins);
  const SetTurn& Turn() const { return m_turn; }
  u8 LocalFighter() const { return m_picks[m_turn.local].fighter; }
  bool Ready() const;

private:
  bool Evaluate();
  bool PingCheck() const;
  bool m_seen = false, m_conflict = false, m_proposed = false;
  bool m_draw = false;
  u8 m_restart = 0xff;
  int m_winner = -1;
  std::array<u8, 2> m_last_stages{};
  std::array<SetPick, 2> m_picks{};
  SetTurn m_turn;
  int m_timer = -1;
  std::optional<u64> m_start;
};

// Rooms can explain a final Ranked result. Keep it separate from receipts and the score.
struct RankedSetNote
{
  enum class Reason { None, Played, Left0, Left1, Account, Files, Other, Unfinished };
  std::string id;
  bool confirmed = false;
  Reason reason = Reason::None;
  u64 result_us = 0;  // Final reply on this socket. Zero when the socket has gone away.

  void Read(std::string_view frame);
};

// One instance per pairing. A receipt counts a game, a matching room reply counts the set.
// Unlimited pairings keep only the score and last winner. Singles keep the original rematch path.
class MatchSet
{
public:
  enum class Status { Playing, Pending, Confirmed, Organizer, Void, NoAnswer };
  bool Begin(OnlineMode mode, int local, const std::string& grant, u64 now_us = 0,
             const std::string& cup = {});
  bool HasSet() const { return m_needed > 1; }
  const std::string& LiveBase() const { return m_live_base; }
  bool Cup() const { return m_cup; }
  bool Ranked() const { return HasSet() && !Cup(); }
  bool Unlimited() const { return m_needed == 0; }
  bool Ended() const { return m_status != Status::Playing; }
  Status State() const { return m_status; }
  const auto& Wins() const { return m_wins; }
  const auto& Games() const { return m_games; }
  const std::string& CupName(u8 slot) const { return m_names[slot]; }
  int LastWinner() const { return m_winner; }
  bool KeepFighters() const { return m_repeat; }
  bool Game(const omc_receipt& verified, u8 stage);
  void Desync(u8 stage);
  std::string Score() const;
  std::string ResultNote(const RankedSetNote& note, bool left_page) const;
  std::string ResultsHint() const;
  std::string SigningText() const;
  std::string Report(const omc_identity* me, u64 now_us);
  std::string Abort();
  void Reply(const std::string& frame, u64 now_us);
  bool Disconnected() const { return m_disconnected; }
  bool LinkLost() const { return m_link_lost; }
  // A tournament set that somebody ended before its last game. The server keeps it open for a while.
  bool BrokenOff() const { return m_broken_off; }
  void Disconnect(bool peer, bool link_lost = false);
  void StartFailed();
  bool Expire(u64 now_us);
  // Called only on the emulation thread. All timers take the same clock as OMC0.
  std::string Select(omc0_session* session, const Guest& g, u8 port, u64 now_us,
                     const std::string& opponent, std::optional<Picks>* preview);
  bool FinishedGame(omc0_session* session, u8 stage);
  void SendAbort();
  void SendReport(const omc_identity* me, u64 now_us);
  void PollRoom(u64 now_us);
  SetSteps steps;
  Picks locked;

private:
  bool RestoreCup(const std::string& cup);
  bool m_cup = false;
  std::string m_live_base;
  std::array<std::string, 2> m_names{};
  u8 m_needed = 1, m_local = 0;
  u32 m_count = 0, m_desyncs = 0;
  int m_winner = -1;
  bool m_repeat = false, m_disconnected = false, m_link_lost = false;
  bool m_broken_off = false;
  std::array<u32, 2> m_wins{};
  std::array<u8, 2> m_last_stages{0xff, 0xff};
  std::vector<u8> m_games;
  std::string m_id, m_reason;
  Status m_status = Status::Playing;
  u64 m_deadline = 0;
  bool m_sent = false;
};
}  // namespace Omc
