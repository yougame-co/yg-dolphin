// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <cstddef>
#include <memory>

#include "Common/CommonTypes.h"

struct omc0_session;

namespace OmcKit
{
class LivePublisher;
}

namespace Omc
{
class MatchSet;
struct FriendWatch;

// One feed per game. Only the session thread touches this object or the match record.
class CupLive
{
public:
  CupLive();
  ~CupLive();

  // Tests can substitute an in-memory receiver. Its context must live through Drain().
  using Post = int (*)(void*, const char*, const u8*, std::size_t);
  void Start(omc0_session* session, u8 port, const MatchSet& match, Post post = nullptr,
             void* context = nullptr) noexcept;
  // No cup: a friend may watch. From Start until Finish or Stop, after every update. The feed opens
  // with the first permission, also in the middle of the game, once per game. Later calls only copy.
  void Watch(omc0_session* session, u8 port, const FriendWatch& watch, Post post = nullptr,
             void* context = nullptr) noexcept;
  void Capture(omc0_session* session);
  void Finish(omc0_session* session);
  void Stop();

  // Only at application shutdown, never between games: waits this long for what is still to send,
  // then breaks it off. False when it had to.
  static bool Drain(std::chrono::milliseconds most = std::chrono::seconds(7));

private:
  std::unique_ptr<OmcKit::LivePublisher> m_publisher;
  bool m_unwatched = false;  // a game that is no cup's runs, and no feed was opened for it yet
};
}  // namespace Omc
