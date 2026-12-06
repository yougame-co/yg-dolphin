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
// The match's signed result, for YouGame's public results log.
void SendResult(std::span<const u8> receipt);
std::vector<News> Take();
}  // namespace Omc::YouGame
