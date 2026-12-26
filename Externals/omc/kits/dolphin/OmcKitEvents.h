// Private bridge from the driver's serialized notes to Find (UI) and Menu (any thread).
// No driver, host or game calls while holding this mutex.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <atomic>
#include <mutex>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "OmcKitMenu.h"
#include "OmcProfile.h"
#include "../../src/session_internal.h"

namespace OmcKit::detail
{
// ParseWatchArgs runs before Qt. The window registers its offline boot later,
// possibly after SI has already asked for a pad.
inline std::atomic<bool> watch_startup{false};
// Main thread only. A file launch can have no game paths. A shared launch
// loses its pending request as soon as boot succeeds.
inline bool app_watch_launch = false;
// Guest timestamp of the first recorded inputs applied at At::Frame.
// The video thread samples it without taking the driver's lock.
inline std::atomic<uint64_t> watch_frame_ticks{UINT64_MAX};

inline bool SharedId(std::string_view id)
{
  return id.size() == 39 && id.starts_with("shared:") &&
         id.find_first_not_of("0123456789abcdef", 7) == id.npos;
}

// Main thread only. A failed launch remains here with no paths until exit
// so the same app's fallback offers cannot restart it.
// This is a request, not a selected recording. Watching() must stay false
// until verification or Dolphin will exit when it finds no game to boot.
struct SharedLaunch
{
  std::string id;
  std::vector<std::string> targets;
  bool failed = false;

  void Fail()
  {
    id.clear();
    targets.clear();
    failed = true;
  }
};
inline std::optional<SharedLaunch> shared_launch;

// A YouGame queue match's shared replay, when the fork set no Options::archive. The kit
// keeps one scope per profile and mode for the life of the process and passes it as the
// archive's ctx. Find's transport recognizes the safe setup and forwards the vote and the
// public file to the online library's uploader.
struct ArchiveScope
{
  std::string profile, mode;
};
// Never send the account provider or an account identifier to Native.
std::string GuestName(std::string& account);
struct ArchiveTransport
{
  int (*safe_setup)(void* scope, const uint8_t* setup, size_t len);
  int (*handoff)(void* scope, const uint8_t* vote, size_t vote_len, const uint8_t* file, size_t bytes);
  bool share_replay = true;
};
// Find calls this right before Matched with a YouGame queue or joint pool ticket. Matched
// then lets the driver publish that match through the transport and disarms it again.
// Null: this match publishes nothing unless the fork set Options::archive.
void ArmQueueArchive(const ArchiveTransport* transport);

// Select the exact bytes returned by the app. Only the archive verifier
// path supplies a release. No path lookup between verification and boot.
Launch SelectReplay(std::string_view bytes, std::optional<std::string_view> shared_release);

inline std::mutex event_lock;
inline OmcKitMenu::Status game;
// A complete setup and even the first frame can arrive between UI polls.
// Track the driver edges, including for profiles without a game-owned menu.
struct LinkStatus
{
  OmcKitFind::Outcome outcome;
  bool from_queue = false;
  bool no_result_drop = false;
  bool waiting_for_menu = false;
  Profile::Quit quit = Profile::Quit::None;
  DriverState phase = DriverState::Meeting;

  bool PrelockDrop() const
  {
    return phase < DriverState::Loading &&
           (outcome.reason == "quit" || outcome.reason == "timeout" ||
            outcome.reason == "pick-timeout");
  }

  bool ResumeQueue() const { return from_queue && (PrelockDrop() || no_result_drop); }

  OmcKitFind::Outcome RetryNotice() const
  {
    if (no_result_drop)
      return {OmcKitFind::OMC_PEER_LEFT, quit != Profile::Quit::None ? outcome.text :
                                         "The match ended with no result", {}, {}, "peer_left"};
    const char* reason = outcome.reason == "pick-timeout" ? "pick-timeout" : "quit";
    return {OmcKitFind::OMC_PEER_LEFT, omc_left_text(reason), {}, {}, "peer_left"};
  }

  bool Refused() const
  {
    return outcome.reason == "engine-release" || outcome.reason == "input-schema" ||
           outcome.reason == "update_required";
  }
};
inline LinkStatus link_status;

// Before the driver's "over": its text only says whose game closed first.
inline void QuitBy(Profile::Quit quit)
{
  std::lock_guard guard(event_lock);
  link_status.quit = quit;
}

// Protected by event_lock. Keep a finished match separate so a new link can
// never become the previous game's CSS snapshot or the target of its leave.
struct Ownership
{
  bool claimed = false;
  bool leave = false;
  bool cancel_search = false;
  std::optional<OmcKitMenu::Status> finished;
};
inline Ownership owner;

#if OMC_KIT_POOL_FIRST
// Only the synchronous generation handoff on Poll's thread may claim before HELLO.
inline thread_local bool claiming_search = false;
#endif

inline const char* SinglesResult(const omc_record* record, uint8_t local, const char* fallback)
{
  omc_result r{};
  if (!record || omc_record_result(record, &r) || r.n_ports != 2 || (local != 1 && local != 2))
    return fallback;
  const auto& a = r.ports[0];
  const auto& b = r.ports[1];
  if (a.port > 1 || b.port > 1 || a.port == b.port)
    return fallback;
  if (a.placement == 1 && b.placement == 1)
    return "Draw";
  if (!((a.placement == 1 && b.placement == 2) || (a.placement == 2 && b.placement == 1)))
    return fallback;
  const auto winner = a.placement == 1 ? a.port : b.port;
  return (local & (1u << winner)) ? "You won" : "Your opponent won";
}

inline void DriverNote(std::string_view what, std::string_view text, bool owned,
                       const omc_drv_status& status, std::any& setup, const char* local_name = "",
                       omc_end_state result = OMC_END_NONE)
{
  using namespace OmcKitMenu;
  if (what != "meeting" && what != "over" && what != "loading" && what != "playing" &&
      what != "connected")
    return;
  std::lock_guard guard(event_lock);
  if (what == "connected")
    link_status.phase = DriverState::Choosing;
  else if (what == "loading" || what == "playing")
    link_status.phase = what == "playing" ? DriverState::Playing : DriverState::Loading;
  if (what == "meeting")
  {
    link_status = {};
    // A claimed queue stays on the search screen through the next HELLO.
    if (game.phase != Phase::Searching)
      game = {};
    owner.leave = false;
  }
  else if (what == "over")
  {
    // Only the driver's structured left:<wire reason> carries peer-supplied data.
    // Keep unknown reasons out of the UI. The driver supplies its own line for other ends.
    const bool left = text.starts_with("left:");
    const std::string reason = left ? std::string(text.substr(5)) : "ended";
    auto& end = link_status.outcome;
    end = {OmcKitFind::OMC_MATCH_ENDED, left ? omc_left_text(reason.c_str()) : std::string(text),
           {}, {}, reason};
    // During HELLO the driver delivers these LEAVEs as OMC_REJECTED instead.
    if (text == OMC_ENGINE_MISMATCH)
      end.reason = "engine-release";
    if (text == OMC_INPUT_MISMATCH)
      end.reason = "input-schema";
    if (text == "void_all" || text == "desync" || text == "update_required")
    {
      end.reason = text;
      end.text = text == "void_all" ? "A player disconnected. This match won’t count." :
                 text == "desync" ? "The games fell out of sync. This match won’t count." :
                                    "The players need compatible game versions to play together.";
    }
    using Quit = Profile::Quit;
    // Whoever quit this match wants out of the queue, even if the link was lost before the quit
    // could end it. Before "playing" the mark can still be the last match's.
    const bool we_quit = link_status.quit == Quit::Here && link_status.phase == DriverState::Playing;
    const bool peer_quit = text == "left:quit" && link_status.phase == DriverState::Playing;
    if (!peer_quit && text != "You left the match")
      link_status.quit = Quit::None;  // it ended some other way
    else if (peer_quit && link_status.quit == Quit::None)
      link_status.quit = Quit::There;
    if (link_status.quit != Quit::None)
      end.text = link_status.quit == Quit::Here  ? "You left the match" :
                 link_status.quit == Quit::There ? "The other player left the match" :
                                                   "Match over: a player quit";
    // An acknowledged result and a one-sided finish both keep the post-game flow.
    // Use the serialized driver phase even if Find missed the whole match.
    // A player who stayed drops out of the match too, even when their own game closed it first.
    link_status.no_result_drop = result != OMC_END_RESULT && !link_status.Refused() &&
        (result == OMC_END_VOID || text == "void_all" || text == "desync" ||
         link_status.quit == Quit::There ||
         (left && link_status.phase >= DriverState::Loading));
    game = {};
    if (owner.leave || result == OMC_END_RESULT || we_quit || link_status.quit == Quit::Here)
      link_status.from_queue = false;
    link_status.waiting_for_menu = link_status.from_queue && link_status.no_result_drop &&
                                   link_status.phase >= DriverState::Loading;
    if (owned && owner.claimed && !owner.finished && link_status.ResumeQueue())
    {
      // Claim retired the game's original search. Publishing a disconnected
      // snapshot here would make it clean up the lock and go idle before Poll.
      game.phase = Phase::Searching;
      return;
    }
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
    game.local_name = local_name;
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
  game.local_name = snapshot.local < snapshot.roster.n_peers ? snapshot.peers[snapshot.local].name : "";
  game.peer = std::move(names);
  game.group = std::move(snapshot);
  if (setup)
    game.setup = std::move(*setup);
}

// CPU thread, after EndPort and Ended. Let a game-owned HUD see the drop
// until the guest returns, without giving its CSS a terminal search snapshot.
inline bool BeginMenuReturn()
{
  std::lock_guard guard(event_lock);
  if (!link_status.waiting_for_menu)
    return false;
  if (game.phase == OmcKitMenu::Phase::Searching)
    game.outcome = link_status.outcome;
  return true;
}

inline void MenuRestored()
{
  std::lock_guard guard(event_lock);
  link_status.waiting_for_menu = false;
  if (game.phase == OmcKitMenu::Phase::Searching)
    game.outcome = {};
}

inline bool ResumeCancelled()
{
  std::lock_guard guard(event_lock);
  return owner.cancel_search;
}

// A failed or cancelled replacement search has no driver end of its own.
inline void EndResume(const OmcKitFind::Outcome& outcome)
{
  std::lock_guard guard(event_lock);
  owner.cancel_search = false;
  if (game.phase != OmcKitMenu::Phase::Searching)
    return;
  game = {};
  game.driver = DriverState::Over;
  game.outcome = outcome;
  game.text = outcome.text;
  if (owner.claimed)
    owner.finished = game;
}

inline void FollowQueueLink()
{
  std::lock_guard guard(event_lock);
  link_status.from_queue = true;
}

inline LinkStatus MatchEnd()
{
  std::lock_guard guard(event_lock);
  return link_status;
}

#if OMC_KIT_V4
// The native relay failed. The group driver emits the same void as a local leave.
void GroupTransportLost();
#endif

// The CPU can observe the departure before the next Find timer tick.
inline bool PendingResume()
{
  const auto state = OmcKitFind::State();
  return (state == OmcKitFind::SearchState::Linking || state == OmcKitFind::SearchState::Playing) &&
         MatchEnd().ResumeQueue();
}
}  // namespace OmcKit::detail
