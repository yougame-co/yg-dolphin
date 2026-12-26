// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/CupLive.h"

#include <chrono>
#include <string>
#include <string_view>
#include <utility>

#include "Core/Omc/Archive.h"
#include "Core/Omc/FriendWatch.h"
#include "Core/Omc/MatchSet.h"
#include "Core/Omc/OMC0/live.h"
#include "omc/brawl_pplus0.h"
#include "OmcKitLive.h"

namespace Omc
{
namespace
{
bool Allowed(std::string_view base)
{
  if (!OmcKit::LiveBase(base))
    return false;
  base.remove_prefix(std::string_view("https://").size());
  if (base.ends_with('/'))
    base.remove_suffix(1);
  const auto path = base.find('/');
  const auto host = base.substr(0, path);
  return path != base.npos && base.substr(path) == "/api/omc/live" &&
         host.find(':') == host.npos && (host == "yougame.co" || host.ends_with(".yougame.co"));
}

int SafeSetup(const u8* setup, std::size_t size) noexcept
{
  try
  {
    return omc_bpp0_check(OMC_BPP0_1V1, setup, size, nullptr, 0, 3) == 0 &&
           Archive::SafeSetup({setup, size});
  }
  catch (...)
  {
    return 0;
  }
}

int Send(void* context, const char* suffix, const u8* bytes, std::size_t size) noexcept
{
  try
  {
    return OmcKit::PostLive(context, suffix, bytes, size);
  }
  catch (...)
  {
    return 0;
  }
}
}  // namespace

CupLive::CupLive() = default;
CupLive::~CupLive() = default;

void CupLive::Start(omc0_session* session, u8 port, const MatchSet& match, Post post,
                    void* context) noexcept
{
  Stop();
  m_unwatched = !match.Cup();
  if (!match.Cup() || match.Ended() || port > 1 || !Allowed(match.LiveBase()))
    return;

  try
  {
    const auto policy = OmcKit::LiveCupPolicy(OMC_BPP0_PROFILE);
    std::unique_ptr<omc_live, decltype(&omc_live_free)> live(
        omc0_live_open(session, &policy, static_cast<u8>(1u << port), SafeSetup), omc_live_free);
    if (!live)
      return;

    std::string base = match.LiveBase();
    m_publisher.reset(new OmcKit::LivePublisher(live.release(), std::move(base), post ? post : Send,
                                                post ? context : nullptr));
  }
  catch (...)
  {
    // Viewing is optional, including when a worker cannot start.
  }
}

void CupLive::Watch(omc0_session* session, u8 port, const FriendWatch& watch, Post post,
                    void* context) noexcept
{
  if (m_unwatched && session && port <= 1 && watch.permit && watch.permit->Open())
  {
    m_unwatched = false;
    try
    {
      const auto policy = OmcKit::LiveFriendPolicy(OMC_BPP0_PROFILE, port);
      std::unique_ptr<omc_live, decltype(&omc_live_free)> live(
          omc0_live_open(session, &policy, static_cast<u8>(1u << port), SafeSetup), omc_live_free);
      if (live)
      {
        m_publisher.reset(new OmcKit::LivePublisher(live.release(), std::string(watch.base),
                                                    post ? post : Send, post ? context : nullptr,
                                                    {}, watch.permit));
      }
    }
    catch (...)
    {
      // As in Start.
    }
  }
  Capture(session);
}

void CupLive::Capture(omc0_session* session)
{
  if (m_publisher && session)
    m_publisher->Capture(omc0_session_record(session));
}

void CupLive::Finish(omc0_session* session)
{
  if (m_publisher && session)
    m_publisher->Finish(omc0_session_record(session));
  m_unwatched = false;
  // Finish hands the worker copies of the tail. The next game can replace the record immediately.
  m_publisher.reset();
}

void CupLive::Stop()
{
  m_unwatched = false;
  m_publisher.reset();  // An unfinished publisher requests withdrawal on either seat.
}

bool CupLive::Drain(std::chrono::milliseconds most)
{
  return OmcKit::LivePublisher::Drain(most);
}
}  // namespace Omc
