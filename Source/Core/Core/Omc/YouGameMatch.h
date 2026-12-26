// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Finds an opponent through YouGame and hands the match over as a join code. Hosted pools use
// the online library's stdio relay. Other copies use the app or the library when no app is running.
// It knows nothing about how the match is played. Player 0's copy is asked for a join code
// (CodeNeeded), the code reaches the other copy through the YouGame room, and both get Matched.
//
// The same protocol as the YouGame patches for Dolphin's Qt frontend (YouGameMatch there), so copies of
// different builds meet. It has a thread of its own; every function here is for any thread.

#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/Omc/Archive.h"
#include "Core/Omc/FriendWatch.h"
#include "Core/Omc/OnlineModes.h"
#include "Core/Omc/YouGameLink.h"
#include "omc/identity.h"

struct yg_host;

namespace Omc
{
struct HostedRoom;
struct RankedSetNote;
struct RoomSwitch;
}

namespace Omc::YouGame
{
struct MeshMatch;
struct News
{
  enum class Kind
  {
    Status,      // text: what is going on
    VersionNotice,  // text: extra line on a search, empty to remove it
    NewVersion,  // text: a newer version is out, once per start. This copy plays on
    Failed,      // text: why there is no match; room: the friend's room it failed in, or empty
    CodeNeeded,  // call SetJoinCode
    Matched,     // text: the join code
  };
  Kind kind;
  std::string text = {};
  int player = 0;  // Matched: 0 made the code, 1 joins with it
  // Matched: carries the packets. No match starts when it can't open.
  YouGameLinkCalls link = {};
  // Matched: signs the match's result for this player. Null: nobody's, and the match plays the same.
  std::shared_ptr<const omc_identity> me = {};
  // Matched: Find a match found it. One that never starts goes back into the same queue (Requeue).
  // Failed: the menu's 2v2 search had found its match, which then couldn't start.
  bool queued = false;
  // Matched: YouGame's room for the match, or empty. Names the match's record (Omc/Records.h).
  std::string room = {};
  // Matched: the matchmaker's replay-equivalence group for this match (the go's equiv tags, sorted and
  // comma-joined, for omc_config.equiv), or empty: only equal fingerprints meet.
  std::string equiv = {};
  // A v4 handoff never opens a legacy join code. Failed: the handed-off match that ended with it, if
  // any. The match says so itself (its void_all).
  std::shared_ptr<MeshMatch> mesh = {};
  // Matched (1v1): this player's seat declaration, from the claims of the mpTicket the match was found
  // with, for the replay archive (Archive::FromMpTicket). Null: the ticket has none.
  std::optional<Archive::Declaration> declaration = {};
  // Matched and Failed: the mode this copy searched with. Its set length is Info(mode).wins_needed.
  OnlineMode mode = OnlineMode::Unranked;
  // Failed: YouGame's own word for the refusal ("no_room"), or empty. The menu can ask for the code again.
  std::string refused = {};
  // Matched: the go's `set` object as JSON {id, bestOf, winsRequired, expires}, or empty: no set.
  std::string set = {};
  bool paired = false;  // Return both friends to the menu when this search ends.
  std::string cup = {};  // go.cup, separate from the four-field set grant
  // Failed: only the way back into the lobby's room after a match (WaitInRoom) failed, at once or
  // before it got there. Why that match ended says more.
  bool returning = false;
};

// News::refused when a newer build has replaced this copy: no search helps until the player has it.
bool OutOfDate(std::string_view refused);
// What the player reads then, with the address of the game's own page.
std::string OutOfDateLine();
// Online play isn't there for this copy yet, or not at all (News::refused).
constexpr std::string_view APP_NOT_READY = "app_not_ready";

// The build's yougame-native.json, next to the program, declares the mode this copy searches with
// ("unranked" in an omc-0 pool), or $OMC_POOL names that pool. Either arms the online menu,
// closed at boot and opened by Escape or Z and Start (crossplay.28).
// With Orca's bridge only an explicit valid OMC_POOL can opt in. A replay or local pack stays
// offline.
bool ArmedByBuild();
// The native finder uses the app's broker over the overlay bridge. Orca must not queue
// or run the drop-in session.
bool HostedPool();
bool CanSwitchRooms();
// CPU thread at an idle boundary. Leave first, then wait for the guest and the old room to drain.
void SwitchRoom(std::shared_ptr<RoomSwitch> request);
// The queues a hosted pool's search asks for: casual (`ranked` false) where HostedPool; ranked only
// once its mode is on (OnlineModes.h). Until then Orca's Online -> Ranked stays local in such a
// pool (UX/MenuEvents.cpp), and the page's `embed queue ranked` finds no queue there
// (UX/PagePick.h). Any thread.
bool PoolSearches(bool ranked);
// Whether the menu can start a search in `mode` now: this build plays it and the app has a pool for
// it (its hello's "omcPools"). UNRANKED always. Otherwise the menu says "Not ready yet". Any thread.
bool ModeReady(OnlineMode mode);
// A search asked for (FindMatch, Requeue) that the finder hasn't reported on yet, or one it reports
// searching or paired (as `orca state searching|matched` says in a hosted finder): a Find a match
// would leave it. Any thread; false before Start.
bool Searching();
// A search requested during a cache miss goes out once verification passes.
bool CheckingFiles();
// The overlay asked to leave. Consumed on the game thread, including during a match.
bool TakeOverlayLeave();
// Tests only: the next TakeOverlayLeave sees the button pressed.
void OverlayLeaveForTests();
// Once. Does nothing without the library, unless the YouGame app started this copy.
// Tests can supply an in-process host in place of loading the native library.
// An injected host can also simulate a mesh build with a synthetic card fingerprint.
void Start(const yg_host* online_for_tests = nullptr, std::string_view mesh_test_fingerprint = {});
// Queue a test action on the finder thread to order calls within a single tick.
void PostForTests(void (*call)());
void RepeatHelloForTests();
void AdvanceRoomTimeForTests(std::chrono::steady_clock::duration elapsed);
bool HasPendingMeshForTests();
HostedRoom CommittedRoomForTests();
int DiscardedRoomCallsForTests();
// How many times Leave was called, a finder started or not.
int LeaveCallsForTests();
// Reports and aborts of a set (SendSet).
int SetCallsForTests();
int FailedStartCallsForTests();
// How often the game was stopped for the page (QuitToApp).
int QuitCallsForTests();
// The last mesh or room switch failure check, or empty if none failed.
std::string LastRoomFailureForTests();
bool Started();
bool StartedByApp();
// Signed in to YouGame from this copy itself, with no app running.
bool CanSignOut();
// The player's YouGame name, or empty: not signed in, or not known yet.
std::string PlayerName();
// The signed-in standalone player used an account seat or a test guest eligible to record.
bool CanRecord();
// Hands the closed record's serialized bytes to the finder for hashing and notification.
void RecordSaved(std::string name, std::shared_ptr<u8> bytes, size_t size);
void SignOut();
// Tests only: every mode counts as on, whatever OnlineModes.h says; the app's pools still decide.
void AllModesForTests(bool on);
// Tests only: this one mode counts as on, as its line in OnlineModes.h would make it.
void SwitchOnForTests(OnlineMode mode);
// UNRANKED.
void FindMatch();
// The mode picked in the menu. One that is off says so (Failed) and asks YouGame for nothing.
void FindMatch(OnlineSearch search);
// Whether YouGame's ticket answers the search it was asked for (UNRANKED's is used as it comes). A
// site that doesn't know a search's field would answer with a ticket for the open queue: a stranger.
bool MeetsForTests(OnlineMode mode, const std::string& code, const std::string& answer);
// The short code of the room this copy made or joined (OnlineMode::Room), to show to the player.
// Empty: none yet. Any thread.
std::string RoomCode();
std::string TakeCupCode();
// The app sent a tournament code that nobody took yet. Any thread.
bool HasCupCode();
// As the app's hello brings one.
void CupCodeForTests(std::string code);
// Unix milliseconds for this short code only. Zero if unknown or the room changed.
u64 RoomCodeUntil(std::string_view code);
// The owner named in the current 1v1 room roster. Empty before welcome or after leaving.
std::string RoomHostName();
// A set's finished frame ({"t":"set-report",...} or {"t":"set-abort",...}) for the match's room.
// Sent again each time the room comes back, until YouGame's final set-result. Any thread.
void SendSet(std::string frame);
// A Ranked start failed locally. Leave once and listen briefly for the room's verdict.
void LeaveFailedStart(std::string id);
// The next {"t":"set-result",...} for the set of the last go, as JSON, or empty. Any thread.
std::string TakeSetResult();
// The room may deliver the explanation on the next tick. Only a live socket can still send it.
bool WaitingForSetNote(u64 now_us);
void SetNoteForTests(RankedSetNote note);
// Consume the optional explanation once, when leaving the Ranked result.
RankedSetNote TakeSetNote();
// Local terminal refusal of this grant, separate from the server's signed-set reply.
bool SetRoomLost(std::string_view id);
// The ticket a search in `mode` asks YouGame for, as text, without a session key. `code`: as typed.
std::string TicketTextForTests(OnlineMode mode, const std::string& run_pool, bool hosted,
                               std::string code = {}, std::string_view hello = "{}",
                               bool paired = false);
// Empty: no match could be set up.
void SetJoinCode(std::string code);
// Whether a friend may watch the match in this copy's room now, and until when. Any thread.
FriendWatch Watching();
// Leaves the search or the room. Nothing about it is news after this. `why` is logged.
void Leave(std::string_view why);
// A match Find a match found ended before its first checkpoint: back into the same queue, with what
// the player sees left as it is, in the same mode. Nothing to do when the queue has already taken this search back.
void Requeue();
// A match in a friend's room (News::Failed's room) failed to start: join that room again.
void RetryRoom(std::string room);
// The other player left a match in the app's friend lobby, still open: after Leave(MATCH_OVER), this
// copy takes a seat in that room again (a fresh ticket) and waits there for the next friend, whom the
// room pairs it with, as for any join. The app needs to push nothing; its own join for the room, if
// one comes, is the same room and changes nothing. No Status news: the lobby's panel stays.
void WaitInRoom(std::string room);
// The match's session connected: from now on it is a match, and never didnt-start.
void Connected();
// The match's signed result, for YouGame's public results log.
void SendResult(std::span<const u8> receipt);
// For a match YouGame didn't find (a join code, or another matchmaker's): asks for this player's seat
// ahead, so it is there when the match opens. Does nothing without the app or the library.
void PrepareSeat();
// That seat, for one match: waits a few seconds at most from PrepareSeat for an answer on its way. Null:
// none came, and the match signs with this computer's guest key.
std::shared_ptr<const omc_identity> MatchSeat();
std::vector<News> Take();
// Tells the app a match is on (true, as it starts) or over (false, back at the select screens),
// for the page's "Match live", the lobby's row and the replay follower (cap "match"). Any thread;
// nothing without the app. Says each only once in a row.
void SayMatch(bool on);
// CPU thread, after the last send and before releasing the app's links.
// `farewell`: the app quits after this (Live's AppQuit, after Leave). A room's leave still held for
// its report goes now, and the flush also waits for the app's answers to every netSend and netClose
// left, on any connection: an app that sees the process end first drops the rooms (a bare 1006).
void FlushLeave(std::chrono::steady_clock::time_point deadline, bool farewell = false);
// Validated matchVoid and match-off lines, including newlines, in that order.
void SayVoid(std::string_view lines);
// Any thread, after an attempt's void or receipt went to SayVoid or SendResult. Marks
// `attempt` through the finder's queue, so the room close it holds follows that report.
// `counted`: a receipt went to SendResult; false for a void (two in a row stop this seat's
// offers in a hosted room).
void Reported(std::shared_ptr<std::atomic<bool>> attempt, bool counted = false);
// How long the finder holds a room for its attempt's report (normally 2 s).
void SetReportWaitForTests(std::chrono::steady_clock::duration wait);
// Answers the question whether a newer version is out (HTTP status, body) in place of the site, on
// its own thread. A simulated app without this never asks. Install before Start.
void SetNewerVersionForTests(std::function<int(const std::string& url, std::string* body)> get);
// The card fingerprint (64 hex) the finder uses in place of reading the card; empty: the card's.
void SetCardFingerprintForTests(std::string hex);
// Simulate a slow or failed card read. Install before Start.
void SetCardReadForTests(std::shared_future<std::string> read);
// Leave(MATCH_OVER): the game is done with a match that ended. A join for the same lobby that came
// in while it ended (its other player gone) is taken up then.
inline constexpr std::string_view MATCH_OVER = "the match is over";
// Close the socket without declaring a deliberate departure to the set service.
inline constexpr std::string_view SET_LINK_LOST = "set link lost";
// Leave (JoinPanel::AskLobby, WaitLobby): stops the game, and the app's page is the lobby again.
void QuitToApp();
// Once each time: the library said the match's link closed because the other copy went (peer_left),
// after the match was handed over and connected (or a room YouGame didn't queue). Any thread.
bool TakePeerLeft();
// Once each time: the room ended the given match's room for good (4001, 4012, 4013); the words to
// end that match with, or empty. Any thread.
std::string TakeRoomClosed();
}  // namespace Omc::YouGame
