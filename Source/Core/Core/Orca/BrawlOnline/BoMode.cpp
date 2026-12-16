// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Orca/BrawlOnline/OrcaLink.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>

#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/Engine.h"
#include "BrawlOnline/Online/GameAlive.h"
#include "BrawlOnline/Online/GameBridge.h"
#include "BrawlOnline/Online/OnlineClient.h"
#include "BrawlOnline/Online/OnlineSession.h"
#include "Common/CommonPaths.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/Orca/Bridge.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/UX/BrawlOnlineSignIn.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/Rollback/Rollback.h"
#include "Core/System.h"

namespace Orca::BoMode
{
namespace
{
static_assert(FRAME_END == ::BrawlOnline::FRAME_END);
static_assert(FRAME_END_NEXT == ::BrawlOnline::LOOP_END);

// -1: not read yet; 0 off; 1 on.
std::atomic<int> s_enabled{-1};

// The routes' calls, as tests set them (nullptr: the real ones).
std::atomic<FrameEndCall> s_orca_session_call{nullptr};
std::atomic<FrameEndCall> s_bridge_call{nullptr};
std::atomic<ResetCall> s_reset_call{nullptr};
std::atomic<ShutdownCall> s_shutdown_call{nullptr};

// This boot went online (OnHardwareInit).
std::atomic<bool> s_online{false};

// The YouGame network as tests force it: -1 the build's; 0 off; 1 on.
std::atomic<int> s_yougame_net{-1};
// The hello as tests set it (nullptr: the bridge's).
std::atomic<HelloCall> s_hello_call{nullptr};

// How long the start waits for the app's answer to hello.
constexpr std::chrono::seconds HELLO_TIMEOUT{10};

// FNV-1a, 64 bits: the same value on every platform and build, unlike std::hash.
u64 Fnv1a64(std::string_view bytes)
{
  u64 hash = 0xcbf29ce484222325ULL;
  for (const char c : bytes)
  {
    hash ^= static_cast<u8>(c);
    hash *= 0x100000001b3ULL;
  }
  return hash;
}

bool IsAsciiSpace(char c)
{
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

std::optional<picojson::object> BridgeHello()
{
  picojson::object request;
  request["type"] = picojson::value("hello");
  return Orca::Bridge::Request(std::move(request), HELLO_TIMEOUT);
}

// The host part of a name or URL, lower case: no scheme, user, port, path or final dot.
std::string HostOf(std::string_view text)
{
  if (const size_t scheme = text.find("://"); scheme != std::string_view::npos)
    text.remove_prefix(scheme + 3);
  text = text.substr(0, text.find_first_of("/?#"));
  if (const size_t at = text.rfind('@'); at != std::string_view::npos)
    text.remove_prefix(at + 1);
  if (text.starts_with('['))
  {
    text = text.substr(1, text.find(']') - 1);
  }
  else if (std::count(text.begin(), text.end(), ':') == 1)
  {
    text = text.substr(0, text.find(':'));
  }
  while (text.ends_with('.'))
    text.remove_suffix(1);
  std::string host(text);
  std::transform(host.begin(), host.end(), host.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return host;
}

// The instruction FRAME_END replaced, then on: Brawl's store, as the core's own Dolphin tree runs
// it, or (not Brawl's loop there: a launcher before its game is in RAM) whatever word is there,
// as the interpreter runs it.
void RunReplaced(const Core::CPUThreadGuard& guard)
{
  auto& system = guard.GetSystem();
  auto& ppc = system.GetPPCState();
  // Read again: the session's route can load a snapshot, memory included.
  const u32 word = PowerPC::MMU::HostRead<u32>(guard, FRAME_END);
  if (word == FRAME_END_WORD)
  {
    PowerPC::MMU::HostWrite<u32>(guard, ppc.gpr[0], ppc.gpr[23] + 0x100);
    ppc.npc = FRAME_END_NEXT;
    return;
  }
  ppc.npc = FRAME_END + 4;
  Interpreter::RunInterpreterOp(system.GetInterpreter(), UGeckoInstruction{word});
}
}  // namespace

bool Enabled()
{
  int enabled = s_enabled.load(std::memory_order_relaxed);
  if (enabled < 0)
  {
    enabled = Orca::GetEnv("ORCA_BO_MODE") == "1" ? 1 : 0;
    s_enabled.store(enabled, std::memory_order_relaxed);
    if (enabled)
      NOTICE_LOG_FMT(BRAWLBACK, "BO mode: the Brawl Online core runs on Orca (ORCA_BO_MODE=1)");
  }
  return enabled == 1;
}

void SetEnabledForTests(std::optional<bool> enabled)
{
  s_enabled.store(enabled ? (*enabled ? 1 : 0) : -1, std::memory_order_relaxed);
}

void TurnOffOrcaSession()
{
  if (!Enabled())
    return;
  std::string cleared;
  for (const char* name : {"ORCA_SESSION", "ORCA_PROFILE", "ORCA_MOD_DIR"})
  {
    if (Orca::GetEnv(name).empty())
      continue;
#ifdef _WIN32
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
    cleared += cleared.empty() ? name : std::string(", ") + name;
  }
  NOTICE_LOG_FMT(BRAWLBACK, "BO mode: Orca's session, profile, menus and game patches are off{}",
                 cleared.empty() ? std::string() : " (cleared " + cleared + ")");
}

bool ResolvesOrcaBundle()
{
  return !Enabled();
}

void SelectSessionBackend()
{
  if (!Enabled())
    return;
  RegisterOrcaLink();
  ::Online::Session::SelectConfigured();
  const bool signed_in = File::Exists(File::GetUserPath(D_ONLINE_IDX) + "user.json");
  NOTICE_LOG_FMT(BRAWLBACK, "BO mode: {}; user.json {}",
                 ::Online::Session::HasBackend() ? "session backend set" :
                                                   "no session backend: a match stays kept",
                 signed_in ? "present" : "absent (signed out)");
}

void OnHardwareInit()
{
  s_online.store(false);
  if (!Enabled())
    return;
  if (YouGameServices() && !YouGameHostsAllowed())
  {
    ERROR_LOG_FMT(BRAWLBACK,
                  "BO mode (YouGame network): matchmaking host '{}', IPv6 '{}', accounts '{}' "
                  "refused: this build plays only on YouGame's servers, so all three must be "
                  "empty; staying offline (set [Online] MatchmakingHost= and AccountsUrl=, and "
                  "leave MatchmakingHost6 and UseDevServer unset)",
                  Config::GetMatchmakingHost(), Config::GetMatchmakingHost6(),
                  Config::GetAccountsUrl());
    return;
  }
  if (!OnlineHostsAllowed())
  {
    ERROR_LOG_FMT(BRAWLBACK,
                  "BO mode: matchmaking host '{}', IPv6 '{}', accounts '{}': brawlonline.net's or "
                  "not set; staying offline (set [Online] MatchmakingHost and AccountsUrl to "
                  "another server, or, in a hers build, make the opt-in file {})",
                  Config::GetMatchmakingHost(), Config::GetMatchmakingHost6(),
                  Config::GetAccountsUrl(), HerServersOptInPath());
    return;
  }
  s_online.store(true);
  const ResetCall reset = s_reset_call.load();
  (reset ? reset : ::Online::GameBridge::Reset)();
}

bool Online()
{
  return s_online.load();
}

bool IsBrawlOnlineHost(std::string_view host_or_url)
{
  constexpr std::string_view NAME = "brawlonline.net";
  const std::string host = HostOf(host_or_url);
  return host == NAME || (host.size() > NAME.size() && host.ends_with(NAME) &&
                          host[host.size() - NAME.size() - 1] == '.');
}

bool OnlineHostsAllowed()
{
  if (YouGameServices())
    return YouGameHostsAllowed();
  const std::string mm = Config::GetMatchmakingHost();
  const std::string mm6 = Config::GetMatchmakingHost6();  // empty: IPv6 off
  const std::string accounts = Config::GetAccountsUrl();
  if (HerServersOptIn())
    return !HostOf(mm).empty() && !HostOf(accounts).empty();
  return !HostOf(mm).empty() && !IsBrawlOnlineHost(mm) && !IsBrawlOnlineHost(mm6) &&
         !HostOf(accounts).empty() && !IsBrawlOnlineHost(accounts);
}

std::string HerServersOptInPath()
{
#ifdef _WIN32
  std::string home = Orca::GetEnv("USERPROFILE");
#else
  std::string home = Orca::GetEnv("HOME");
#endif
  if (home.empty())
    return {};
  if (home.back() != '/' && home.back() != '\\')
    home.push_back('/');
  return home + std::string(HER_SERVERS_OPT_IN_FILE);
}

bool HerServersOptIn()
{
#ifdef ORCA_BO_SERVERS_HERS
  const std::string path = HerServersOptInPath();
  return !path.empty() && File::Exists(path);
#else
  return false;
#endif
}

void SetResetCallForTests(ResetCall reset)
{
  s_reset_call.store(reset);
}

bool YouGameNet()
{
  const int forced = s_yougame_net.load(std::memory_order_relaxed);
  if (forced >= 0)
    return forced == 1;
#ifdef ORCA_BO_YOUGAME
  return true;
#else
  return false;
#endif
}

void SetYouGameNetForTests(std::optional<bool> on)
{
  s_yougame_net.store(on ? (*on ? 1 : 0) : -1, std::memory_order_relaxed);
}

bool YouGameServices()
{
#ifdef ORCA_BO_SERVERS_HERS
  return false;
#else
  return YouGameNet();
#endif
}

bool YouGameHostsAllowed()
{
  return Config::GetMatchmakingHost().empty() && Config::GetMatchmakingHost6().empty() &&
         Config::GetAccountsUrl().empty();
}

std::string YouGameDisplayName(std::string_view name)
{
  while (!name.empty() && IsAsciiSpace(name.front()))
    name.remove_prefix(1);
  std::string out;
  size_t units = 0;
  size_t i = 0;
  while (i < name.size())
  {
    const u8 lead = static_cast<u8>(name[i]);
    size_t len;
    u32 cp;
    if (lead < 0x80)
    {
      len = 1;
      cp = lead;
    }
    else if ((lead & 0xE0) == 0xC0)
    {
      len = 2;
      cp = lead & 0x1F;
    }
    else if ((lead & 0xF0) == 0xE0)
    {
      len = 3;
      cp = lead & 0x0F;
    }
    else if ((lead & 0xF8) == 0xF0)
    {
      len = 4;
      cp = lead & 0x07;
    }
    else
    {
      // A continuation byte with no lead, or a byte UTF-8 never uses.
      ++i;
      continue;
    }
    if (i + len > name.size())
      break;
    bool valid = true;
    for (size_t k = 1; k < len; ++k)
    {
      const u8 next = static_cast<u8>(name[i + k]);
      if ((next & 0xC0) != 0x80)
      {
        valid = false;
        break;
      }
      cp = (cp << 6) | (next & 0x3F);
    }
    if (!valid)
    {
      ++i;
      continue;
    }
    const std::string_view bytes = name.substr(i, len);
    i += len;
    // Overlong forms, UTF-16 surrogates and values past Unicode's last are not characters.
    constexpr u32 SMALLEST[] = {0, 0, 0x80, 0x800, 0x10000};
    if (cp < SMALLEST[len] || (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF)
      continue;
    // C0 and C1 control characters, and DEL.
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0))
      continue;
    const size_t need = cp > 0xFFFF ? 2 : 1;
    if (units + need > YOUGAME_NAME_UNITS)
      break;
    units += need;
    out.append(bytes);
  }
  while (!out.empty() && IsAsciiSpace(out.back()))
    out.pop_back();
  return out.empty() ? std::string("Player") : out;
}

std::string YouGameConnectCode(std::string_view name, std::string_view id)
{
  std::string code;
  for (const char c : name)
  {
    if (code.size() == 4)
      break;
    if (c >= 'a' && c <= 'z')
      code.push_back(static_cast<char>(c - 'a' + 'A'));
    else if (c >= 'A' && c <= 'Z')
      code.push_back(c);
  }
  while (code.size() < 4)
    code.push_back('X');
  const u64 hash = Fnv1a64(id);
  u64 number = hash % 1000;
  if (number == 0)
    number = 1 + (hash / 1000) % 999;
  code.push_back('#');
  code += std::to_string(number);
  return code;
}

std::optional<YouGameUser> YouGameUserFromHello(const picojson::object& result)
{
  // Signed in: the hello names this game's pseudonym of the account. A guest's is null.
  const auto account = result.find("account");
  if (account == result.end() || !account->second.is<std::string>() ||
      account->second.get<std::string>().empty())
  {
    return std::nullopt;
  }
  const auto player = result.find("player");
  if (player == result.end() || !player->second.is<picojson::object>())
    return std::nullopt;
  const picojson::object& p = player->second.get<picojson::object>();
  const auto id_it = p.find("id");
  if (id_it == p.end() || !id_it->second.is<std::string>())
    return std::nullopt;
  const std::string& id = id_it->second.get<std::string>();
  if (id.empty() || id.size() > YOUGAME_ID_MAX ||
      !std::all_of(id.begin(), id.end(), [](char c) { return c > 0x20 && c < 0x7F; }))
  {
    return std::nullopt;
  }
  std::string name;
  if (const auto name_it = p.find("name");
      name_it != p.end() && name_it->second.is<std::string>())
  {
    name = name_it->second.get<std::string>();
  }
  YouGameUser user;
  user.uid = "yg:" + id;
  user.display_name = YouGameDisplayName(name);
  user.connect_code = YouGameConnectCode(name, id);
  return user;
}

std::string YouGameUserJson(const YouGameUser& user)
{
  picojson::object o;
  o["uid"] = picojson::value(user.uid);
  o["displayName"] = picojson::value(user.display_name);
  o["connectCode"] = picojson::value(user.connect_code);
  o["playKey"] = picojson::value(std::string());
  o["latestVersion"] = picojson::value(std::string());
  return picojson::value(o).serialize();
}

bool WriteYouGameUser(const std::string& path, const std::optional<YouGameUser>& user)
{
  if (!user)
    return !File::Exists(path) || File::Delete(path, File::IfAbsentBehavior::NoConsoleWarning);
  const size_t slash = path.find_last_of("/\\");
  if (slash != std::string::npos && !File::CreateFullPath(path.substr(0, slash + 1)))
    return false;
  const std::string temp = File::GetTempFilenameForAtomicWrite(path);
  if (!File::WriteStringToFile(temp, YouGameUserJson(*user)))
  {
    File::Delete(temp, File::IfAbsentBehavior::NoConsoleWarning);
    return false;
  }
  if (!File::RenameSync(temp, path))
  {
    File::Delete(temp, File::IfAbsentBehavior::NoConsoleWarning);
    return false;
  }
  return true;
}

namespace
{
// The bridge's hello as the player's identity. False with no bridge (nothing asked); otherwise true,
// with `user` set, or nullopt and `why` saying why not.
bool HelloUser(std::optional<YouGameUser>* user_out, std::string* why_out)
{
  const HelloCall hello = s_hello_call.load();
  if (!hello && !Orca::Bridge::Ready())
    return false;
  const std::optional<picojson::object> reply = hello ? hello() : BridgeHello();
  std::optional<YouGameUser> user;
  std::string why;
  if (!reply)
  {
    why = "the YouGame app did not answer hello";
  }
  else if (const auto ok = reply->find("ok");
           ok == reply->end() || !ok->second.is<bool>() || !ok->second.get<bool>())
  {
    const auto error = reply->find("error");
    why = fmt::format("the YouGame app refused hello ({})",
                      error != reply->end() && error->second.is<std::string>() ?
                          error->second.get<std::string>() :
                          std::string("no reason given"));
  }
  else if (const auto result = reply->find("result");
           result == reply->end() || !result->second.is<picojson::object>())
  {
    why = "the YouGame app's hello had no result";
  }
  else
  {
    user = YouGameUserFromHello(result->second.get<picojson::object>());
    if (!user)
      why = "signed out of YouGame";
  }
  *user_out = std::move(user);
  *why_out = std::move(why);
  return true;
}

// Copies the kept Brawl Online user.json over the core's, atomically. True when it is there.
[[maybe_unused]] bool CopyHerUserJson(const std::string& from, const std::string& to)
{
  const size_t slash = to.find_last_of("/\\");
  if (slash != std::string::npos && !File::CreateFullPath(to.substr(0, slash + 1)))
    return false;
  const std::string temp = File::GetTempFilenameForAtomicWrite(to);
  if (!File::Copy(from, temp, true) || !File::RenameSync(temp, to))
  {
    File::Delete(temp, File::IfAbsentBehavior::NoConsoleWarning);
    return false;
  }
  return true;
}
}  // namespace

void HerServersIdentity()
{
#ifdef ORCA_BO_SERVERS_HERS
  if (!Enabled() || YouGameServices())
    return;
  if (!HerServersOptIn())
  {
    NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers): no opt-in file ({}); staying offline",
                   HerServersOptInPath());
    return;
  }
  const std::string target = File::GetUserPath(D_ONLINE_IDX) + "user.json";
  // A user.json a yougame build wrote (uid "yg:...", no play key) is not a Brawl Online sign-in.
  if (std::string text; File::ReadFileToString(target, text))
  {
    picojson::value v;
    const bool yougame = picojson::parse(v, text).empty() && v.is<picojson::object>() &&
                         v.contains("uid") && v.get("uid").is<std::string>() &&
                         v.get("uid").get<std::string>().starts_with("yg:");
    if (!yougame)
    {
      NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers): user.json present");
      return;
    }
    // Gone before the first boot, so the core's watcher waits for the Brawl Online one.
    File::Delete(target, File::IfAbsentBehavior::NoConsoleWarning);
  }
  std::optional<YouGameUser> user;
  std::string why;
  if (!HelloUser(&user, &why))
  {
    NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers): no YouGame bridge; no Brawl Online sign-in");
    return;
  }
  if (!user || user->uid.size() <= 3)
  {
    NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers): {}; no Brawl Online sign-in", why);
    return;
  }
  const std::string player_id = user->uid.substr(3);  // "yg:" + the hello's player.id
  const std::string kept = Orca::UX::BrawlOnlineSignIn::Open(
      player_id, user->display_name, [target](const std::string& path) {
        const bool ok = !path.empty() && CopyHerUserJson(path, target);
        NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers): signed in to Brawl Online; user.json {}",
                       ok ? "copied in" : "NOT copied");
      });
  if (kept.empty())
  {
    NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers): Brawl Online sign-in opened");
    return;
  }
  NOTICE_LOG_FMT(BRAWLBACK, "BO mode (her servers): signed in on this PC before; user.json {}",
                 CopyHerUserJson(kept, target) ? "copied in" : "NOT copied");
#endif
}

void YouGameIdentity()
{
  if (!Enabled())
    return;
  if (!YouGameServices())
  {
    HerServersIdentity();
    return;
  }
  const std::string path = File::GetUserPath(D_ONLINE_IDX) + "user.json";
  std::optional<YouGameUser> user;
  std::string why;
  if (!HelloUser(&user, &why))
  {
    NOTICE_LOG_FMT(BRAWLBACK,
                   "BO mode (YouGame network): no YouGame bridge (YOUGAME_STDIO=1 and --embed); "
                   "user.json left as it is");
    return;
  }
  if (!WriteYouGameUser(path, user))
  {
    ERROR_LOG_FMT(BRAWLBACK, "BO mode (YouGame network): couldn't {} {}",
                  user ? "write" : "delete", path);
    return;
  }
  if (user)
  {
    NOTICE_LOG_FMT(BRAWLBACK, "BO mode (YouGame network): signed in as {} ({}); user.json written",
                   user->display_name, user->connect_code);
  }
  else
  {
    NOTICE_LOG_FMT(BRAWLBACK, "BO mode (YouGame network): {}; no user.json (signed out)", why);
  }
}

void SetHelloCallForTests(HelloCall hello)
{
  s_hello_call.store(hello);
}

void Shutdown()
{
  if (!Enabled())
    return;
  const ShutdownCall shutdown = s_shutdown_call.load();
  (shutdown ? shutdown : ::Online::Client::Shutdown)();
}

void SetShutdownCallForTests(ShutdownCall shutdown)
{
  s_shutdown_call.store(shutdown);
}

void OnNewField()
{
  if (Enabled())
    ::Online::GameAlive::Beat();
}

bool HookFrameEnd()
{
  // Brawl, a launcher (a .dol or .elf gets "ID-<file name>"), or no game yet ("00000000"): the
  // game IDs the core's own Dolphin tree hooks.
  const std::string game_id = SConfig::GetInstance().GetGameID();
  if (!game_id.starts_with("RSB") && !game_id.starts_with("ID-") && game_id != "00000000" &&
      !game_id.empty())
  {
    INFO_LOG_FMT(BRAWLBACK, "BO mode: {} is not Brawl; no FRAME_END hook", game_id);
    return false;
  }
  if (const Orca::Profile* profile = Orca::ActiveProfile();
      profile && profile->frame_hook && *profile->frame_hook != FRAME_END)
  {
    ERROR_LOG_FMT(BRAWLBACK,
                  "BO mode: {}'s frame boundary is at {:08x}, not Brawl's FRAME_END {:08x}; no "
                  "frame boundary hook",
                  profile->game_id, *profile->frame_hook, FRAME_END);
    return false;
  }
  NOTICE_LOG_FMT(BRAWLBACK, "BO mode: FRAME_END hook at {:08x}", FRAME_END);
  return true;
}

bool OrcaSessionAtFrameEnd()
{
  if (!Orca::SessionActive())
    return false;
  const Orca::Profile* profile = Orca::ActiveProfile();
  return profile && profile->frame_hook == FRAME_END;
}

FrameEndRoute Route(bool orca_session, u32 word_at_frame_end)
{
  if (orca_session)
    return FrameEndRoute::OrcaSession;
  if (word_at_frame_end == FRAME_END_WORD)
    return FrameEndRoute::Bridge;
  return FrameEndRoute::None;
}

void FrameEnd(const Core::CPUThreadGuard& guard)
{
  // The session's frame boundary runs before the store, as the profile's Start hook did: its
  // snapshots resume here, and the store then runs on the state they put back.
  switch (Route(OrcaSessionAtFrameEnd(), PowerPC::MMU::HostRead<u32>(guard, FRAME_END)))
  {
  case FrameEndRoute::OrcaSession:
  {
    const FrameEndCall call = s_orca_session_call.load();
    (call ? call : ::Rollback::OnFrameBoundary)(guard);
    break;
  }
  case FrameEndRoute::Bridge:
  {
    // Offline: the bridge's searches would connect.
    if (!Online())
      break;
    const FrameEndCall call = s_bridge_call.load();
    (call ? call : ::Online::GameBridge::OnFrameEnd)(guard);
    break;
  }
  case FrameEndRoute::None:
    break;
  }
  RunReplaced(guard);
}

void SetFrameEndCallsForTests(FrameEndCall orca_session, FrameEndCall bridge)
{
  s_orca_session_call.store(orca_session);
  s_bridge_call.store(bridge);
}
}  // namespace Orca::BoMode
