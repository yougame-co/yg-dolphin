// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <string_view>

namespace Omc::YouGame
{
// Any thread. Asks the finder once on demand. Empty until the app answers (see OwnStatus).
std::string OwnCode();
}  // namespace Omc::YouGame

namespace Omc::RoomCodes
{
enum class Result
{
  Waiting,
  Ready,
  InvalidFriend,
  InvalidRoom,
  Own,
  CodeRequired,
  SignIn,
  NotFound,
  Full,
  Expired,
  Unavailable,
  Busy,
  Rate,
  Removed,
  Version,
};

// Empty for invalid input. Only Create may start a search with an empty room code.
inline constexpr std::string_view CUP_LETTERS = "BCDFGHJKLMNPQRSTVWXZ";
std::string CupCode(std::string_view text);
std::string FriendCode(std::string_view text);
std::string RoomCode(std::string_view text);
Result FromError(std::string_view code);
std::string_view Words(Result result);
Result OwnStatus();

// Menu thread. Waiting means the finder took the request. It handles retries, publishes
// YouGame::RoomCode() and keeps the room for the next game until the player leaves.
Result Direct(std::string_view text);
Result Create();
Result Join(std::string_view text);
void Leave();

// Finder thread only, after yg_update and on each new hello respectively.
void PollOwnCode();
void ResetOwnCode();
}  // namespace Omc::RoomCodes
