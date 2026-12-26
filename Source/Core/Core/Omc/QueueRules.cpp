// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/QueueRules.h"

#include <array>
#include <string>
#include <utility>
#include <vector>

namespace Omc::QueueRules
{
u64 ServerTimeMs(double value)
{
  // JSON integers beyond 2^53 - 1 aren't exact. Reject them before the conversion.
  if (!(value > 0 && value <= 9007199254740991.))
    return 0;
  const u64 ms = static_cast<u64>(value);
  return static_cast<double>(ms) == value ? ms : 0;
}

End After(u32 checkpoints, bool queued, Cause cause, bool missed_before)
{
  if (checkpoints > 0)
    return {true, queued && cause == Cause::TheyQuit, false};
  if (cause == Cause::Incompatible)
    return {false, false, false};  // no search again into the same game; the side that refused says so
  if (cause == Cause::MissedPick)
    return {false, queued && !missed_before, false, queued && missed_before};
  return {false, queued && cause != Cause::Quit,
          cause != Cause::TheyLeft && cause != Cause::TheyQuit};
}

namespace
{
// The message without its own way on and its full stop.
std::string_view WhatHappened(std::string_view message)
{
  for (const std::string_view tail : std::array<std::string_view, 4>{
           ". Please try again.", ". Please try again", ". Try again.", ". Try again"})
  {
    if (message.size() > tail.size() && message.ends_with(tail))
    {
      message.remove_suffix(tail.size());
      break;
    }
  }
  while (!message.empty() && message.back() == '.')
    message.remove_suffix(1);
  return message;
}
}  // namespace

std::string ComeBackText(std::string_view message, u64 minutes)
{
  message = WhatHappened(message);
  return std::string(message.empty() ? "The match stopped" : message) + ". Come back within " +
         std::to_string(minutes) + " minutes to play on.";
}

std::string RequeueText(std::string_view message)
{
  message = WhatHappened(message);
  if (message.empty())
    return "Searching again...";
  return std::string(message) + ". Searching again...";
}

std::string PlainLine(std::string_view text, std::size_t longest)
{
  std::vector<std::string_view> kept;
  bool space = false;
  for (std::size_t i = 0; i < text.size();)
  {
    const auto byte = [&](std::size_t at) { return static_cast<u8>(text[at]); };
    const u8 first = byte(i);
    const std::size_t len = first < 0x80 ? 1 : first >= 0xc2 && first < 0xe0 ? 2 :
                            (first & 0xf0) == 0xe0 ? 3 : first >= 0xf0 && first < 0xf5 ? 4 : 0;
    u32 point = len == 1 ? first : len ? first & (0x7f >> len) : 0;
    bool valid = len != 0 && i + len <= text.size();
    for (std::size_t k = 1; valid && k < len; ++k)
    {
      valid = (byte(i + k) & 0xc0) == 0x80;
      point = point << 6 | (byte(i + k) & 0x3f);
    }
    if (!valid || (len == 3 && (point < 0x800 || (point >= 0xd800 && point < 0xe000))) ||
        (len == 4 && (point < 0x10000 || point > 0x10ffff)))
    {
      ++i;
      continue;
    }
    const auto character = text.substr(i, len);
    i += len;
    if (point == ' ' || (point >= '\t' && point <= '\r') || point == 0xa0 || point == 0x2028 ||
        point == 0x2029)
    {
      space = !kept.empty();
      continue;
    }
    if (point < 0x20 || (point >= 0x7f && point < 0xa0) || point == 0xad ||
        (point >= 0x200b && point <= 0x200f) || (point >= 0x202a && point <= 0x202e) ||
        (point >= 0x2060 && point <= 0x206f) || point == 0xfeff)
      continue;
    if (std::exchange(space, false))
      kept.push_back(" ");
    kept.push_back(character);
  }
  std::string line;
  const bool cut = kept.size() > longest;
  if (cut)
    kept.resize(longest > 3 ? longest - 3 : 0);
  for (const auto character : kept)
    line += character;
  return cut ? line + "..." : line;
}

bool SetRoomRefused(std::string_view code, std::string_view message)
{
  // ws-client.ts appends an optional ": <words>" after the HTTP status and
  // optional [slug]. Never infer status from the words or a partial number.
  constexpr std::string_view prefix = "the rooms server answered ";
  if (code != "refused" || !message.starts_with(prefix))
    return false;
  message.remove_prefix(prefix.size());
  const auto words = message.find(": ");
  if (words != message.npos && words + 2 == message.size())
    return false;
  const auto answer = message.substr(0, words);
  return answer == "401" || answer == "404 [no_room]";
}

std::string_view Kind(std::string_view t, std::string_view type)
{
  return t.empty() ? type : t;
}

bool ValidProposal(std::string_view id)
{
  if (id.size() != 32)
    return false;
  for (const char c : id)
  {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return false;
  }
  return true;
}

std::string Accept(std::string_view proposal, std::string_view identity)
{
  if (!ValidProposal(proposal))
    return {};
  std::string out = "{\"type\":\"accept\",\"proposal\":\"" + std::string(proposal) + "\"";
  if (identity.size() >= 2 && identity.front() == '{' && identity.back() == '}')
    out += ",\"identity\":" + std::string(identity);
  return out + "}";
}

std::string DidntStart(std::string_view proposal)
{
  if (!ValidProposal(proposal))
    return {};
  return "{\"type\":\"didnt-start\",\"proposal\":\"" + std::string(proposal) + "\"}";
}

std::string Ping(u64 at_ms)
{
  // `t`: read on both wires (an opted-in search reads `type` too, a search the app opened only `t`).
  return "{\"t\":\"ping\",\"at\":" + std::to_string(at_ms) + "}";
}

bool LinkFailed(std::string_view event, std::string_view code)
{
  return event == "close" && (code == "unreachable" || code == "peer_silent");
}

bool LinkRoomClosedIsLobby(bool room_said_closing, bool room_connected)
{
  return room_said_closing || !room_connected;
}

bool RoomEnding(std::string_view kind)
{
  return kind == "roomClosed" || kind == "ended" || kind == "end";
}

bool MaySendDidntStart(std::string_view proposal, u64 since_go_ms, bool connected)
{
  return ValidProposal(proposal) && !connected && since_go_ms < GO_GRACE_MS;
}

bool OurLink(double link, std::optional<u16> current, std::optional<u16> given)
{
  return (current && *current == link) || (given && *given == link);
}

bool DidntStartOnFail(bool my_link_failed, std::string_view proposal, u64 since_go_ms,
                      bool connected)
{
  return my_link_failed && MaySendDidntStart(proposal, since_go_ms, connected);
}

const char* RoomClosedLine(int code)
{
  switch (code)
  {
  case 4001:
    return "The host removed you from this room.";
  case 4012:
    return "The host ended the room.";
  case 4013:
    return "The lobby was closed.";
  case 4004:  // Over: its match is done and the others have left, or it no longer takes this seat.
  case 4011:  // Reset by the server.
    return "The room was closed.";
  default:
    return nullptr;
  }
}

std::string_view PathName(StartFail why)
{
  switch (why)
  {
  case StartFail::LinkFailed:
    return "the match failed to start (link NO)";
  case StartFail::NoOpponent:
    return "the other player didn't arrive";
  case StartFail::RoomClosed:
    return "the room closed before the match";
  case StartFail::Other:
    break;
  }
  return "none";
}

bool DidntStartFor(StartFail why, std::string_view proposal, u64 since_go_ms, bool connected)
{
  return why != StartFail::Other && MaySendDidntStart(proposal, since_go_ms, connected);
}

bool OptedIn(std::string_view t, std::string_view type)
{
  return !type.empty() || t == "proposal";
}

bool HoldAfter(bool opted_in, std::string_view kind, std::string_view proposal)
{
  return opted_in && kind == "go" && ValidProposal(proposal);
}
}  // namespace Omc::QueueRules
