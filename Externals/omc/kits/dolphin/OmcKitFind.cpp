// Find on YouGame for the OMC Dolphin kit (OmcKitFind.h).
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitFind.h"
#include "OmcKitPoolInternal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "Core/Core.h"
#include "InputCommon/GCPadStatus.h"
#include "OmcKit.h"
#include "OmcKitEvents.h"
#include "omc/hash.h"
#include "../../src/evidence.h"
#include "VideoCommon/OnScreenDisplay.h"
#if OMC_KIT_DOLPHIN_GUARD
#include "Core/System.h"
#endif

// The game's own yougame.h client, which asks the app for its pads (AppPad, below). 0 (OmcKit.cmake's
// OMC_KIT_YG_CLIENT OFF): the fork compiles yougame.h's implementation and calls yg_init itself, with
// "pads controls" first in its yg_config.caps; AppPad then reads that client's pads.
#ifndef OMC_KIT_YG_CLIENT
#define OMC_KIT_YG_CLIENT 1
#endif

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#if OMC_KIT_YG_CLIENT
#define YOUGAME_IMPLEMENTATION  // in this translation unit only
#endif
#include <yougame_online.h>  // OmcKit.cmake's forwarding header (it includes yougame.h)
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace OmcKitFind
{
namespace
{
#ifdef OMC_KIT_TEST_CLOCK
using Clock = OMC_KIT_TEST_CLOCK;
#else
using Clock = std::chrono::steady_clock;
#endif
constexpr auto QUEUE_WAIT = std::chrono::seconds(60);
constexpr unsigned MAX_RETRIES = 7;  // 1, 2, 4, 8, 16, 32, 60 s
constexpr auto HOLD = std::chrono::seconds(60);  // a found match waits this long for the game
// A join by room code that nobody answers: the library keeps a friend's room open for as long as it is
// asked to (right for a host), so the joiner's side gives up here, with the reason.
constexpr auto ROOM_WAIT = std::chrono::seconds(60);
// The modes the library's find() takes (yougame_online.h).
const char* const MODES[] = {QUEUE, "friend", "room", "invite"};

const yg_match_api* Match()
{
  if (OmcKit::Watching())
    return nullptr;
  static const yg_match_api* const api = [] {
    const yg_match_api* found = yg_online_match();
    return found && found->next ? found : nullptr;  // version 2 (next) or nothing
  }();
  return api;
}
Notice s_notice = nullptr;
void* s_user = nullptr;
// One request owns the queue attempt, any retry and the held ticket. Keep
// the original options so each attempt takes a fresh driver admission snapshot.
struct Search
{
  Outcome outcome;
  std::string mode, target, phase;
  unsigned retries = 0;
  std::string journal;  // at most MAX_RETRIES lines before handoff
  bool booting = false;
  std::optional<Clock::time_point> retry_at;
  Clock::time_point since;
};
Search s_search;
OmcKitPool::detail::Owner s_pool;
using PoolEvent = OmcKitPool::detail::Owner::Event;
// The SI thread can check Searching() without reading the rest of the UI state.
std::atomic<SearchState> s_state{SearchState::Idle};
bool s_said_getting_ready = false;
bool s_joining_room = false;  // the search is Join's room code (ROOM_WAIT)
Clock::time_point s_join_at;
// The library says an invited friend in that room is still getting the build ("preparing":true in its status,
// the app's roomPreparing push): the room waits for them, and ROOM_WAIT restarts once they are done. The library
// bounds it (each word 60 s, 15 minutes at most).
bool s_room_preparing = false;
// Never send an untagged search on a slow boot. Only the app's site has a 5 s fallback.
constexpr auto FP_WAIT = std::chrono::seconds(5);
OmcKit::Admission s_queued;
yg_match_event s_event;
omc_link s_link;

// Calls whose argument lists differ between Dolphin versions (as in OmcKit.cpp).
template <typename... A>
Core::State StateOf(A&... a)
{
  return Core::GetState(a...);
}
template <typename S>
Core::State StateNow(S& s)
{
  if constexpr (requires { Core::GetState(s); })
    return Core::GetState(s);
  else
    return StateOf();
}

// The app can offer Watch before the first core boot. Use the running package's
// identity supplied at startup, never the previous driver's display name.
WatchBuild s_watch_build;
std::function<void()> s_boot_offline;
#if OMC_KIT_YG_CLIENT
void AppReplay(void*, const char* json);
void AppRoom(const char* json, const char* from);  // below Log
void AppHello(const char* json);                   // below Log
#endif

// One yougame.h client owns stdin/stdout. The library relays Find through it and reuses its
// hello. This client also handles the app's embedding commands, rooms and controllers with caps
// "pads controls" (the app reads only the first caps line of a run). Only when the app started the game:
// a copy started alone stays exactly as before (no hello, no local channel; pads come only over stdio),
// and Find keeps using yg_online_match beside this client. Started from the first
// AppPad or Poll, whichever thread comes first; yg_update runs in Poll only.
#if OMC_KIT_YG_CLIENT
EmbedLine s_embed_line = nullptr;
std::once_flag s_client_once;
std::atomic<bool> s_client{false};
#endif
void StartClient()
{
#if OMC_KIT_YG_CLIENT
  std::call_once(s_client_once, [] {
    const char* const stdio = std::getenv("YOUGAME_STDIO");
    if (!stdio || std::strcmp(stdio, "1"))
      return;
    yg_config config{};
    config.engine = "omc-dolphin";
    config.caps = OmcKit::ClientCaps();
    if (s_boot_offline)
      config.on_replay_request = AppReplay;  // yougame.h advertises replays in hello
    // A friend's room from the app: hello's "room" (Play with a friend, an invite, a friend's lobby)
    // or a "join" push while the game runs (the party moved, an invite accepted). Both run in yg_update,
    // so on Poll's thread.
    config.on_ready = config.on_player = [](void*) { AppHello(yg_hello_json()); };
    config.on_push = [](void*, const char* type, const char* json) {
      if (type && !std::strcmp(type, "join"))
        AppRoom(json, "push");
    };
    config.on_line = [](void*, const char* line, size_t length) {
      if (s_embed_line && length >= 6 && !std::memcmp(line, "embed ", 6))
        s_embed_line(line, length);
    };
    config.host = yg_online_host();  // yougame_online.h's pattern; NULL without the library
    if (std::getenv("OMC_KIT_LOG"))
      std::fprintf(stderr, "[omc-kit] stdio relay available: %s\n",
                   config.host && config.host->relay && config.host->heard ? "yes" : "no");
    s_client = yg_init(&config) == 0;
  });
#endif
}

// Orca's mapping of a standard pad to a GameCube pad, copied as is (yougame-co/orca-netplay,
// Source/Core/Core/Orca/UX/Controllers.cpp: MapStandardPad, AxisByte, EightBitAxis, ClampByte;
// Copyright 2026 YouGame), so a player's pad plays the same in the kit as in Orca. Orca takes the app
// helper's pad as -1..1 axes (int16 / 32767, / 32768 below zero) with Y down and W3C buttons; yg_pad
// carries the same int16s with Y up and XInput bits, so the only change is reading those:
//   W3C south (XInput A) -> A      W3C west (XInput X)  -> B     W3C east (XInput B) -> X
//   W3C north (XInput Y) -> Y      LB or RB             -> Z     Start               -> Start
//   D-pad -> D-pad                 LT / RT -> analog L / R, digital L / R from half travel
//   left stick -> main stick       right stick -> C-stick, centred inside 0.2 of a full push
u8 ClampByte(int v)
{
  return static_cast<u8>(std::clamp(v, 0, 255));
}
// Box controllers (B0XX, HayBox) send exact GameCube stick bytes on a 257-step lattice of int16
// (Orca's comment has the details); on it, the byte the device sent, else nothing.
std::optional<int> EightBitAxis(float v)
{
  for (const double scale : {32767.0, 32768.0})
  {
    const double s = static_cast<double>(v) * scale;
    const double whole = std::round(s);
    if (std::abs(s - whole) > 0.004)
      continue;
    const int i = static_cast<int>(whole);
    const int m = ((i % 257) + 257) % 257;
    if (m == 128 || m == 129)
      return (i + 32768) / 257;  // i + 32768 >= 0: floor
  }
  return std::nullopt;
}
// -1..1 to a GameCube axis byte; `invert` for Y (the pad's down is the GC's -). Never 0.
u8 AxisByte(float v, bool invert)
{
  if (!std::isfinite(v))
    return GCPadStatus::MAIN_STICK_CENTER_X;
  const float c = std::clamp(v, -1.0f, 1.0f);
  if (const auto byte = EightBitAxis(c))
    return static_cast<u8>(std::clamp(invert ? 255 - *byte : *byte, 1, 255));
  const float s = invert ? -c : c;
  return ClampByte(GCPadStatus::MAIN_STICK_CENTER_X +
                   static_cast<int>(std::lround(s * GCPadStatus::MAIN_STICK_RADIUS)));
}
constexpr float C_STICK_DEAD_ZONE = 0.2f;  // Brawl needs the C-stick back at neutral for each attack
constexpr float TRIGGER_CLICK = 0.5f;      // digital L/R from half the trigger's travel

// The helper's axis value as Orca receives it: int16 / 32767 (/ 32768 below zero), Y down.
float Axis(int raw)
{
  return static_cast<float>(raw) / (raw < 0 ? 32768.0f : 32767.0f);
}

GCPadStatus MapAppPad(const yg_pad& pad)
{
  GCPadStatus status;
  const auto held = [&pad](unsigned bit) { return (pad.buttons & bit) != 0; };
  if (held(YG_PAD_A))
    status.button |= PAD_BUTTON_A;
  if (held(YG_PAD_X))
    status.button |= PAD_BUTTON_B;
  if (held(YG_PAD_B))
    status.button |= PAD_BUTTON_X;
  if (held(YG_PAD_Y))
    status.button |= PAD_BUTTON_Y;
  if (held(YG_PAD_LB) || held(YG_PAD_RB))
    status.button |= PAD_TRIGGER_Z;
  if (held(YG_PAD_START))
    status.button |= PAD_BUTTON_START;
  if (held(YG_PAD_UP))
    status.button |= PAD_BUTTON_UP;
  if (held(YG_PAD_DOWN))
    status.button |= PAD_BUTTON_DOWN;
  if (held(YG_PAD_LEFT))
    status.button |= PAD_BUTTON_LEFT;
  if (held(YG_PAD_RIGHT))
    status.button |= PAD_BUTTON_RIGHT;
  const float left = pad.lt / 255.0f, right = pad.rt / 255.0f;
  status.triggerLeft = ClampByte(static_cast<int>(std::lround(left * 255)));
  status.triggerRight = ClampByte(static_cast<int>(std::lround(right * 255)));
  if (left >= TRIGGER_CLICK)
    status.button |= PAD_TRIGGER_L;
  if (right >= TRIGGER_CLICK)
    status.button |= PAD_TRIGGER_R;
  // yg_pad's Y is up: negated back to the helper's down-positive value Orca maps.
  status.stickX = AxisByte(Axis(pad.lx), false);
  status.stickY = AxisByte(Axis(-int(pad.ly)), true);
  const float cx = Axis(pad.rx), cy = Axis(-int(pad.ry));
  if (cx * cx + cy * cy >= C_STICK_DEAD_ZONE * C_STICK_DEAD_ZONE)
  {
    status.substickX = AxisByte(cx, false);
    status.substickY = AxisByte(cy, true);
  }
  status.isConnected = true;
  return status;
}

// The running game's driver exists, so OmcKit::Matched can take the match.
bool DriverReady()
{
  return OmcKit::HasDriver();
}

// $OMC_KIT_LOG (as in OmcKit.cpp): one stderr line per step and per reason. Never a code, room or
// address: what kind of code, what the search did, and the reason the player saw.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
void Log(const char* format, ...)
{
  static const bool on = std::getenv("OMC_KIT_LOG") != nullptr;
  if (!on)
    return;
  std::fprintf(stderr, "[omc-kit] find: ");
  va_list args;
  va_start(args, format);
  std::vfprintf(stderr, format, args);
  va_end(args);
  std::fprintf(stderr, "\n");
  std::fflush(stderr);
}

// The value of a string field at the top of a JSON object; "" when it's missing, isn't a string, or
// holds an escape (a room code or an invite id never does).
std::string TopString(const char* json, const char* key)
{
  if (!json)
    return {};
  std::string value;  // the last one, as most readers take a repeated key
  int depth = 0;
  int want = 0;  // at the top: 0 a key next, 1 this key's value next, 2 another value next
  for (const char* c = json; *c; ++c)
  {
    if (*c == '"')
    {
      const char* const from = ++c;
      bool escaped = false;
      for (; *c && *c != '"'; ++c)
        if (*c == '\\')
          escaped = true, c += c[1] ? 1 : 0;
      if (!*c)
        return {};
      if (depth != 1)
        continue;
      if (want == 1)
      {
        value = escaped ? std::string() : std::string(from, c);
        want = 2;
        continue;
      }
      if (want == 0)
        want = (!escaped && std::string_view(from, c - from) == key) ? 1 : 2;
      continue;
    }
    if (*c == '{' || *c == '[')
    {
      if (depth == 1 && want == 1)
        value.clear(), want = 2;
      ++depth;
    }
    else if (*c == '}' || *c == ']')
      --depth;
    else if (depth == 1 && *c == ',')
      want = 0;
    else if (depth == 1 && want == 1 && *c != ':' && !std::isspace(static_cast<unsigned char>(*c)))
      value.clear(), want = 2;
  }
  return depth == 0 ? value : std::string();
}

#if OMC_KIT_YG_CLIENT
// The app's site from its hello ("siteUrl": https://staging.yougame.co in the staging app), for Find:
// AppFields. Set on Poll's thread, read on Find's.
std::mutex s_app_lock;
std::string s_app_site;
void AppHello(const char* json)
{
  if (std::string site = TopString(json, "siteUrl"); !site.empty())
  {
    std::lock_guard g(s_app_lock);
    s_app_site = std::move(site);
  }
  AppRoom(json, "hello");
}

// The room the app last handed over, with its invite id: YouGame may name the same room twice (hello
// and its re-ask, or on_ready and on_player), and a new invite into a room is a fresh acceptance.
std::string s_app_room;
// A room the app handed over before a game is on (the app pushes it as Dolphin opens, on its game list): kept,
// the newest one, and joined once the game runs (Poll). Searching from the game list would find the match and
// then let it go when the game takes longer than HOLD to load (ng-dualcore pr1, 12-09: 3 minutes).
std::string s_kept_room, s_kept_key;
void AppRoom(const char* json, const char* from)
{
  if (OmcKit::Watching())
    return;
  const std::string room = TopString(json, "room");
  if (room.empty())
    return;
  const std::string key = room + "\n" + TopString(json, "invite");
  if (key == s_app_room || key == s_kept_key)
    return;
  if (!GameRunning())
  {
    s_kept_room = room;
    s_kept_key = key;
    Log("app: a friend's room (%s), kept until the game is on", from);
    return;
  }
  s_kept_room.clear();
  s_kept_key.clear();
  Log("app: a friend's room (%s)", from);
  if (JoinRoom(room))  // a refused one (a match on) is taken again when the app names it again
    s_app_room = key;
}
// The kept room, once the game is on and its driver is up (as HandOver waits for): a found match is handed over
// at once rather than held through the game's load.
void JoinKeptRoom()
{
  if (s_kept_room.empty() || !GameRunning() || !DriverReady())
    return;
  const std::string room = std::move(s_kept_room), key = std::move(s_kept_key);
  s_kept_room.clear();
  s_kept_key.clear();
  Log("app: the game is on: joining the friend's room it handed over");
  if (JoinRoom(room))
    s_app_room = key;
}
#endif

void Say(const std::string& text, bool important)
{
  if (important)
    Log("said: %s", text.c_str());
  OSD::AddMessage(text, important ? OSD::Duration::VERY_LONG : OSD::Duration::NORMAL,
                  important ? OSD::Color::RED : OSD::Color::YELLOW);
  if (s_notice)
    s_notice(s_user, text.c_str(), important);
}

// One claimed read at a time, on Poll's thread. No borrowed SDK strings.
struct ReplayRead
{
  std::string id;
  size_t size;
};
std::optional<ReplayRead> s_read;

bool AtMenu()
{
  if (OmcKit::Watching() || Searching() || OmcKit::Attached() || OmcKit::InMatch())
    return false;
#if OMC_KIT_DOLPHIN_GUARD
  return StateNow(Core::System::GetInstance()) == Core::State::Uninitialized;
#else
  return Core::GetState() == Core::State::Uninitialized;
#endif
}

// A present value of the wrong type is not an omitted compatibility check.
bool Matches(const char* json, const char* field, std::string_view expected, bool optional = false)
{
  char value[256];
  const long n = yg_json_string(json, field, value, sizeof value);
  if (n < 0)
    return optional && yg_json_raw(json, field, nullptr, 0) < 0;
  return n > 0 && size_t(n) < sizeof value && std::string_view(value, n) == expected;
}

// Decode in place. The offer determines the exact encoded length and padding.
bool DecodeFile(const char* json, size_t size, std::string& bytes)
{
  constexpr std::string_view alphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  const size_t length = (size + 2) / 3 * 4;
  bytes.resize(length);
  if (yg_json_string(json, "base64", bytes.data(), length + 1) != long(length))
    return false;
  const size_t digits = (size * 8 + 5) / 6;
  unsigned bits = 0, count = 0;
  size_t out = 0;
  for (size_t i = 0; i < digits; ++i)
  {
    const size_t v = alphabet.find(bytes[i]);
    if (v == std::string_view::npos)
      return false;
    bits = (bits << 6) | unsigned(v);
    count += 6;
    if (count >= 8)
    {
      count -= 8;
      bytes[out++] = char(bits >> count);
    }
  }
  return out == size && !(bits & ((1u << count) - 1)) &&
         bytes.find_first_not_of('=', digits) == std::string::npos;
}

bool LoadWatch(const char* json, const ReplayRead& read)
{
  std::string bytes;
  if (!Matches(json, "kind", "file") || !Matches(json, "format", "omr") ||
      !Matches(json, "id", read.id, true) || !Matches(json, "encoding", "identity", true) ||
      !DecodeFile(json, read.size, bytes))
    return false;

  // Never use the opaque request ID as a path (it can contain '/'). Reserve
  // a private name under the data root, outside the app's recording folder.
  namespace fs = std::filesystem;
  char id[33];
  if (omc_random_id(id))
    return false;
  std::error_code ec;
  const auto dir = s_watch_build.data_dir / (std::string("watch-") + id);
  if (!fs::create_directories(dir, ec))
    return false;
  const auto file = dir / "watch.omr";
  std::ofstream stream(file, std::ios::binary);
  stream.write(bytes.data(), read.size);
  stream.close();
  // PlayReplay owns a checked snapshot on return, even before the boot.
  const bool loaded = stream && OmcKit::PlayReplay(file) == OmcKit::Launch::Watch;
  fs::remove(file, ec);
  if (ec)
    Log("couldn't remove the temporary replay");
  fs::remove(dir, ec);
  if (stream && !loaded && AtMenu())
    OmcKit::Detach();  // clear the failed selection before the frontend timer sees a second error
  return loaded;
}

void ReplayLoaded(void*, const yg_result* result)
{
  // The player may have started a game or search while the app read the file.
  const bool loaded = result && result->ok && AtMenu() && LoadWatch(result->result_json, *s_read);
  s_read.reset();
  if (loaded)
    s_boot_offline();
  else
    Say("Couldn't open this replay.", true);
}

void AppReplay(void*, const char* json)
{
  // Match the desktop app's 8 MiB file limit. Its local channel has an 8 MiB
  // limit on the *encoded* reply, including the enclosing JSON.
  const size_t limit = (yg_transport_kind() == YG_TRANSPORT_LOCAL ? 5 : 8) * 1024 * 1024;
  char id[256];
  const long n = yg_json_string(json, "id", id, sizeof id);
  double size;
  if (!s_boot_offline || s_read || !AtMenu() || n <= 0 || size_t(n) != std::strlen(id) ||
      !Matches(json, "format", "omr") || !Matches(json, "build.id", s_watch_build.id) ||
      !Matches(json, "build.sha256", s_watch_build.sha256, true) ||
      !Matches(json, "build.netplay_key", s_watch_build.netplay_key, true) ||
      !Matches(json, "engine_release", s_watch_build.engine_release, true) ||
      !yg_json_number(json, "size", &size) || !(size > 0 && size <= limit) || size != std::floor(size))
    return;
  if (yg_replay_claim(id) <= 0)
    return;
  s_read = ReplayRead{id, size_t(size)};
  if (yg_replay_read(id, ReplayLoaded, nullptr) <= 0)
    ReplayLoaded(nullptr, nullptr);
}

std::string Trimmed(const std::string& code)
{
  const char* const space = " \t\r\n";
  const size_t from = code.find_first_not_of(space);
  return from == std::string::npos ? std::string() :
                                     code.substr(from, code.find_last_not_of(space) - from + 1);
}
// Play by code's second kind of code. The YouGame site's private room codes are 6 to 12 of [a-z0-9]
// (its ROOM_CODE_RE; it makes 8): lowercased here, spaces and dashes dropped, as a player may read one
// off the screen. "" when it isn't one. The omc code (udp.h) is 63 characters, so the two never overlap.
std::string RoomCode(const std::string& code)
{
  std::string room;
  for (const char c : code)
  {
    if (c == ' ' || c == '-')
      continue;
    if (c >= 'A' && c <= 'Z')
      room += static_cast<char>(c - 'A' + 'a');
    else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
      room += c;
    else
      return std::string();
  }
  return room.size() >= 6 && room.size() <= 12 ? room : std::string();
}
// A private code from omc-client (matchmaker/README.md, "Private matches"): ID[@rendezvous], the ID 11
// digits of the join-code alphabet and a check digit (the first byte of SHA-256 of the 11, mod 32), shown
// XXXX-XXXX-XXXX. omc-client builds show one and their players meet at a rendezvous; a kit build's short
// code is the YouGame room code and it doesn't join rendezvous codes (crossplay-design 12-08), so telling it
// apart keeps it out of a room search that would wait 60 s for nobody. Only in the shape those builds
// show it (the dashes, or an "@rendezvous"), so a YouGame room code of 12 characters is never taken for
// one. The ID read as omcfmt.ParsePrivateCode reads it (case, O for 0, I and L for 1).
bool PrivateCode(const std::string& code)
{
  static const char DIGITS[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
  const size_t at = code.find('@');
  const std::string shown = code.substr(0, at);
  if (at == std::string::npos && !(shown.size() == 14 && shown[4] == '-' && shown[9] == '-'))
    return false;
  std::string id;
  for (char c : shown)
  {
    if (c == ' ' || c == '-')
      continue;
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    c = c == 'O' ? '0' : (c == 'I' || c == 'L') ? '1' : c;
    if (!std::strchr(DIGITS, c) || !c)
      return false;
    id += c;
  }
  if (id.size() != 12)
    return false;
  omc_sha256_ctx h;
  uint8_t sum[32];
  omc_sha256_init(&h);
  omc_sha256_update(&h, id.data(), 11);
  omc_sha256_final(&h, sum);
  return DIGITS[sum[0] & 31] == id[11];
}
const char* const NOT_A_CODE = "That code isn't one this game can join: check it and try again.";

// Failed searches have no seat worker. Keep the UI poll independent of disk
// latency too, and drain the outstanding searches on shutdown.
class SearchJournals
{
  std::mutex mutex;
  std::condition_variable wake;
  std::deque<std::pair<std::string, std::string>> queue;
  bool stop = false;
  unsigned dropped = 0;
  std::thread worker{[this] {
    for (;;)
    {
      std::unique_lock guard(mutex);
      wake.wait(guard, [this] { return stop || !queue.empty(); });
      if (queue.empty())
        return;
      auto [root, lines] = std::move(queue.front());
      queue.pop_front();
      guard.unlock();
      if (omc_save_search_log(root.c_str(), lines.c_str()))
        std::fprintf(stderr, "omc: could not save search journal\n");
    }
  }};

public:
  void Save(std::string root, std::string lines)
  {
    std::lock_guard guard(mutex);
    if (queue.size() == 16)
    {
      queue.pop_front();
      lines += "journal dropped=" + std::to_string(++dropped) + "\n";
    }
    queue.emplace_back(std::move(root), std::move(lines));
    wake.notify_one();
  }
  ~SearchJournals()
  {
    {
      std::lock_guard guard(mutex);
      stop = true;
      wake.notify_one();
    }
    worker.join();
  }
};

void EndJournal(const char* outcome)
{
  if (s_search.journal.empty() && std::strcmp(outcome, "update_required"))
    return;
  s_search.journal += std::string("search outcome=") + outcome + "\n";
  static SearchJournals journals;
  journals.Save(OmcKit::DataDir(), std::move(s_search.journal));
  s_search.journal.clear();
}

void Fail(const std::string& text, Result result = OMC_SEARCH_FAILED,
          const std::string& current = {}, const std::string& minimum = {})
{
  s_state = SearchState::Ended;
  s_search.outcome = {result, text, current, minimum,
                      result == OMC_UPDATE_REQUIRED ? "update_required" : "failed"};
  EndJournal(result == OMC_UPDATE_REQUIRED ? "update_required" : "failed");
  s_joining_room = false;
  Say(text, true);
}

void Retry(const std::string& reason)
{
  if (s_search.mode != QUEUE || s_search.retries >= MAX_RETRIES)
    return Fail(reason);
  const int seconds = std::min(60, 1 << s_search.retries++);
  static std::mt19937 rng(std::random_device{}());
  const int ms = std::uniform_int_distribution<int>(750 * seconds, 1250 * seconds)(rng);
  s_search.retry_at = Clock::now() + std::chrono::milliseconds(ms);
  s_search.journal += "search retry=" + std::to_string(s_search.retries) +
                      " delay_ms=" + std::to_string(ms) + "\n";
  Say(reason + " Retrying in " + std::to_string((ms + 500) / 1000) + " s.", false);
}

// Build labels may use major.minor. Compare a missing patch as zero.
using Version = std::array<unsigned, 3>;
std::optional<Version> ParseVersion(std::string_view text)
{
  if (text.empty() || text.size() > 32)
    return {};
  Version parts{};
  const char* p = text.data();
  const char* end = p + text.size();
  for (size_t i = 0; i < parts.size(); ++i)
  {
    const auto [next, ec] = std::from_chars(p, end, parts[i]);
    if (ec != std::errc{} || (next - p > 1 && *p == '0'))
      return {};
    if (next == end && i > 0)
      return parts;
    if (next == end || *next != '.')
      return {};
    p = next + 1;
  }
  return {};
}

std::string BuildVersion(std::string_view build)
{
  while (!build.empty())
  {
    const size_t space = build.find_first_of(" \t");
    auto word = build.substr(0, space);
    if (word.starts_with('v'))
      word.remove_prefix(1);
    if (ParseVersion(word))
      return std::string(word);
    if (space == build.npos)
      break;
    build.remove_prefix(space + 1);
  }
  return {};
}

// The v2 API has phase/text and a JSON status, with no need for a larger event.
// A partner can send the same fields in the failure text when status isn't retained.
void Failed()
{
  char status[2048] = {};
  const int n = Match()->status(status, sizeof status);
  if (n <= 0 || size_t(n) >= sizeof status)
    status[0] = 0;
  else
    status[n] = 0;
  const auto field = [&](const char* key) {
    auto value = TopString(s_event.text, key);
    return value.empty() ? TopString(status, key) : value;
  };
  const std::string phase = s_event.phase, code = field("code");
  const std::string text = Trimmed(s_event.text);
  auto minimum = field("minimum_version");
  if (minimum.empty())
    minimum = field("min_version");
  // Older adapters forward the HTTP refusal line, or just the required version.
  constexpr std::string_view marker = "426 Update required: ";
  const auto at = text.find(marker);
  const bool update = phase == "update_required" || code == "update_required" ||
                      field("error") == "update_required";
  if (minimum.empty() && at != text.npos)
    minimum = text.substr(at + marker.size());
  if (minimum.empty() && update)
    minimum = text;
  if (const auto required = ParseVersion(minimum))
  {
    auto current = BuildVersion(OmcKit::Build());
    if (current.empty())
      current = field("current_version");
    if (const auto ours = ParseVersion(current); ours && *required > *ours)
      return Fail("Update to play online: you have " + current + ", " + minimum + " or newer is needed",
                  OMC_UPDATE_REQUIRED, current, minimum);
  }

  // Never echo a raw version payload. A failed idle event is the native library's
  // network failure. An idle status from the friend picker is a cancellation.
  const std::string reason = text.empty() || text.front() == '{' || update || at != text.npos ?
                                 "No match found." : text;
  if (code == "transient" || code == "unreachable" || code == "timeout" || update ||
      (code.empty() && (phase == "transient" || phase == "idle" || phase == QUEUE)))
    return Retry(reason);
  Fail(reason);
}

void Release()
{
  const omc_link link = s_link;
  s_link = {};
  if (link.done)
    link.done(link.ctx);  // after the ticket was taken this also ends the match in the library
}

// While a found match waits for the game (booting, reading its files for the fingerprint), the link is
// still read: its packets are dropped (the other side resends HELLO and SYNC until it hears back), but the
// link's own buffer never fills, so it never ends the match as a game that isn't reading.
void Drain()
{
  uint8_t packet[OMC_PACKET];
  for (int i = 0; s_link.read && i < 256 && s_link.read(s_link.ctx, packet, 0); ++i)
  {
  }
}

void HandOver()
{
  if (!DriverReady())
  {
    Drain();
    if (GameRunning() && !s_said_getting_ready)
    {
      s_said_getting_ready = true;
      Say("Match found. Getting the game ready (reading your game files)...", false);
    }
    if (Clock::now() - s_search.since < HOLD)
      return;
    Release();
    return Fail(GameRunning() ? "The match was let go: this game can't play it." :
                                "The match was let go: no game was started in time.");
  }
  s_state = SearchState::Linking;
  const omc_link link = s_link;
  s_link = {};  // the kit's from here, whatever Matched answers
  if (!OmcKit::Matched(s_event.ticket, s_event.ticket_len, &link, &s_queued, s_search.journal))
    Fail("Couldn't start the match: this game can't play it.");
  else
    s_search.journal.clear();
}
}  // namespace

ReplayRequest EnableWatch(WatchBuild build, std::function<void()> boot_offline)
{
  if (build.id.empty() || !build.data_dir.is_absolute() || !boot_offline)
    return nullptr;
  s_watch_build = std::move(build);
  s_boot_offline = std::move(boot_offline);
  return AppReplay;
}

void SetEmbedLine(EmbedLine handler)
{
#if OMC_KIT_YG_CLIENT
  s_embed_line = handler;
#else
  (void)handler;
#endif
}

void SetNotice(Notice notice, void* user)
{
  s_notice = notice;
  s_user = user;
}

bool Available()
{
  return Match() != nullptr;
}

bool GameRunning()
{
#if OMC_KIT_DOLPHIN_GUARD
  const Core::State state = StateNow(Core::System::GetInstance());
#else
  const Core::State state = Core::GetState();
#endif
  return state == Core::State::Running || state == Core::State::Paused;
}

bool Searching()
{
  const SearchState state = s_state;
  return state == SearchState::Searching || state == SearchState::Matched;
}

SearchState State()
{
  return s_state;
}

const Outcome& LastResult()
{
  return s_search.outcome;
}

void ClearResult()
{
  s_search.outcome = {};
}

// `text` as a JSON string, at most `max` bytes of it (cut at a whole UTF-8 character).
static std::string JsonString(std::string text, size_t max)
{
  if (text.size() > max)
  {
    size_t n = max;
    while (n && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80)
      --n;
    text.resize(n);
  }
  std::string out = "\"";
  for (const char c : text)
  {
    if (c == '"' || c == '\\')
      out += '\\', out += c;
    else if (static_cast<unsigned char>(c) < 0x20)
    {
      char esc[8];
      std::snprintf(esc, sizeof esc, "\\u%04x", static_cast<unsigned char>(c));
      out += esc;
    }
    else
      out += c;
  }
  return out + "\"";
}
// `key`: `value` (a JSON value) first in the options object, unless the object already names `key`
// (the game's own value wins) or isn't an object the kit can read.
static std::string WithKey(const std::string& target, const char* key, const std::string& value)
{
  const std::string quoted = std::string("\"") + key + "\"";
  const size_t open = target.find_first_not_of(" \t\r\n");
  if (open == std::string::npos || target[open] != '{' || target.find(quoted) != std::string::npos)
    return target;
  const size_t next = target.find_first_not_of(" \t\r\n", open + 1);
  const bool empty = next != std::string::npos && target[next] == '}';
  return target.substr(0, open + 1) + quoted + ":" + value + (empty ? "" : ",") +
         target.substr(open + 1);
}
// What the site wants from every kit seat, merged into find()'s options without the game naming it:
// "omc_fingerprint" puts the seat in its replay-equivalence group (the fingerprint the driver offers for
// every mode), and "copy_build" names the build in the pool's build-pair record (the name this build's
// HELLO gives, Options::build; up to 256 characters). Never used for matching beyond that. And
// "omc_profile", the driver's profile: the library asks YouGame for the seat's identity under it, and the
// driver checks that identity against its own profile, so a seat asked under the library's default
// (slug@0) is dropped and the receipt signed by a guest key that links to nothing.
// When the app started the game: the listing it launched ("slug", the app's YOUGAME_GAME) and its site
// ("staging", from hello's siteUrl). The library uses the same stdio session through yg_host::relay.
static std::string AppFields(std::string out)
{
#if OMC_KIT_YG_CLIENT
  const char* const stdio = std::getenv("YOUGAME_STDIO");
  if (!stdio || std::strcmp(stdio, "1"))
    return out;
  const char* const game = std::getenv("YOUGAME_GAME");
  const std::string slug = game ? game : "";
  const bool slug_ok = !slug.empty() && slug.size() <= 128 &&
                       std::all_of(slug.begin(), slug.end(), [](unsigned char c) {
                         return std::isalnum(c) || c == '-' || c == '_' || c == '.';
                       });
  if (slug_ok)
    out = WithKey(out, "slug", "\"" + slug + "\"");
  std::string site;
  {
    std::lock_guard g(s_app_lock);
    site = s_app_site;
  }
  // yougame.co (with or without www) is production; any other https site the app names (staging, a
  // preview) is staging=true. A third production host would need adding here.
  const bool production = site == "https://yougame.co" || site == "https://www.yougame.co";
  if (!site.empty() && site.rfind("https://", 0) == 0)
    out = WithKey(out, "staging", production ? "false" : "true");
  Log("as the app's game (%s), on %s", slug_ok ? "slug from the app" : "no slug from the app",
      site.empty() ? "the build's own site (the app hasn't said its site yet)" :
      production   ? "yougame.co" :
                     "staging");
#endif
  return out;
}

// The app started the game and hasn't said its site yet: Find waits for its hello (up to FP_WAIT) rather
// than going out as the build's own site.
static bool AwaitingApp()
{
#if OMC_KIT_YG_CLIENT
  const char* const stdio = std::getenv("YOUGAME_STDIO");
  if (!stdio || std::strcmp(stdio, "1"))
    return false;
  std::lock_guard g(s_app_lock);
  return s_app_site.empty();
#else
  return false;
#endif
}

// These two string options belong to the driver. Remove an old value from the target before
// adding the snapshot. Never leave duplicate keys for the online library to interpret.
static bool DropKey(std::string& target, const std::string& key)
{
  const std::string quoted = "\"" + key + "\"";
  const size_t at = target.find(quoted);
  if (at == std::string::npos)
    return true;
  const size_t colon = target.find_first_not_of(" \t\r\n", at + quoted.size());
  if (colon == std::string::npos || target[colon] != ':')
    return false;
  const size_t value = target.find_first_not_of(" \t\r\n", colon + 1);
  if (value == std::string::npos || target[value] != '"')
    return false;
  size_t end = value + 1;
  while (end < target.size() && target[end] != '"')
    end += target[end] == '\\' ? 2 : 1;
  if (end >= target.size())
    return false;
  const size_t next = target.find_first_not_of(" \t\r\n", end + 1);
  const size_t prev = target.find_last_not_of(" \t\r\n", at - 1);
  if (next == std::string::npos || prev == std::string::npos)
    return false;
  if (target[next] == ',')
    target.erase(at, next + 1 - at);
  else if (target[next] == '}')
  {
    const size_t from = target[prev] == ',' ? prev : at;
    target.erase(from, next - from);
  }
  else
    return false;
  return target.find(quoted) == std::string::npos;
}

static bool SendFind(const char* mode, std::string target)
{
  s_queued = OmcKit::QueueAdmission();
  const size_t open = target.find_first_not_of(" \t\r\n");
  if (open == std::string::npos || target[open] != '{' ||
      !DropKey(target, "omc_fingerprint") || !DropKey(target, "omc_engine_release"))
  {
    Fail("Couldn't read the matchmaking options.");
    return false;
  }
  std::string out = AppFields(target);
  if (!s_queued.profile.empty() && target.find("\"profile\"") == std::string::npos)
    out = WithKey(out, "omc_profile", JsonString(s_queued.profile, 128));
  // A ready driver may have no gameplay key. Search untagged and still check the release at HELLO.
  if (!s_queued.fingerprint.empty())
  {
    out = WithKey(out, "omc_fingerprint", "\"" + s_queued.fingerprint + "\"");
    if (!s_queued.engine_release.empty())
      out = WithKey(out, "omc_engine_release", JsonString(s_queued.engine_release, 64));
  }
  if (const std::string build = OmcKit::Build(); !build.empty())
    out = WithKey(out, "copy_build", JsonString(build, 256));
  if (s_joining_room)
    s_join_at = Clock::now();  // time spent reading gameplay files does not count against the room
  s_search.since = Clock::now();
  s_search.phase.clear();  // no library status yet, including on a retry
  Match()->find(mode, out.c_str());
  Log("search sent: %s", mode);
  return true;
}

static void Reset(bool busy = false)
{
  if (s_pool.Active())
    s_pool.Stop(busy);
  else if (s_state == SearchState::Matched)
    Release();
  else if (Searching() && !s_search.booting && !s_search.retry_at && Match())
    Match()->cancel();
  EndJournal("cancelled");
  s_state = SearchState::Idle;
  s_search = {};
  s_joining_room = false;
}

static bool Attempt()
{
  s_search.retry_at.reset();
  const bool booting = !OmcKit::HasDriver();
  s_search.booting = booting || AwaitingApp();
  s_search.since = Clock::now();
  Say(booting ? "Waiting for the game to read its gameplay files..." :
      s_search.mode == QUEUE ? "Looking for an opponent..." :
      s_search.mode == "invite" ? "Pick a friend in YouGame..." : "Waiting for your friend...",
      false);
  return s_search.booting || SendFind(s_search.mode.c_str(), s_search.target);
}

bool Find(const char* mode, const char* target_json)
{
  if (OmcKit::Watching())
    return false;
  if (OmcKit::InMatch())
  {
    Say("A match is already on.", true);
    return false;
  }
  if (s_pool.Locked())
    return false;  // recover the previous decision before any seat reuse
  Reset();
  if (s_pool.Installed() && mode && !std::strcmp(mode, QUEUE))
  {
    s_queued = OmcKit::QueueAdmission();
    using Start = OmcKitPool::detail::Owner::Start;
    const auto path = s_pool.Begin(target_json ? target_json : "{}", s_queued);
    if (path == Start::Failed)
    {
      Fail("Couldn't start the pool search.");
      return false;
    }
    if (path == Start::Pool)
    {
      s_search.mode = QUEUE;
      s_state = SearchState::Searching;
      return true;
    }
  }
  if (!Match())
  {
    Fail("Find needs YouGame's online library (yougame_online) next to this program.");
    return false;
  }
  bool known = false;
  for (const char* name : MODES)
    known = known || (mode && !std::strcmp(mode, name));
  if (!known)
  {
    Fail(std::string("Find: the YouGame library takes queue, friend, room or invite, not \"") +
         (mode ? mode : "") + "\".");
    return false;
  }
  s_state = SearchState::Searching;
  s_search.mode = mode;
  s_search.target = target_json ? target_json : "{}";
  return Attempt();
}

// A room by its id, typed (RoomCode's) or from the app (as the app gave it): through the library's
// find("room"). The id is only [A-Za-z0-9_-], so quoting it needs no escapes.
static bool EnterRoom(const std::string& room, std::string* why)
{
  std::string reason;
  if (!Available())
    reason = "That's a YouGame room code, and this build has no YouGame online library: on the same "
             "network, use the other player's long code.";
  else if (OmcKit::InMatch())
    reason = "A match is already on.";
  else if (Find("room", ("{\"room\":\"" + room + "\"}").c_str()))
  {
    s_joining_room = true;
    s_room_preparing = false;
    s_join_at = Clock::now();
    Log("join: a room code, %zu characters", room.size());
    return true;
  }
  else
  {
    if (why)  // Find put its reason on screen
      *why = "Couldn't join that room.";
    return false;
  }
  Say(reason, true);
  if (why)
    *why = reason;
  return false;
}

bool Join(const std::string& code, std::string* why)
{
  const std::string text = Trimmed(code);
  std::string reason;
  if (omc_code_valid(text.c_str()))
  {
    if (s_pool.Locked())
      return false;
    if (s_pool.Active())
      Reset();
    Log("join: an omc code");
    if (OmcKit::JoinCode(text, &reason))
      return true;
  }
  else if (PrivateCode(text))
  {
    reason = "This game can't join that kind of code. Ask the other player for a YouGame room code, "
             "or their long code if you're on the same network.";
    Log("join: an omc-client rendezvous code (the kit joins YouGame room codes, not these)");
  }
  else if (const std::string room = RoomCode(text); room.empty())
  {
    reason = NOT_A_CODE;
    // Why it isn't one, without the code: its length and whether it has a character neither code uses.
    bool other = false;
    for (const char c : text)
      other = other || !(std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '-');
    Log("join: not a code (%zu characters%s; a room code is 6-12 letters and digits, an omc code 63)",
        text.size(), other ? ", has other characters" : "");
  }
  else
    return EnterRoom(room, why);
  Say(reason, true);
  if (why)
    *why = reason;
  return false;
}

bool JoinRoom(const std::string& room)
{
  // As the app gave it (Orca's mpTicket takes it unchanged): only checked that quoting needs no escapes.
  bool plain = !room.empty() && room.size() <= 64;
  for (const char c : room)
    plain = plain && (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-');
  if (!plain)
  {
    Log("join: the app's room isn't a room id (%zu characters)", room.size());
    return false;
  }
  Log("join: a room from the app");
  return EnterRoom(room, nullptr);
}

void Poll()
{
  // Drain offers during Watch so they cannot be claimed after Detach. A cold
  // Watch boot still starts no client, and a read may select Watch in yg_update.
  if (!OmcKit::Watching())
    StartClient();
#if OMC_KIT_YG_CLIENT
  if (s_client)
    yg_update();
#endif
  if (OmcKit::Watching())
    return;
#if OMC_KIT_YG_CLIENT
  JoinKeptRoom();
#endif
  if (s_state == SearchState::Ended)
    s_state = SearchState::Idle;
  if (s_pool.RecoveringStop() && !Searching())
  {
    // Cancel and Busy are immediate for the UI. A raced yes still needs
    // recovery and possibly a didnt-start, even with no active search.
    OmcKitPool::Go ignored;
    s_pool.Poll(ignored);
  }
  if (OmcKit::InMatch())
  {
    if (Searching())
      Reset();  // a direct-code match took over
    if (s_search.outcome.result != OMC_NONE)
      ClearResult();
    s_state = OmcKit::State() == OmcKit::DriverState::Playing ? SearchState::Playing :
                                                              SearchState::Linking;
    return;
  }
  if (s_state == SearchState::Linking || s_state == SearchState::Playing)
  {
    if (s_pool.HandedOff())
      s_pool.End(s_state != SearchState::Playing);
    s_state = SearchState::Ended;
    s_search.outcome = OmcKit::detail::MatchEnd();
    if (s_search.outcome.result == OMC_NONE)
      s_search.outcome = {OMC_MATCH_ENDED, OmcKit::StatusLine(), {}, {}, "ended"};
    if (!s_search.outcome.text.empty())
      Say(s_search.outcome.text, true);
    return;
  }
  if (s_pool.Active() && Searching())
  {
    OmcKitPool::Go go;
    switch (s_pool.Poll(go))
    {
    case PoolEvent::Waiting:
      return;
    case PoolEvent::Released:
      s_search.outcome = {OMC_PEER_LEFT, omc_left_text("quit"), {}, {}, "peer_left"};
      return;
    case PoolEvent::Busy:
      s_state = SearchState::Ended;
      s_search.outcome = {OMC_CANCELLED, {}, {}, {}, "busy"};
      return;
    case PoolEvent::Stopped:
      s_state = SearchState::Ended;
      s_search.outcome = {OMC_CANCELLED, {}, {}, {}, "cancelled"};
      return;
    case PoolEvent::Committed:
      ClearResult();
      s_state = SearchState::Matched;
      return;
    case PoolEvent::Ready:
      s_state = SearchState::Linking;
      if (!(
#if OMC_KIT_V4
          go.group ? OmcKit::MatchedV4(*go.group, go.links, &s_queued) :
#endif
          OmcKit::Matched(go.ticket.data(), go.ticket.size(), &go.link, &s_queued)))
      {
        s_pool.End(true);
        Fail("Couldn't start the match: this game can't play it.");
      }
      return;
    }
  }
  if (s_state == SearchState::Matched)
    return HandOver();
  if (!Searching())
    return;
  if (s_search.retry_at && (Clock::now() < *s_search.retry_at || !Attempt()))
    return;
  if (s_search.booting)
  {
    const auto waited = Clock::now() - s_search.since;
    const bool ready = DriverReady();
    if ((!ready && waited < HOLD) || (AwaitingApp() && waited < FP_WAIT))
      return;
    s_search.booting = false;
    if (!ready)
      return Fail("Couldn't start the search. The game wasn't ready in time.");
    if (!SendFind(s_search.mode.c_str(), s_search.target))
      return;
  }
  switch (Match()->next(&s_event, &s_link))
  {
  case YG_MATCH_STATUS:
  {
    // Signing in shows the browser's address and code: the player has to act on it. Only the phase
    // is logged: a status's text may carry a code (sign-in, a room).
    Log("status: %s", s_event.phase);
    // Native v3 reports a withdrawn offer or held room by returning to the queue.
    // This search stays live. Record the lost pairing before forwarding its retry notice.
    if (s_search.mode == QUEUE && !std::strcmp(s_event.phase, QUEUE) &&
        (s_search.phase == "proposed" || s_search.phase == "room" ||
         s_search.phase == "connecting" || s_search.phase == "linking"))
      s_search.outcome = {OMC_PEER_LEFT, omc_left_text("quit"), {}, {}, "peer_left"};
    s_search.phase = s_event.phase;
    if (s_search.phase == "idle" && s_search.mode == "invite")
    {
      s_state = SearchState::Ended;
      s_search.outcome = {OMC_CANCELLED, {}, {}, {}, "cancelled"};
      return;
    }
    if (s_search.phase == "update_required")
    {
      Failed();
      Match()->cancel();
      return;
    }
    s_search.since = Clock::now();
    const bool signing_in = s_search.phase == "signing_in";
    if (signing_in)
      s_join_at = Clock::now();  // the wait starts once the player has signed in
    if (s_joining_room)
    {
      char status[2048];
      const int n = Match()->status(status, sizeof status);
      const bool preparing =
          n > 0 && size_t(n) <= sizeof status && std::string(status, size_t(n)).find("\"preparing\":true") != std::string::npos;
      if (preparing != s_room_preparing)
        Log("join: %s", preparing ? "a friend is still getting the game; the room waits" : "the friend is done preparing");
      if (preparing || s_room_preparing)
        s_join_at = Clock::now();
      s_room_preparing = preparing;
    }
    if (s_event.text[0])
      Say(s_event.text, signing_in);
    break;
  }
  case YG_MATCH_READY:
    ClearResult();
    Log("match found");
    s_state = SearchState::Matched;
    s_joining_room = false;
    s_said_getting_ready = false;
    s_search.since = Clock::now();
    if (!GameRunning())
      Say("Match found: start the game within 60 seconds to play it.", true);
    HandOver();
    break;
  case YG_MATCH_FAILED:
    Log("search failed (phase %s)", s_event.phase);
    Failed();
    break;
  default:
    // next() need not retain the last status in s_event on an empty poll.
    if (s_search.mode == QUEUE &&
        (s_search.phase.empty() || s_search.phase == QUEUE || s_search.phase == "waiting" ||
         s_search.phase == "searching" || s_search.phase == "queued") &&
        Clock::now() - s_search.since >= QUEUE_WAIT)
    {
      Match()->cancel();
      return Retry("The queue didn't respond within 60 seconds.");
    }
    if (s_joining_room && !s_room_preparing && s_search.phase != "signing_in" &&
        s_search.phase != "connecting" && s_search.phase != "linking" &&
        Clock::now() - s_join_at >= ROOM_WAIT)
    {
      Match()->cancel();
      Log("join: nobody answered in that room in %d s (phase %s)", int(ROOM_WAIT.count()), s_search.phase.c_str());
      // In the room with nobody there, or never in it (YouGame didn't answer the room search).
      Fail(s_search.phase == "room" ?
              "Nobody was in that room after 60 seconds. Check the code with the other player, or "
              "have them open their room again." :
              "YouGame didn't open that room within 60 seconds. Check your connection and try again.");
    }
    break;
  }
}

void Cancel()
{
  if (!Searching())
    return;
  Reset();
  s_search.outcome = {OMC_CANCELLED, {}, {}, {}, "cancelled"};
  Log("stopped by the player");
  Say("Stopped searching.", false);
}

void Receipt(void*, const uint8_t* bytes, size_t len)
{
  if (Match())
    Match()->receipt(bytes, len);
}

bool AppPad(int seat, GCPadStatus* out)
{
  if (OmcKit::Watching())
    return false;
  StartClient();
  yg_pad pad;
  // The library keeps the app's last line: a seat stays until a line leaves it out (the pad left),
  // so there is no timeout to neutral here.
  if (!out || seat < 0 || seat >= YG_PAD_SEATS || yg_pads_latest(seat, &pad, nullptr) != 1)
    return false;
  *out = MapAppPad(pad);
  return true;
}
}  // namespace OmcKitFind

namespace OmcKitPool
{
bool Install(Service& service, DualSearch dual)
{
  using namespace OmcKitFind;
  if (Searching() || OmcKit::InMatch() || !s_pool.Install(service, std::move(dual)))
    return false;
  if (s_pool.Locked())
  {
    s_queued = s_pool.Held().admission;
    s_search = {};
    s_search.mode = QUEUE;
    s_state = SearchState::Searching;
  }
  return true;
}

void Busy()
{
  using namespace OmcKitFind;
  if (!s_pool.Active() || !Searching())
    return;
  Reset(true);
  s_search.outcome = {OMC_CANCELLED, {}, {}, {}, "busy"};
}

void DidntStart()
{
  using namespace OmcKitFind;
  if (!s_pool.Active() || !s_pool.Locked() || s_state == SearchState::Playing ||
      OmcKit::State() == OmcKit::DriverState::Playing)
    return;
  if (s_pool.HandedOff() && OmcKit::InMatch())
    OmcKit::Leave();
  Reset();
  s_search.outcome = {OMC_CANCELLED, {}, {}, {}, "didnt-start"};
}
}  // namespace OmcKitPool
