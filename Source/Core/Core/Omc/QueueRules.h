// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// What happens when a cross-play match ends, and the words Find a match sends on YouGame's queue
// socket (rooms' /match, opted in with accept=1). No state: the finder and the live match keep it.
//
// A match that ends before its first checkpoint never started: no receipt. One that came from Find a
// match goes straight back into the queue, unless this player left or missed two picks in a row.
// One by join code, or another matchmaker's, goes back to the menu.

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "Common/CommonTypes.h"

namespace Omc::QueueRules
{
// rooms' ACCEPT_MS: a proposal not accepted by then ends the search (4002).
constexpr u64 ACCEPT_MS = 5'000;
// rooms' GO_GRACE_MS: didnt-start is heard only this long after go.
constexpr u64 GO_GRACE_MS = 90'000;
// A search pings this often, the whole time; 75 s of silence ends it.
constexpr u64 PING_MS = 15'000;
// A search whose socket dropped opens again with the same ticket within this, keeping its waiting time.
constexpr u64 REDIAL_MS = 60'000;

// A set's `expires` is the server's clock, and only the server judges it: this PC's may be hours off.
// Here a set only stops waiting for its room this long after go, on the steady clock. The server's
// longest set (best of five) has 150 minutes, so this never runs out first.
constexpr u64 SET_WAIT_MS = 180 * 60'000;
// A Unix time in whole milliseconds, or 0. Never compared with this PC's clock.
u64 ServerTimeMs(double value);

// A sentence from the server as one line of plain text for a panel: control and direction characters
// and broken UTF-8 out, whitespace folded, at most `longest` characters.
std::string PlainLine(std::string_view text, std::size_t longest = 90);

// Why the match ended, from this side.
enum class Cause
{
  TheyLeft,  // the other player left, or stalled on their picks
  MissedPick,  // this player's character or stage pick timed out
  GaveUp,    // this side couldn't reach them or couldn't load the match
  Quit,      // this player chose to leave
  TheyQuit,  // the other player quit a shared-queue match in play. The one who stayed searches on
  // The other player's game can't play this one (their "engine-release" leave or refusal, before the first
  // checkpoint): searching again would meet it again. The search ends here, with that said.
  Incompatible,
};

struct End
{
  bool receipt;      // a match that counts: its signed result goes out
  bool requeue;      // back into the same Find a match queue
  bool didnt_start;  // tell the launcher (omc_didnt_start): the others search again
  bool stop_search = false;  // a second missed pick: cancel before the session's linger
};

End After(u32 checkpoints, bool queued, Cause cause, bool missed_before = false);

// The session can outlive a result for a rematch. Once that result is in, either a peer leave
// or a lost connection ends the pairing without changing the result or reusing its search.
enum class FollowUp
{
  Requeue,
  AfterResults,
  OverResults,  // a post-match error
  OpponentLeft,  // tell the player now, offer the panel once they confirm their result
};

constexpr FollowUp OnClose(bool match_already_over, Cause cause, const End& end,
                           bool opponent_left = false)
{
  if (match_already_over && cause != Cause::Quit)
    return opponent_left ? FollowUp::OpponentLeft : FollowUp::OverResults;
  return end.requeue ? FollowUp::Requeue : FollowUp::AfterResults;
}

// "Couldn't reach the other player. Try again" -> "Couldn't reach the other player. Searching again..."
std::string RequeueText(std::string_view message);
// The same for a tournament match that was broken off and can still be played on.
std::string ComeBackText(std::string_view message, u64 minutes);

// Only an unambiguous broker refusal can retire the ticket before its expiry.
bool SetRoomRefused(std::string_view code, std::string_view message);

// A frame's kind: `t` in ours, `type` in the open wire an opted-in search gets.
std::string_view Kind(std::string_view t, std::string_view type);
// A proposal id as rooms makes them: 32 lowercase hex digits.
bool ValidProposal(std::string_view id);
// Empty when the id isn't one. `identity`: this seat's proof, a JSON object as text, sent as the
// accept's "identity" (rooms signs the match's omc ticket with it); empty for none.
std::string Accept(std::string_view proposal, std::string_view identity = {});
std::string DidntStart(std::string_view proposal);
std::string Ping(u64 at_ms);
// The library's "direct" push saying the match's link never came up, or went quiet.
bool LinkFailed(std::string_view event, std::string_view code);
// didnt-start may go: the link failed before the match connected, within the grace after go.
bool MaySendDidntStart(std::string_view proposal, u64 since_go_ms, bool connected);
// The match's link closed with code room_closed. That code says the room ended for the copy that
// closed the link, which is also what the other copy's own Stop game, quit or crash sends (its app
// closes its room connection, and its bye carries room_closed). It is the lobby's end here only
// when this side's room says so too: it sent roomClosed or ended, or this side's connection to it
// is gone. Otherwise the other player left, and this side's lobby is still open.
bool LinkRoomClosedIsLobby(bool room_said_closing, bool room_connected);
// A room frame saying the room is ending for everyone, before its close code.
bool RoomEnding(std::string_view kind);
// What the player reads when the room closed their connection before a match, by its close code.
// Null when the code says nothing about the room (a network loss, another window).
const char* RoomClosedLine(int code);
// A "direct" push is this match's only when its link id is the link this side holds or gave the game.
// With neither known it is an earlier match's late close, never this one's didnt-start.
bool OurLink(double link, std::optional<u16> current, std::optional<u16> given);
// The match failed here because this side's link settled NO: didnt-start goes then, since the
// library's direct close may come only after the held socket is gone.
bool DidntStartOnFail(bool my_link_failed, std::string_view proposal, u64 since_go_ms,
                      bool connected);

// Why a Find a match match failed before it started, on this side.
enum class StartFail
{
  Other,        // the other player left, or their link failed: theirs to tell
  LinkFailed,   // this side's link settled NO
  NoOpponent,   // the other copy never came to the room (OPPONENT)
  RoomClosed,   // the match's room closed before the match
};
// The path name the log gives a didnt-start sent for it.
std::string_view PathName(StartFail why);
// didnt-start goes for a failed start of this side's, or a dead other copy, within the grace.
bool DidntStartFor(StartFail why, std::string_view proposal, u64 since_go_ms, bool connected);

// A search asked for accept=1 is on the open protocol only once a proposal or a `type` frame
// arrives: an app without it opens a plain search and passes plain `t`/matched frames.
bool OptedIn(std::string_view t, std::string_view type);
// After go, the search's socket is held for didnt-start: on the open protocol, for a go naming
// its proposal.
bool HoldAfter(bool opted_in, std::string_view kind, std::string_view proposal);

// ---- the seat order: who is P1 ----
// The player rooms list first is P1 on every client. Rooms number a pair's two players, and
// player 0 hosts the OMC0 session. The host's SETUP puts its own player on the low port, which is
// P1 (the kit's driver does the same for its OMC_MACHINE 0, and the signed ticket lists machine 0
// first). The guest takes its port from that SETUP. Who connected, joined or said HELLO first
// never counts, so two clients can't disagree about it. Pure.
//
// A queue's go numbers the two players by its slot: 0, else 1.
constexpr int QueuePlayer(double slot)
{
  return slot == 0 ? 0 : 1;
}
// In a friend's room the room's host is player 0. A room that names no host makes the lower
// player id player 0; both copies work that out alike.
constexpr int RoomPlayer(std::string_view host, std::string_view me, std::string_view peer)
{
  return (host.empty() ? me < peer : host == me) ? 0 : 1;
}
// Whether this player hosts the OMC0 session: player 0, also a matchmaker's go's machine 0.
constexpr bool Hosts(int player)
{
  return player == 0;
}
}  // namespace Omc::QueueRules
