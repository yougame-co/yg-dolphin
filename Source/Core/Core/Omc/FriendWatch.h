// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// A friend of a player watches a two-player match. YouGame's room says so to one copy, and says it
// again while somebody watches: {"t":"live","v":1,"base":...,"for":60} or {"t":"live","v":1,"stop":1}.
// Only this decides whether and how long that copy sends its match. It knows no game.

#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include <picojson.h>

namespace OmcKit
{
class LivePermit;
}

namespace Omc
{
// Said to the room after each welcome: this copy understands the message.
inline constexpr const char* FRIEND_WATCH_READY = R"({"t":"live-ready","v":1})";

struct FriendWatch
{
  std::string_view base;  // one of the two addresses, or empty: nobody may watch
  std::shared_ptr<OmcKit::LivePermit> permit;
};

// Written by the thread that reads the room, read by the game's.
class FriendWatchPermission
{
public:
  // The room's message, `size` bytes on the wire. Anything but the two forms above changes nothing.
  void Hear(const picojson::object& frame, std::size_t size);
  // The room this copy sits in and the one other player there, from each frame that names the
  // players. Empty: none, or more than one. Someone else in that seat ends the permission, but a
  // stop still reaches the match with the old player, whose last seconds may be on their way.
  void Seats(std::string_view room, std::string_view other);
  // Out of the room. `back`: after a match, and this copy may take its seat there again.
  void Left(bool back);
  FriendWatch Current() const;

  static std::string OtherPlayer(const picojson::object& frame, std::string_view me);

private:
  mutable std::mutex m_mutex;
  std::string m_room, m_other, m_last_other;
  bool m_seated = false;
  bool m_forgotten = false;  // m_watch.permit is for other players or another room
  FriendWatch m_watch;
};
}  // namespace Omc
