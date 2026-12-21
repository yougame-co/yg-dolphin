// Find on YouGame for any Dolphin fork on the OMC kit: the YouGame online library's match API
// (yougame_online next to the program) searches, its status goes on screen, and the match's ticket
// and link go to OmcKit::Matched. No Qt; kits/dolphin-qt/OmcKitQt adds a menu over it.
// Except Receipt, AppPad and Searching, call from the UI thread (or whichever one calls Poll).
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

struct GCPadStatus;

namespace OmcKitFind
{
// The library's matchmaking queue. TODO(YG_MATCH_MODE_*): take it from yougame_online.h once the
// library names its modes; until then this is the one place the kit spells it.
constexpr char QUEUE[] = "queue";

// Every line for the player goes on screen (OSD); each also reaches this hook, `important` for a
// failure or a step the player has to take (sign in, start the game), so a frontend can show it when
// no game is on screen. One hook; nullptr removes it.
using Notice = void (*)(void* user, const char* text, bool important);
void SetNotice(Notice notice, void* user);

// Embed commands from the kit's existing yougame.h reader, on Poll's thread. The line is borrowed.
using EmbedLine = void (*)(const char* line, size_t length);
void SetEmbedLine(EmbedLine handler);

// Once at startup, before Poll, AppPad or yg_init. The native package ID and SHA
// are distinct from the game's display label and gameplay fingerprint. Use the same
// absolute data root and engine release as Options. Empty fields cannot match a
// supplied value. On Poll's thread, boot_offline starts the already selected Watch.
// A fork owning yg_init assigns the return value to config.on_replay_request.
struct WatchBuild
{
  std::filesystem::path data_dir;
  std::string id, sha256, netplay_key, engine_release;
};
using ReplayRequest = void (*)(void*, const char* json);
ReplayRequest EnableWatch(WatchBuild build, std::function<void()> boot_offline);

// Poll advances Ended to Idle. A new Find is accepted in either state. The
// reason remains available until the next search, code entry or cancellation.
enum class SearchState { Idle, Searching, Matched, Linking, Playing, Ended };
enum Result { OMC_NONE, OMC_SEARCH_FAILED, OMC_UPDATE_REQUIRED, OMC_PEER_LEFT, OMC_CANCELLED,
              OMC_MATCH_ENDED };
struct Outcome
{
  Result result = OMC_NONE;
  std::string text, current_version, minimum_version;
  // A lost pairing can be reported while still Searching. Read before the next attempt
  // or ClearResult. For OMC_MATCH_ENDED this is the wire leave reason, or "ended".
  std::string reason{};
};
SearchState State();
const Outcome& LastResult();
void ClearResult();

bool Available();    // the online library is next to the program and has the match API
bool GameRunning();  // a booted game (running or paused)
bool Searching();    // searching, or holding a found match until the game can take it
// mode: QUEUE, or the library's "friend", "room" or "invite"; target: its JSON ("{}" for the queue).
// Signed out, the library opens YouGame's sign-in in the browser and resumes the search itself.
// A search waits up to 60 s for the driver. A driver without a fingerprint searches untagged.
// An unsupported mode, missing library or active match returns false with an important notice.
bool Find(const char* mode = QUEUE, const char* target_json = "{}");
// Play by code: the code a player typed. The long code OmcKit::HostCode makes joins directly
// (OmcKit::JoinCode); a YouGame private room code (6 to 12 letters and digits, as the site shows it)
// joins that room through the library (Find "room"). False: an important notice with the reason, also
// written to `why` when given. A fork with its own menu calls this rather than JoinCode.
bool Join(const std::string& code, std::string* why = nullptr);
// A friend's room the YouGame app hands the game: hello's "room", or a {"type":"join","room":...} push
// (sdk.md "Join a new room in place"). The kit's own app client (OMC_KIT_YG_CLIENT) advertises the
// "join" cap and calls this itself; a fork that runs its own client puts "join" in its caps and calls
// it from its hello and push handlers. A search in progress gives way; a match on refuses. Then as Join.
bool JoinRoom(const std::string& room);
void Poll();    // from a timer or each frame: status, and the match to the kit
void Cancel();  // a search, or a held match
// For OmcKit::Options::receipt: each match's signed receipt to the library, which uploads it.
void Receipt(void* ctx, const uint8_t* bytes, size_t len);
// For OmcKit::Options::app_pad: the YouGame app's controller on `seat` (0-3, the SI port), mapped to a
// GameCube pad as Orca maps it. Only when the app started the game (its stdin/stdout): the kit asks
// for "pads controls", so the player's own remap is already applied. False: no pad on that seat (or
// no app), and the fork's pad stays. Any thread.
bool AppPad(int seat, GCPadStatus* out);
}  // namespace OmcKitFind
