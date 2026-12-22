// Private bridge from the driver's serialized notes to Find (UI) and Menu (any thread).
// No driver, host or game calls while holding this mutex.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <mutex>
#include <optional>
#include <string_view>

#include "OmcKitMenu.h"

namespace OmcKit::detail
{
inline std::mutex event_lock;
inline OmcKitMenu::Status game;
inline OmcKitFind::Outcome end;

// Protected by event_lock. Keep a finished match separate so a new link can
// never become the previous game's CSS snapshot or the target of its leave.
struct Ownership
{
  bool claimed = false;
  bool leave = false;
  std::optional<OmcKitMenu::Status> finished;
};
inline Ownership owner;

inline void DriverNote(std::string_view what, std::string_view text, bool owned,
                       const omc_drv_status& status, std::any& setup)
{
  using namespace OmcKitMenu;
  if (what != "meeting" && what != "over" &&
      (!owned || (what != "connected" && what != "loading" && what != "playing")))
    return;
  std::lock_guard guard(event_lock);
  if (what == "meeting")
  {
    game = {};
    end = {};
    owner.leave = false;
  }
  else if (what == "over")
  {
    // Only the driver's structured left:<wire reason> carries peer-supplied data.
    // Keep unknown reasons out of the UI. The driver supplies its own line for other ends.
    const bool left = text.starts_with("left:");
    const std::string reason = left ? std::string(text.substr(5)) : "ended";
    end = {OmcKitFind::OMC_MATCH_ENDED, left ? omc_left_text(reason.c_str()) : std::string(text),
           {}, {}, reason};
    game = {};
    if (owned)
    {
      game.driver = DriverState::Over;
      game.outcome = end;
      game.text = end.text;
    }
    owner.leave = false;
    if (owner.claimed && !owner.finished)
      owner.finished = game;
  }
  else if (owned && what == "connected")
  {
    game.phase = Phase::Connected;
    game.driver = DriverState::Choosing;
    game.host = status.host != 0;
    game.peer = status.peer.name ? status.peer.name : "";
    game.text = text;
  }
  else if (owned && game.phase == Phase::Connected)
  {
    if (what == "loading")
    {
      game.driver = DriverState::Loading;
      game.setup = std::move(setup);
    }
    else if (what == "playing")
      game.driver = DriverState::Playing;
    game.text = text;
  }
}

// The driver owns the strings only until its next update. Capture one value
// snapshot before publishing it to the CPU thread of a game-owned profile.
inline void GroupNote(const omc_status_v4& status, std::string names, std::any* setup)
{
  GroupStatus snapshot;
  snapshot.Update(status);
  std::lock_guard guard(event_lock);
  game.phase = OmcKitMenu::Phase::Connected;
  game.host = status.local_peer == 0;
  game.driver = status.state == std::string_view("playing") ? DriverState::Playing :
                status.state == std::string_view("loading") ? DriverState::Loading :
                                                              DriverState::Choosing;
  game.text = names;
  game.peer = std::move(names);
  game.group = std::move(snapshot);
  if (setup)
    game.setup = std::move(*setup);
}

inline OmcKitFind::Outcome MatchEnd()
{
  std::lock_guard guard(event_lock);
  return end;
}
}  // namespace OmcKit::detail
