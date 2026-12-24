// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>

// Machine-readable status lines for the YouGame desktop app, printed on stdout in a session:
//   orca state booting|lobby|playing|ended, plus drop-in states: joining <percent>, friend-joining,
//     friend-joined, friend-left <why>, host-left, left, left lobby, no-room, friend-holding,
//     friend-waiting ("left lobby": the host left its friends for a With Anyone queue pick)
//   orca state searching|matched   hosted OMC search and pairing (BRIDGE-CONTRACT.md)
//   orca plug port=<1..4> [playerId=<room player id>]   each live seat, on every machine
//     The joining player's playing and the host's batch-ending friend-joined also carry these fields.
//   room-away|room-back|room-leave <self|host|peer N> <kept|ended|retry> <reason>
//   orca embed ok | orca embed failed <parent-gone|setparent|no-parent|track-failed>
//     once after ready, self-embedding only; never --embed-adopted
//   orca error <code> <sentence for the player>
//   orca menu <event>       a pick in the game's own Online menu
//   orca result <json>      a matchmade room's verdict (with the app's "results")
//   orca queue ready <casual|ranked> <char> <costume> | unready | skip | timeout me|them
//   orca shaders <compiled> <total>   while the boot compiles shaders
//   orca active <interval_s> <active_s> <inputs> <mode> <pads>   how much the player played, every
//     60 s and when the game stops; embedded, never before "ready" (Orca/Activity.h)
//   orca perf <json>        this machine's speed, versioned ("v":1): "k":"info" once after "ready",
//     "k":"win" every 15 s of running time, "k":"auto" when the run switched its graphics to
//     Performance; embedded only, each line at most 300 bytes (Orca/Perf.h)
// Error codes: boot, low_memory, cancelled, disc_missing, disc_unreadable, disc_revision, profile,
// settings, room_mismatch, room_full, kicked, network, peer_left, desync, signed_out (the keyframe store
// refused a signed-out player's game; the host says "friend-left signed_out"), internal, gpu_lost
// (the graphics device was lost and the run stops: Orca/GpuLost.h). Only the first error is
// printed, since it explains the exit. Outside a session nothing is printed.
// Room failures must use a code in the page's ROOM_ERRORS on both supported web branches:
// room_mismatch, mismatch, room_full, kicked, network, peer_left, desync, host_gone, signed_out.
// Internal room reasons (e.g. taken and match-over) are mapped or reported as state events;
// never add a wire error code for a more specific room sentence.
namespace Orca::Status
{
void State(std::string_view state);
// Prints a state even when it repeats the current one ("left" answers every leave command).
void Event(std::string_view state);
// Additional plugs must not synthesize state changes (old apps count friend-joined as a batch).
void Plug(int seat, std::string_view player_id, std::string_view state = {});
// A late joiner's local replay. The CPU only publishes a number. The window thread prints it
// once a second, including through room notices and waits for a seat.
void PublishJoinProgress(int percent);
void EndJoinProgress();
void PumpJoinProgress(std::chrono::steady_clock::time_point now);
void Error(std::string_view code, std::string_view sentence);
// "orca menu <event>": "online casual", "online ranked" (with "local" appended when the app lacks
// "host", or "kept" when a host keeps its friends because the app can't search that queue:
// PICK_CAPS), "online friends", or "cancel". An event, not a state: each pick prints once (a kept
// pick prints again, armed, once the friends are gone).
void Menu(std::string_view event);
// "orca result <json>" (with the "results" capability): a matchmade room's verdict on a game or a
// ranked set. The whole line must fit in 300 bytes, the app's limit.
void Result(std::string_view json);
// Prints an embed-protocol line as is (e.g. "unsupported host").
void Line(std::string_view line);
// A recoverable guest access, also on profiled offline boots. Never sets error state.
void WarnMmuInvalid(unsigned int pc, unsigned int address, bool write);
// An error the session survives. With the app's "caps join", it is printed and Orca plays on solo
// with exit code 0, even after join is withdrawn from our offer; otherwise it is Error().
void Report(std::string_view code, std::string_view sentence);

// Capabilities: this build's list is printed once as "orca caps <list>" before "ready", and the app
// sends its own as "caps <list>" on stdin. A later "caps" line replaces the whole answer, and each
// feature is read where it acts, so the app may answer again mid-run. A feature is on only when
// both list it. See ORCA.md, "Embedding".
//   omc-pool OMC owns the unranked search and room. The app displays its transitions.
//   pause    Orca pauses a session while the player's game is alone in it
//   delay    app may send "delay auto|1..6"
//   perf     app may send "perf off|fps|detailed" (the frame meter)
//   direct   app may send "direct on|off"
//   host     app may send "host <code>" and "queue-cancel"
//   chat     app may send "chat <name> <text>", shown as a toast (never logged)
//   yougame  app may send "orb ..." and "notice ..." for the YouGame button over the game; a press
//            on it prints "orca orb" (Windows)
//   music    app may send "music on|off", the player's Music switch (Orca/Music.h)
//   results  "orca result" lines, only for a profile with a verified result reader
//   gfx      app may send "gfx <key> <value>": a live change to one of the player's drawing-only
//            graphics settings (Orca/Perf.h ParseGfx), applied at the next frame boundary
//   talk     Orca prints "orca overlay down|up|cancel keys|pad" for the overlay key (hold-to-talk,
//            UX/OverlayKey.h) and the app may send "talk ..." lines (UX/YgOrb.h)
//   rumble   Orca prints "orca rumble <port> <0|1> <adapter|pad|none> <index>": the game's motor
//            for the local player's controller (Orca/UX/Rumble.h), which the page plays
//   record   Orca streams its match to the room (watchers, the saved replay in the players'
//            accounts) in ranked rooms, and in any room after the app's "record on"; "record off"
//            stops it everywhere, "record auto" goes back to the default (Session/Online.h
//            RecordWanted, Rollback/ReplayStream.h)
//   replay   product replay only: app may send "replay pause|resume|seek <frame>|names ..."
//   hostui   app may handle "orca host ..." and "orca feedback ..." and wants YG Dolphin's
//            native host menu; without it YG Dolphin behaves as 0.3.49 did
inline constexpr const char* CAPS =
    "join leave stats pause delay perf direct host chat yougame gfx";
// "music": offered where Orca can tell the game's music apart (Orca/Music.h Supported).
inline constexpr const char* MUSIC_CAP = "music";
inline constexpr const char* RESULTS_CAP = "results";
// "locks": a queue room's game enforces the online rules (UX/OnlineRules.h). Offered only for a
// profile with a ruleset; informational, so Orca doesn't wait for the app's answer.
inline constexpr const char* LOCKS_CAP = "locks";
// "queue2": the queue's own character select (UX/Queue.h), with `orca queue ...` lines, the app's
// `queue rating <n|->` and a ready timer. Offered with "locks"; when the app accepts it, Casual and
// Ranked wait for `orca queue ready` before searching.
inline constexpr const char* QUEUE2_CAP = "queue2";
// "pick-casual", "pick-ranked": the app can search that queue right now, and says so again on a
// later "caps" line when that changes. A host with friends in its game leaves them for a With
// Anyone pick only with that pick's cap; without it the pick prints in place, unarmed ("orca menu
// online <queue> kept"), and arms once the friends are gone (Rollback/OnlineMatch.h
// DecideLobbyPick, DecideKeptPick). Offered with "locks". A ruleset profile then offers 21 caps
// (with "talk", "rumble", "record" and "hostui"); the app reads up to 24 (desktop 0.12.39 and
// later), and Orca needs a newer app than that anyway.
// In a hosted pool ("omc-pool", which never offers "locks") the same words say something else:
// Orca's own menu can search that queue there, and the page may send `embed queue casual|ranked`
// to start it as Online -> With Anyone would (UX/PagePick.h). Each only for a queue the pool has
// (no ranked one yet), after "menuclick" (only "broadcast-opts" comes later). Informational: the
// verb needs no answer.
inline constexpr const char* PICK_CAPS = "pick-casual pick-ranked";
// "talk": hold-to-talk. Orca prints "orca overlay down|up|cancel keys|pad" for the overlay key's
// press and release instead of the "orca orb" toggle (UX/OverlayKey.h), and the app may send
// "talk ..." lines, one row in the YouGame button's pill (UX/YgOrb.h). Before "rumble", optional
// "replay", "record" and "hostui", so an app that reads fewer words drops these first.
inline constexpr const char* TALK_CAP = "talk";
// "rumble": every profile, after "talk", before optional "replay", "record" and "hostui".
inline constexpr const char* RUMBLE_CAP = "rumble";
// Product replay playback only. After rumble and before record and hostui. At most
// 24 offered words including rdoubles with every profile cap: inside the app's 24-word limit.
inline constexpr const char* REPLAY_CAP = "replay";
// "record": every profile, after optional replay and before hostui; an app without it never records.
inline constexpr const char* RECORD_CAP = "record";
// "hostui": every profile, after record and before coseats.
// Only an app that agrees it gets native orb and feedback controls (UX/YgOrb.h).
inline constexpr const char* HOSTUI_CAP = "hostui";
// Own-window rebindable menu/chat chords, including controller-input suppression. The frontend
// enables this only after installing all its key/focus handlers; headless and Qt do not offer it.
inline constexpr const char* SHORTCUTS_CAP = "shortcuts";
void SetShortcutsAvailable(bool available);
// "escfree": informational, offered in every session. Orca's game never takes plain Escape (an
// embedded window only relays it as "key escape"), so the page may use it to leave full screen.
// Spelled without a hyphen: the page's native caps grammar is [a-z]{1,16}, and a hyphenated word
// drops its whole line. Appended last, after optional "shortcuts", so every older word keeps its
// place and an app that reads fewer words (24 before desktop's ORCA_CAPS_MAX of 32) drops it
// first, keeping Escape as game input.
inline constexpr const char* ESCFREE_CAP = "escfree";
// "menuclick": the page may send `embed menu on|off` around its menu over the game, and a mouse
// press on the picture then only closes that menu (InputCommon/MenuClick.h). Offered by a frontend
// that handles the verb (the embedded Windows, macOS and X11 windows, from the app's launcher), after
// "escfree" and "broadcast"; only a hosted pool's pick caps (PICK_CAPS) and "broadcast-opts" come
// after it.
inline constexpr const char* MENUCLICK_CAP = "menuclick";
void SetMenuClickAvailable(bool available);
// Every stdin reader handles priority, including runs with no other protocol capabilities.
void SetProcessPriorityAvailable(bool available);
// "localports": the app's pads, friends' relayed pads included, are GameCube ports 1-4 by their
// yg-pads slot, never netplay seats (UX/LocalPorts.h; "Play on my copy"). Offered only in an
// offline embedded run with no session (UX/LocalPorts.h Offered), which then speaks this protocol
// too (caps, `orca seats`, the broadcast answers); a session never offers it. Last.
inline constexpr const char* LOCALPORTS_CAP = "localports";
// "broadcast-opts": the live feed takes `broadcast on <w>x<h> <fps>` (1280x720, 960x540, 640x480
// or 640x360 at 30 or 60 fps) besides bare `broadcast on`. Each video slot carries its frame's size
// (Common/BroadcastRing.h). `orca broadcast on aspect=1.333` appends the game's display width/height
// to three decimal places. The off reply is unchanged. This cap comes last wherever a live
// "broadcast" is offered (after the pick caps and "localports"). Hyphenated, as the
// pick caps are: the app's `orca caps` grammar is [a-z][a-z0-9-]{0,23}.
inline constexpr const char* BROADCAST_OPTS_CAP = "broadcast-opts";
// This build's caps for the running profile: CAPS, plus "music", "results", "locks", "queue2" and
// the pick caps where supported, then "talk", "rumble", "replay" in product playback,
// "broadcast" in product playback on builds with the sink, then "record" and "hostui" in every
// mode, followed by "coseats" unless ORCA_COSEATS=0, then "qdoubles" and "rdoubles". A frontend
// with the own-window shortcut handlers appends "shortcuts", preserving older readers' cap
// order, and every session ends with "escfree". A live session on a build with the sink then
// appends "broadcast" (stdin "broadcast on|off", BroadcastSink.h StartLive), the only word after
// escfree. A frontend that handles `embed menu on|off` then appends "menuclick", and a hosted
// pool then "pick-casual" (and "pick-ranked") for a queue it has (PICK_CAPS). A live session on a
// build with the sink ends with "broadcast-opts" (BROADCAST_OPTS_CAP).
// rdoubles is the ranked doubles result contract.
// qdoubles means this
// engine plays casual queue doubles rooms; it does not offer a Doubles menu pick. It remains
// available with co-seats off for one seat per computer. Co-seats need the app's explicit agreement
// and a private or casual doubles room; the ticket's lobby never depends on this switch.
// In mod mode (Core/Orca/Mod.h) a builtin's caps only once its guard words have held, and
// never after they failed.
// An offline embedded run with no session that offers "localports" (UX/LocalPorts.h Offered)
// offers only what works there: "broadcast" (on builds with the sink), "shortcuts" and
// "menuclick" from a frontend with them, then "localports" and "broadcast-opts".
std::string OfferedCaps();
void PrintCaps();
// Whether `orca caps` (and "ready" after it) may go out: always outside mod mode; in mod mode once
// the builtin's guards are decided (Mod::GuardsDecided: held, or failed by firstKeyframeFrame), or
// CAPS_SETTLE_LIMIT after it was first asked (a launcher that never brings the game up), so the
// first line never offers a builtin cap whose guards haven't held.
inline constexpr std::chrono::seconds CAPS_SETTLE_LIMIT{20};
bool CapsSettled();
// After the first `orca caps`: prints the line again when the offer changed (a builtin's guards
// held after CAPS_SETTLE_LIMIT, or failed after holding); a withdrawn cap is off at once. The app
// takes a later `orca caps` as the new offer (desktop orca.ts: offered and agreed are recomputed,
// and the page answers it again), so no app change is needed.
void UpdateCaps();
// No online origin for this boot: withdraw join, host and direct, immediately.
void WithdrawOnline();
// Called when the active profile changes for a new boot.
void ResetOnline();
void SetAppCaps(std::string_view list);
bool Cap(std::string_view name);
// "orca stats <json>" (with the "stats" capability).
void Stats(std::string_view json);
// "orca shaders <compiled> <total>", about once a second while the boot compiles shaders before the
// first frame, so the app can tell a slow boot from a hung one; once more when it ends. Only before
// "ready", and only if the wait lasts a second or more.
void Shaders(std::size_t compiled, std::size_t total);
// 0 after a normal leave; 1 once an error was reported.
int ExitCode();
// The game reached its first frame. Called every frame boundary; cheap after the first.
void GameStarted();
// Called once, on the CPU thread, at the first GameStarted. Set it before the boot.
void SetFirstFrameListener(void (*listener)());
// Where lines go (default stdout). In embed mode stdout is redirected to stderr, so stray log lines
// can't corrupt the protocol stream.
void SetOutput(std::FILE* out);
// The hosted SDK and the emulator share one pipe. Queue complete lines on a single writer
// so a stalled desktop never holds the status lock or the CPU thread.
void StartAsyncOutput();
void WriteProtocol(std::FILE* out, std::string line);
bool DrainOutput(std::chrono::steady_clock::time_point deadline);
bool FinishOutput();
// Also notified of the printed error (embed mode repeats it in the app's "error" form).
void SetErrorListener(void (*listener)(std::string_view code, std::string_view sentence));
// The app asked Orca to stop ("quit", or its stdin closed). A game stopped before its first frame
// was not a boot that failed: Finish() then reports no boot error.
void Stopping();
bool IsStopping();
// Unit tests only: a test that made Orca stop itself clears it for the tests after it.
void ClearStoppingForTests();
// At exit: reports a boot error if the game never reached a frame, no reason was given and the app
// didn't stop it, then "ended". Returns ExitCode().
int Finish();
}  // namespace Orca::Status
