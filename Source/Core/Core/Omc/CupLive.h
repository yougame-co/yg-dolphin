// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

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
  void Capture(omc0_session* session);
  void Finish(omc0_session* session);
  void Stop();

  // Only at application shutdown, never between games.
  static bool Drain();

private:
  std::unique_ptr<OmcKit::LivePublisher> m_publisher;
};
}  // namespace Omc
