// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Finds an opponent through YouGame, and hands the match over as a join code. It uses the YouGame app,
// or YouGame's online library (yougame_online.dll) when the player started this copy with no app running. It knows nothing about how the match is played. Player 0's copy is asked for a join code
// (CodeNeeded), the code reaches the other copy through the YouGame room, and both get Matched.
//
// The same protocol as the YouGame patches for Dolphin's Qt frontend (YouGameMatch there), so copies of
// different builds meet. It has a thread of its own; every function here is for any thread.

#pragma once

#include <memory>
#include <span>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Omc/YouGameLink.h"
#include "omc/identity.h"

namespace Omc::YouGame
{
struct News
{
  enum class Kind
  {
    Status,      // text: what is going on
    Failed,      // text: why there is no match
    CodeNeeded,  // call SetJoinCode
    Matched,     // text: the join code
  };
  Kind kind;
  std::string text = {};
  int player = 0;  // Matched: 0 made the code, 1 joins with it
  // Matched: carries the packets. No match starts when it can't open.
  YouGameLinkCalls link = {};
  // Matched: signs the match's result for this player. Null: nobody's, and the match plays the same.
  std::shared_ptr<const omc_identity> me = {};
  // Matched: Find a match found it. One that never starts goes back into the same queue (Requeue).
  bool queued = false;
};

// Once. Does nothing without the library, unless the YouGame app started this copy.
void Start();
bool Started();
bool StartedByApp();
// Signed in to YouGame from this copy itself, with no app running.
bool CanSignOut();
void SignOut();
void FindMatch();
// Empty: no match could be set up.
void SetJoinCode(std::string code);
// Leaves the search or the room. Nothing about it is news after this.
void Leave();
// A match Find a match found ended before its first checkpoint: back into the same queue, with what
// the player sees left as it is. Nothing to do when the queue has already taken this search back.
void Requeue();
// The match's session connected: from now on it is a match, and never didnt-start.
void Connected();
// The match's signed result, for YouGame's public results log.
void SendResult(std::span<const u8> receipt);
// For a match YouGame didn't find (a join code, or another matchmaker's): asks for this player's seat
// ahead, so it is there when the match opens. Does nothing without the app or the library.
void PrepareSeat();
// That seat, for one match: waits a few seconds at most from PrepareSeat for an answer on its way. Null:
// none came, and the match signs with this computer's guest key.
std::shared_ptr<const omc_identity> MatchSeat();
std::vector<News> Take();
}  // namespace Omc::YouGame
