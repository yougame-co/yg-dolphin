// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/RoomCodes.h"

#include <chrono>
#include <mutex>
#include <utility>

#include <yougame.h>

#include "Core/Omc/Hooks.h"
#include "Core/Omc/YouGameMatch.h"

namespace Omc::RoomCodes
{
std::string CupCode(std::string_view text)
{
  std::string code;
  for (char c : text)
  {
    if (c == ' ' || c == '-')
      continue;
    if (c >= 'a' && c <= 'z')
      c = static_cast<char>(c - 'a' + 'A');
    if (CUP_LETTERS.find(c) == CUP_LETTERS.npos || code.size() == CUP_MAX)
      return {};
    code += c;
  }
  return code.size() >= CUP_MIN ? code : std::string{};
}

namespace
{
using Clock = std::chrono::steady_clock;

struct Lookup
{
  std::mutex mutex;
  std::string code;
  Result status = Result::Unavailable;
  long long pending = 0;
  Clock::time_point retry{};
};

Lookup& Own()
{
  // The detached finder can outlive static destructors.
  static auto* lookup = new Lookup;
  return *lookup;
}

std::string_view Trim(std::string_view text)
{
  const auto first = text.find_first_not_of(" \t");
  if (first == text.npos)
    return {};
  return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

std::string Letters(std::string_view text)
{
  std::string letters;
  for (char c : text)
  {
    if (c >= 'a' && c <= 'z')
      c = static_cast<char>(c - 'a' + 'A');
    if (c < 'A' || c > 'Z')
      return {};
    letters += c;
  }
  return letters;
}

void OnCode(void*, const yg_result* reply)
{
  auto& own = Own();
  std::lock_guard lock(own.mutex);
  if (!own.pending || own.pending != reply->id)
    return;  // A new hello retired the request.
  own.pending = 0;
  own.retry = Clock::now() + std::chrono::seconds(5);
  if (!reply->ok)
  {
    own.status = FromError(reply->code);
    if (std::string_view(reply->code) == "search_unavailable")
      own.retry = Clock::time_point::max();  // Wait for the next hello, not another frame.
    if (own.status == Result::Waiting)
      own.status = Result::Unavailable;
    return;
  }
  char buffer[10];
  const long length = yg_json_string(reply->result_json, "code", buffer, sizeof(buffer));
  if (length > 0 && length <= 9)
  {
    const std::string_view code(buffer, static_cast<size_t>(length));
    if (FriendCode(code) == code)
      own.code = code;
  }
  own.status = own.code.empty() ? Result::Unavailable : Result::Ready;
}

Result Start(OnlineMode mode, std::string code)
{
  return Hooks::FindFromMenu({mode, std::move(code)}) ? Result::Waiting : Result::Unavailable;
}
}  // namespace

std::string FriendCode(std::string_view text)
{
  text = Trim(text);
  const auto split = text.find('#');
  if (split == 0 || split > 4)
    return {};
  const auto digits = text.substr(split + 1);
  if (digits.empty() || digits.size() > 4 || digits.front() == '0' ||
      digits.find_first_not_of("0123456789") != digits.npos)
    return {};
  auto name = Letters(text.substr(0, split));
  if (name.empty())
    return {};
  return name.append(text.substr(split));
}

std::string RoomCode(std::string_view text)
{
  text = Trim(text);
  if (text.size() != 4)
    return {};
  auto code = Letters(text);
  // YouGame reserves the initial Y. The other host alphabet never contains it.
  const size_t first = code.starts_with('Y') ? 1 : 0;
  if (code.find_first_not_of("BCDFGHJKLMNPQRSTVWXZ", first) != code.npos)
    return {};
  return code;
}

Result Direct(std::string_view text)
{
  auto code = FriendCode(text);
  if (code.empty())
    return Result::InvalidFriend;
  if (code == YouGame::OwnCode())
    return Result::Own;
  return Start(OnlineMode::Direct, std::move(code));
}

Result Create()
{
  return Start(OnlineMode::Room, {});
}

Result Join(std::string_view text)
{
  auto code = RoomCode(text);
  if (code.empty())
    return Result::InvalidRoom;
  return Start(OnlineMode::Room, std::move(code));
}

void Leave()
{
  YouGame::Leave("left from the room menu");
}

Result FromError(std::string_view code)
{
  if (code == "waiting")
    return Result::Waiting;
  if (code == "bad_code")
    return Result::InvalidFriend;
  if (code == "own_code")
    return Result::Own;
  if (code == "code_required")
    return Result::CodeRequired;
  if (code == "signedOut")
    return Result::SignIn;
  if (code == "no_room")
    return Result::NotFound;
  if (code == "room_full")
    return Result::Full;
  if (code == "expired" || code == "room_expired")
    return Result::Expired;
  if (code == "busy")
    return Result::Busy;
  if (code == "rate")
    return Result::Rate;
  if (code == "removed")
    return Result::Removed;
  if (code == "build_mismatch")
    return Result::Version;
  return Result::Unavailable;
}

std::string_view Words(Result result)
{
  switch (result)
  {
  case Result::Waiting:
    return "Waiting...";
  case Result::Ready:
    return {};
  case Result::InvalidFriend:
    return "That isn't a connect code (like ABCD#123)";
  case Result::InvalidRoom:
    return "Check the room code.";
  case Result::Own:
    return "That's your own code. Enter your opponent's.";
  case Result::CodeRequired:
    return "Open your connect code first.";
  case Result::SignIn:
    return "Sign in to YouGame to play Direct";
  case Result::NotFound:
    return "Room not found.";
  case Result::Full:
    return "Room is full.";
  case Result::Expired:
    return "Room expired.";
  case Result::Busy:
    return "Busy. Try again.";
  case Result::Rate:
    return "Too many tries. Try again in a minute.";
  case Result::Removed:
    return "The host removed you from this room.";
  case Result::Version:
    return "Your game version differs from the host's.";
  case Result::Unavailable:
    return "Not ready yet";
  }
  return {};
}

Result OwnStatus()
{
  auto& own = Own();
  std::lock_guard lock(own.mutex);
  return own.status;
}

void ResetOwnCode()
{
  auto& own = Own();
  std::lock_guard lock(own.mutex);
  own.code.clear();
  own.status = Result::Unavailable;
  own.pending = 0;
  own.retry = {};
}

void PollOwnCode()
{
  auto& own = Own();
  std::lock_guard lock(own.mutex);
  if (own.status != Result::Waiting || own.pending)
    return;
  // Only yg_update delivers callbacks. No SDK calls from the menu thread.
  if (yg_connected())
    own.pending = yg_call("mpCode", "{}", 0, OnCode, nullptr);
  if (!own.pending)
  {
    own.status = Result::Unavailable;
    own.retry = Clock::now() + std::chrono::seconds(5);
  }
}
}  // namespace Omc::RoomCodes

namespace Omc::YouGame
{
std::string OwnCode()
{
  if (!ModeReady(OnlineMode::Direct))
    return {};
  auto& own = RoomCodes::Own();
  std::lock_guard lock(own.mutex);
  if (own.code.empty() && own.status != RoomCodes::Result::SignIn &&
      own.status != RoomCodes::Result::CodeRequired &&
      std::chrono::steady_clock::now() >= own.retry)
    own.status = RoomCodes::Result::Waiting;
  return own.code;
}
}  // namespace Omc::YouGame
