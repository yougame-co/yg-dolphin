// OmcKitFind without the YouGame online library (OmcKit.cmake compiles this one when its headers are
// absent): Find says what is missing, the rest does nothing, so the Qt menu and Play by code still work.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitFind.h"
#include "OmcKitPool.h"

#include <cstdio>
#include <string>

#include "Core/Core.h"
#include "OmcKit.h"
#include "OmcKitEvents.h"
#include "VideoCommon/OnScreenDisplay.h"
#if OMC_KIT_DOLPHIN_GUARD
#include "Core/System.h"
#endif

namespace OmcKitFind
{
namespace
{
Outcome s_outcome;
Notice s_notice = nullptr;
void* s_user = nullptr;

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
const char* const NOT_A_CODE = "That code isn't one this game can join: check it and try again.";

void Say(const std::string& text, bool important)
{
  OSD::AddMessage(text, important ? OSD::Duration::VERY_LONG : OSD::Duration::NORMAL,
                  important ? OSD::Color::RED : OSD::Color::YELLOW);
  if (s_notice)
    s_notice(s_user, text.c_str(), important);
}

// Calls whose argument lists differ between Dolphin versions (as in OmcKitFind.cpp).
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
}  // namespace

ReplayRequest EnableWatch(WatchBuild, std::function<void()>)
{
  return nullptr;
}

bool WatchShared(const std::string&) { return false; }

void SetEmbedLine(EmbedLine)
{
}

void SetNotice(Notice notice, void* user)
{
  s_notice = notice;
  s_user = user;
}

bool Available()
{
  return false;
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
  return false;
}

SearchState State()
{
  if (OmcKit::InMatch())
    return OmcKit::State() == OmcKit::DriverState::Playing ? SearchState::Playing : SearchState::Linking;
  return SearchState::Idle;
}

const Outcome& LastResult()
{
  return s_outcome;
}

void ClearResult()
{
  s_outcome = {};
}

bool EnableOmc1() { return false; }
bool EnableOmc1(const char*, const uint8_t*) { return false; }

bool Find(const char*, const char*)
{
  const char* const text = "Find on YouGame isn't in this build. Play by code works.";
  s_outcome = {OMC_SEARCH_FAILED, text, {}, {}, "failed"};
  Say(text, true);
  return false;
}

bool Join(const std::string& code, std::string* why)
{
  const std::string text = Trimmed(code);
  std::string reason;
  if (omc_code_valid(text.c_str()))
  {
    if (OmcKit::JoinCode(text, &reason))
      return true;
  }
  else
  {
    reason = RoomCode(text).empty() ? NOT_A_CODE :
                                      "That's a YouGame room code, and this build can't join rooms: "
                                      "use the other player's long code.";
  }
  Say(reason, true);
  if (why)
    *why = reason;
  return false;
}

bool GuestRoomCodes() { return false; }

// No library, so no app client asks for rooms; a fork's own client handing one over hears why here.
bool JoinRoom(const std::string& room, const std::string&)
{
  return Join(room);
}
void Poll()
{
  if (auto& launch = OmcKit::detail::shared_launch; launch && !launch->failed)
  {
    launch->Fail();
    std::fprintf(stderr, "[omc-kit] WatchShared failed: no online library\n");
    Say("Couldn't verify this shared replay.", true);
  }
}
bool QuitRequested() { return false; }
void ShutdownClient() {}
void Cancel() {}
void Receipt(void*, const uint8_t*, size_t) {}
bool AppPad(int, GCPadStatus*)
{
  return false;  // no library: the app's pads never reach this build
}
}  // namespace OmcKitFind

namespace OmcKitPool
{
bool Install(Service&, DualSearch) { return false; }
void Search(uint64_t generation, CheckGeneration still_here, CheckGeneration, const char*)
{
  static uint64_t warned = 0;
  if (!generation)
    warned = 0;
  else if (generation != warned && still_here && still_here(generation))
  {
    warned = generation;
    std::fprintf(stderr, "[omc-kit] shared search: library_missing\n");
    OmcKitFind::Say("Cross-play is unavailable. Searching this game's own players.", true);
  }
}
bool Pending(uint64_t) { return false; }
void Busy() {}
void DidntStart() {}
}  // namespace OmcKitPool
