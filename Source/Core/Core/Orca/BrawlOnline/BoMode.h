// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// BO mode (ORCA_BRAWL_ONLINE builds only): Orca as the Brawl Online core's engine, under its
// plugin and menus. The switch is ORCA_BO_MODE=1, off by default; off, none of the calls below
// changes anything Orca does.
//
// On, Orca's emulator serves the core the way the core's own Dolphin tree does: Orca is the core's
// engine (OrcaEngine.h), each boot resets the game bridge (only with the core's hosts set away
// from brawlonline.net: otherwise it stays offline), each video field beats the core's game-alive,
// and one Replace hook at Brawl's FRAME_END (0x80017504) takes the place of the profile's frame
// boundary hook at the same address, which is then never installed. In an Orca rollback session
// that hook runs Orca's frame boundary; otherwise it services the plugin's mailbox (GameBridge).
// Either way it then runs the instruction it replaced.
//
// Every BO build's matchmaking is YouGame's (ORCA_BO_YOUGAME, YouGameNet): the core's matchmaking
// is Orca's. The build's ORCA_BO_SERVERS picks the rest (YouGameServices): yougame (the default)
// has Orca's rooms too, and goes online only with the core's server settings all empty; hers has
// the core's own rooms and accounts, and goes online only with them set away from brawlonline.net.
//
// This header carries none of the core's headers: Orca's own files include it.

#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <picojson.h>

#include "Common/CommonTypes.h"

namespace Core
{
class CPUThreadGuard;
}  // namespace Core
namespace File
{
class IOFile;
}  // namespace File
namespace Orca
{
class CardOverlay;
}  // namespace Orca

namespace Orca::BoMode
{
// Brawl's main loop (gfApplication::mainLoop): the frame counter's store, the hook's address, and
// where the loop goes after it. The same values as the core's BrawlOnline::FRAME_END.
constexpr u32 FRAME_END = 0x80017504;
constexpr u32 FRAME_END_WORD = 0x90170100;  // stw r0,0x100(r23)
constexpr u32 FRAME_END_NEXT = 0x80017508;

// The HLE hook's name (HLE.cpp's table).
constexpr const char* FRAME_END_HOOK = "BrawlOnlineFrameEnd";

// ORCA_BO_MODE, read once: 1 on, 0 off. Unset (or anything else): off, except in BO mode's own
// engine (OwnEngine), which is on. Any thread.
bool Enabled();
// The rule: ORCA_BO_MODE's value, and whether this build is BO mode's own engine.
bool EnabledFor(std::string_view value, bool own_engine);
// This build is an engine for BO mode alone (CMake ORCA_BO_OWN_ENGINE): the YouGame app installs it
// as a test build's own engine and starts it as it starts any Orca (a session, a launcher profile),
// which says nothing of BO mode.
bool OwnEngine();

// Choose the NAND before crash recovery or any config load. Failure stops this launch.
bool OwnListingFolder(const std::string& user);
bool PreparePrivateWiiRoot();
enum class BackupError
{
  Other,
  NoSpace,
  Folder,
};

// Before the first game boot. The optional budget lets tests exercise the free space boundary.
bool KeepFirstCopy(BackupError* error = nullptr, std::optional<u64> budget = std::nullopt);
// Publish a verified staging directory without replacing an existing backup.
bool PublishFirstCopy(const std::filesystem::path& stage, const std::filesystem::path& final);

// In the own engine, what a BO game package's command line names and the app's start doesn't: the
// SD card beside the loader (sd.raw, read-only), dual core, the presentation settings and no Wii
// Remotes. `boot_path` is the first file to boot. On the command line's layer, and only what the
// command line left alone, so a setting named there wins. Call after the command line is read.
void ApplyEngineSettings(const std::string& boot_path);
// In the own engine, the sectors that put Brawl Online's plugin on a Project+ 3.2.1b card
// (Sys/Orca/BrawlOnline/card-overlay.bin) when the open card at `path` is that one; null otherwise,
// said in the log. A card is checked once: a save state load opens it again. CPU thread.
const Orca::CardOverlay* CardOverlayFor(const std::string& path, File::IOFile& card);
// Tests: force the switch (nullopt: back to the environment, read again).
void SetEnabledForTests(std::optional<bool> enabled);

// DolphinNoGUI's start, once its command line is read. BO mode plays under the core's plugin and
// menus, never as an Orca session: Orca's session switch, its launcher profile and a mod pack's
// folder (ORCA_SESSION, ORCA_PROFILE, ORCA_MOD_DIR) are cleared for this process, and with them
// Orca's profile settings and game patches. Its host UI runs separately (ShellActive).
// One notice names what was cleared. Nothing with BO mode off.
void TurnOffOrcaSession();
// BootManager: false in BO mode, where no Orca pack is looked for next to the boot file
// (Orca::Mod::ResolveBundle), so a folder with a mod.json neither refuses the boot nor plays as a
// pack.
bool ResolvesOrcaBundle();
// DolphinNoGUI's start, once the settings are loaded (the command line's -C included): the core's
// session backend, as [Online] SessionBackend names it (Online::Session::SelectConfigured). Orca
// registers none, so a match the core makes is kept: its link stays open and both games stay in
// the core's menus. Nothing with BO mode off.
void SelectSessionBackend();

// HW::Init, BO mode only: a new boot for the game bridge (GameBridge::Reset), which also starts
// the core's online connection. Only when OnlineHostsAllowed: otherwise this boot stays offline
// (one error in the log), and FRAME_END never runs the game bridge either, whose searches would
// connect too.
void OnHardwareInit();

// True in BO's network session or playback. Safe to query from the host thread.
bool BlocksPause();
// A match against another player runs, from its start barrier to its end. Not the room or its
// character select. Any thread.
bool InMatch();

// PPLUS321 uses the Brawl disc's NAND save, even when the executable is a launcher.
// Arm only on an empty, persistent title directory. No save bytes come from the host.
constexpr u64 SAVE_TITLE = 0x0001000052534245;
void ArmFirstSave();
// CPU thread only. While the first boot owns input, true means A on P1, false means neutral.
// nullopt hands all ports back to the player.
std::optional<bool> FirstSaveInput();
// This boot still has a first save to make, or is making it. Any thread.
bool FirstSaveAhead();

// Whether this boot went online (OnHardwareInit). Any thread.
bool Online();

#ifdef ORCA_BO_LIVE
// Whether a host name or URL (e.g. its matchmaking host or website) is the core's own
// service, brawlonline.net or any name under it.
bool IsBrawlOnlineHost(std::string_view host_or_url);
#endif
// Without ORCA_BO_LIVE the BO hosts must be this machine or the local network instead
// (Core/Orca/BoAllowlist.h): such a build names no host of hers.
// Whether the core may go online. With YouGame's services (YouGameServices), YouGameHostsAllowed.
// Otherwise the matchmaking host, its IPv6 listener and the accounts URL in effect are all set and
// none is brawlonline.net's. Her defaults are, so an explicit setting elsewhere (a local or test
// server) is needed.
bool OnlineHostsAllowed();
// Whether this is an agent or test seat (Orca::AgentSeat) that would reach brawlonline.net: the
// opt-in file is there, or a matchmaking or accounts host is brawlonline.net's. Such a boot
// refuses to start (OnHardwareInit), so no agent ever meets a live player.
bool AgentSeatWouldReachHers();

// Her servers, per machine: an ORCA_BO_SERVERS=hers build goes to brawlonline.net only on a
// machine whose player made this file (HER_SERVERS_OPT_IN_FILE in the home folder: %USERPROFILE%
// on Windows, $HOME elsewhere). Off by default: with no file, a hers build stays offline exactly as
// before. No agent or test seat makes it. A yougame build never reads it. A hers-full build needs
// no file: it is for every player, and still never for an agent or test seat.
inline constexpr std::string_view HER_SERVERS_OPT_IN_FILE = "yougame-bo-her-servers.txt";
// The opt-in file's path, empty when the home folder is unknown. BO mode's own engine (OwnEngine)
// keeps it in the user folder the app gave it: that build is in the app's sandbox.
std::string HerServersOptInPath();
#ifdef ORCA_BO_SERVERS_HERS_FULL
inline constexpr bool HERS_FULL = true;
#else
inline constexpr bool HERS_FULL = false;
#endif
// The rule behind HerServersOptIn, for any flavour: an agent or test seat only when every host is a
// stand-in (never in a live build); a player in hers-full always, in hers with the opt-in file.
constexpr bool MayUseHerServers(bool hers_full, bool opt_in_file, bool agent_seat,
                                bool stand_in_only)
{
  return (!agent_seat || stand_in_only) && (hers_full || opt_in_file);
}
// Whether this is a hers build whose player may use her servers (MayUseHerServers). Any thread.
bool HerServersOptIn();

// The YouGame network: an ORCA_BO_YOUGAME build (every BO build), whose matchmaking is Orca's
// (YgMatchmaking.cpp: YouGame's queue, the match's YouGame room) and never reaches the core's
// matchmaking server. Any thread.
bool YouGameNet();
// Tests: force it (nullopt: back to what the build says).
void SetYouGameNetForTests(std::optional<bool> on);
// Accounts, rooms, spectating and friends on YouGame too: the YouGame network in an
// ORCA_BO_SERVERS=yougame build (the default), with Orca's rooms (YgRooms.cpp), the yougame-net
// gate below and the YouGame identity as user.json. False in an ORCA_BO_SERVERS=hers build, whose
// core reaches its own backend for them (its Rooms.cpp and User, at [Online] MatchmakingHost and
// AccountsUrl) under OnlineHostsAllowed's rule for the core's servers, while its matchmaking stays
// YouGame's (YouGameNet). Any thread.
bool YouGameServices();
// The yougame-net gate: the matchmaking host, its IPv6 listener and the accounts URL in effect
// ([Online] MatchmakingHost, MatchmakingHost6, AccountsUrl, UseDevServer applied) are all empty.
// Any other value, hers or anyone's, keeps the boot offline: nothing in this build talks to them,
// and an accounts URL would have the core's User look the player up there.
bool YouGameHostsAllowed();

// The player's YouGame identity as the core's user.json (<User>/Online/user.json, Online::User):
// written from the YouGame bridge's hello, with YouGame's services only (YouGameServices).
struct YouGameUser
{
  std::string uid;           // "yg:" + the hello's player.id
  std::string display_name;  // YouGameDisplayName(player.name)
  std::string connect_code;  // YouGameConnectCode(player.name, player.id)
  std::string account;       // the hello's account: this game's pseudonym of the YouGame account
};
// The longest display name, in UTF-16 units (the game's name field holds 16 with its terminator).
inline constexpr size_t YOUGAME_NAME_UNITS = 15;
// The longest player id taken from the hello.
inline constexpr size_t YOUGAME_ID_MAX = 128;
// The name as user.json's displayName: valid UTF-8 only, no control characters, no spaces at either
// end, at most YOUGAME_NAME_UNITS UTF-16 units (cut at a whole character). "Player" when nothing is
// left.
std::string YouGameDisplayName(std::string_view name);
// The connect code: the name's first four ASCII letters, upper case, padded with X; then '#' and
// FNV-1a-64(id) mod 1000, or, when that is 0 (which the core refuses), 1 + (hash / 1000) mod 999.
// Always 2-4 letters, '#', 1-3 digits without leading zeros: canonical under the core's
// NormalizeConnectCode, and at most 8 characters.
std::string YouGameConnectCode(std::string_view name, std::string_view id);
// The identity in a hello's result ({player: {id, name}, account, ...}). nullopt when signed out
// (no account), or with no usable player id (empty, longer than YOUGAME_ID_MAX, or not printable
// ASCII).
std::optional<YouGameUser> YouGameUserFromHello(const picojson::object& result);
// user.json's contents: uid, displayName, connectCode, and playKey and latestVersion empty.
std::string YouGameUserJson(const YouGameUser& user);
// Writes `user` to `path` atomically (a temporary file renamed over it), or deletes `path` for
// nullopt. True when the file is as asked.
bool WriteYouGameUser(const std::string& path, const std::optional<YouGameUser>& user);
// The platform thread negotiates before the first online reset. No stdin means legacy login.
void StartIdentity(bool commands);
void AccountCaps();
void AccountCommand(std::string& line);
void PollIdentity();
// The legacy path asks the bridge for
// hello and writes user.json from it, or deletes it when the hello is signed out, refused or
// unanswered. Nothing with BO mode off or off the YouGame network; without the bridge
// (Bridge::Ready), user.json is left as it is.
void YouGameIdentity();
// The same start in a hers build with the opt-in (HerServersOptIn): the player's Brawl Online
// user.json as the core's. With <User>/Online/user.json there already, nothing. Otherwise the one
// Orca keeps for this YouGame player (a sign-in on this PC before) is copied in; with none, Orca's
// Brawl Online sign-in screen opens (UX/BrawlOnlineSignIn.h) and its user.json is copied in once
// the player signs in, where the core's user.json watcher picks it up. The player types the email
// and password; nothing here reads the play key.
void HerServersIdentity();
// Tests: what YouGameIdentity calls in place of the bridge's hello: the whole reply ({ok, result}
// or {ok: false, error}), nullopt for none (nullptr: the bridge).
using HelloCall = std::optional<picojson::object> (*)();
void SetHelloCallForTests(HelloCall hello);

// Tests: what OnHardwareInit calls in place of GameBridge::Reset (nullptr: the real one).
using ResetCall = void (*)();
void SetResetCallForTests(ResetCall reset);

// DolphinNoGUI's exit, once the emulation has stopped and before the settings shut down: stops the
// core's online threads and waits for them (Online::Client::Shutdown), as the core's own frontends
// do on exit. Its rooms connection runs from the first boot's GameBridge::Reset; a thread still
// running when the process exits ends it with std::terminate. Nothing with BO mode off. Safe to
// call again, and with nothing started.
void Shutdown();
// Tests: what Shutdown calls in place of Online::Client::Shutdown (nullptr: the real one).
using ShutdownCall = void (*)();
void SetShutdownCallForTests(ShutdownCall shutdown);

// Core::Callback_NewField, BO mode only: the core's game-alive beat.
void OnNewField();

// HLE::PatchFixedFunctions in BO mode, in place of the profile's frame boundary hook: whether the
// FRAME_END hook goes in for this boot. Brawl, its launchers, or no game ID yet, as the core's own
// Dolphin tree hooks; never with an active profile whose frame boundary is elsewhere.
bool HookFrameEnd();

// BO mode: true for the invalid accesses Brawl makes once each time a Wi-Fi character select
// opens: matchmaking starts on Brawl's network object, which Brawl Online's faked login never
// makes, so each field of it is a small offset from null. They are dropped, or read as 0, as any
// other, and her players' game does the same; they are only not reported. Every other one is.
// The sixth is at match load: sora_melee's Wi-Fi player status (80964dd0) asks the network
// object's byte at +0x33f6 through the main.dol getter at 800cceb8, so it reads 0x33f6.
bool KnownAccess(u32 pc, u32 address, bool write);

// Where FrameEnd sends this frame, before the replaced instruction.
enum class FrameEndRoute
{
  OrcaSession,  // Rollback::OnFrameBoundary
  Bridge,       // GameBridge::OnFrameEnd, on an Online() boot only
  None,         // the instruction there is not Brawl's store: only that instruction runs
};
// True in an Orca rollback session (Orca::SessionActive) whose profile's frame boundary is
// FRAME_END.
bool OrcaSessionAtFrameEnd();
FrameEndRoute Route(bool orca_session, u32 word_at_frame_end);

// The FRAME_END Replace hook (CPU thread): the route's call, then the instruction it replaced
// (Brawl's store, or any other word through the interpreter), and on to the next one.
void FrameEnd(const Core::CPUThreadGuard& guard);

// Tests: what the two routes call (nullptr: the real call).
using FrameEndCall = void (*)(const Core::CPUThreadGuard& guard);
void SetFrameEndCallsForTests(FrameEndCall orca_session, FrameEndCall bridge);
}  // namespace Orca::BoMode
