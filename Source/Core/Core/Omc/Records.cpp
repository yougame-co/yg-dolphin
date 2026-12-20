// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Records.h"

#include <cerrno>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <memory>
#include <system_error>
#include <utility>

#include <fmt/format.h>

#include "Common/CommonFuncs.h"
#include "Common/CommonPaths.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/StringUtil.h"
#include "Core/Omc/Match.h"
#include "Core/Omc/YouGameMatch.h"
#include "Core/Orca/Profile.h"
#include "omc/record.h"

namespace Omc::Records
{
namespace
{
constexpr std::string_view OPTION = "--omc-replay";
// Held exclusively from path selection until Save. The app and harness never reserve a file.
std::string s_standalone_path;
File::IOFile s_reserved;

// UTF-8 on every system; Orca::GetEnv reads it back the same way. Empty `value`: unset.
void PutEnv(const char* name, const std::string& value, bool overwrite = true)
{
  if (!overwrite && !Orca::GetEnv(name).empty())
    return;
#ifdef _WIN32
  _wputenv_s(UTF8ToWString(name).c_str(), UTF8ToWString(value).c_str());
#else
  if (value.empty())
    unsetenv(name);
  else
    setenv(name, value.c_str(), 1);
#endif
}

std::string SafeRoom(std::string_view room)
{
  std::string out;
  for (const char c : room.substr(0, 64))
  {
    const bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                      c == '-' || c == '_';
    out.push_back(keep ? c : '_');
  }
  return out.empty() ? "local" : out;
}
}  // namespace

// Keep in step with the kit's Tools/orca/omc/menus.txt.
const std::string_view REPLAY_MENUS = "@scBoot mash 30 99999 1 40 A\n"
                                      "@muMenuMain:1 mash 30 99999 1 40 A\n"
                                      "@scSelctCharacter 60 63 1 A\n"
                                      "@scSelctCharacter 70 73 2 A\n"
                                      "@scSelctCharacter 90 116 1 SY=255\n"
                                      "@scSelctCharacter 90 116 2 SY=255\n"
                                      "@scSelctCharacter 140 143 1 A\n"
                                      "@scSelctCharacter 150 153 2 A\n"
                                      "@scSelctCharacter 200 203 1 START\n"
                                      "@scSelStage 40 44 1 SY=255\n"
                                      "@scSelStage 60 63 1 A\n";

bool KeepEveryMatch()
{
  if (!EnvVar("OMC_OUT").empty() || EnvVar("ORCA_BO_MODE") == "1")
    return false;
  if (EnvVar("YOUGAME_STDIO") == "1")
    return true;
  return EnvVar("OMC_REPLAY").empty() && EnvVar("OMC_RECORD").empty() && !Orca::HarnessInputActive();
}

std::string DefaultPath(std::string_view user_dir, std::string_view room, std::time_t now)
{
  while (!user_dir.empty() && (user_dir.back() == '/' || user_dir.back() == '\\'))
    user_dir.remove_suffix(1);
  // A user folder at the root ("/User") leaves "", and the records go to "/Online/Records".
  const size_t sep = user_dir.find_last_of("/\\");
  const std::string_view parent = sep == std::string_view::npos ? "." : user_dir.substr(0, sep);
  // The app grants write access to the listing's user directory only. Other profiles
  // keep their existing records beside the user directory.
  const bool listing = parent == "user-listings" || parent.ends_with("/user-listings") ||
                       parent.ends_with("\\user-listings");
  const std::string_view data = listing ? user_dir : parent;
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &now);
#else
  gmtime_r(&now, &utc);
#endif
  return fmt::format("{}/Online/Records/{:04}{:02}{:02}-{:02}{:02}{:02}-{}.omr",
                     data, utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                     utc.tm_hour, utc.tm_min, utc.tm_sec, SafeRoom(room));
}

std::string ForMatchEndingNow(std::string_view room)
{
  const bool standalone = EnvVar("YOUGAME_STDIO") != "1";
  if (standalone && !s_standalone_path.empty())
  {
    // A session with no record never reached Save.
    s_reserved.Close();
    File::Delete(s_standalone_path);
    s_standalone_path.clear();
  }
  if (standalone && !YouGame::CanRecord())
    return {};
  const std::string path =
      DefaultPath(File::GetUserPath(D_USER_IDX), room, std::time(nullptr));
  std::error_code error;
  std::filesystem::create_directories(StringToPath(path).parent_path(), error);
  if (error)
  {
    WARN_LOG_FMT(ROLLBACK, "omc: the records folder for {} could not be made ({} {}: {})", path,
                 error.category().name(), error.value(), error.message());
    return {};
  }
  if (!standalone)
    return path;

  // Two copies may finish in the same second. Reserve the OMR before Live writes its
  // sidecar. A previous no-local-copy upload may have left just the sidecar.
  for (int n = 0; n <= 99; ++n)
  {
    const std::string candidate =
        n == 0 ? path : fmt::format("{}-{}.omr", path.substr(0, path.size() - 4), n);
    if (!s_reserved.Open(candidate, "wbx"))
    {
      const int err = errno;
      if (err != EEXIST && !File::Exists(candidate))
      {
        WARN_LOG_FMT(ROLLBACK, "omc: could not reserve {} (errno {}: {})", candidate, err,
                     Common::StrerrorString(err));
        break;
      }
      continue;
    }
    if (!File::Exists(candidate + ".receipt"))
    {
      s_standalone_path = candidate;
      return candidate;
    }
    s_reserved.Close();
    File::Delete(candidate);
  }
  return {};
}

bool Save(const omc_record* record, const std::string& path)
{
  const bool standalone = !s_standalone_path.empty() && path == s_standalone_path;
  File::IOFile file;
  if (standalone)
  {
    s_standalone_path.clear();
    file = std::move(s_reserved);
    if (!YouGame::CanRecord() || !File::GetSize(path + ".receipt"))
    {
      file.Close();
      File::Delete(path);
      return false;
    }
  }
  u8* bytes = nullptr;
  size_t size = 0;
  if (!record || omc_record_save(record, &bytes, &size) != 0)
  {
    if (standalone)
    {
      file.Close();
      File::Delete(path);
    }
    return false;
  }
  std::shared_ptr<u8> owned(bytes, omc_free);
  if ((!standalone && !file.Open(path, "wb")) || !file.WriteBytes(bytes, size) || !file.Close())
  {
    const int err = errno;
    ERROR_LOG_FMT(ROLLBACK, "omc: could not save {} (errno {}: {})", path, err,
                  Common::StrerrorString(err));
    return false;
  }
  if (standalone)
    YouGame::RecordSaved(PathToFileName(path), std::move(owned), size);
  return true;
}

omc_record* Load(const std::string& path)
{
  std::string bytes;
  if (!File::ReadFileToString(path, bytes) || bytes.empty())
    return nullptr;
  return omc_record_load(bytes.data(), bytes.size());
}

std::optional<std::string> TakeReplayArgument(std::vector<char*>* args, std::string* error)
{
  std::optional<std::string> file;
  for (size_t i = 1; i < args->size();)
  {
    const std::string_view arg((*args)[i]);
    if (arg == "--")
      break;
    const bool joined = arg.starts_with(OPTION) && arg.size() > OPTION.size() &&
                        arg[OPTION.size()] == '=';
    if (arg != OPTION && !joined)
    {
      ++i;
      continue;
    }
    if (file)
    {
      *error = "--omc-replay is given twice";
      return std::nullopt;
    }
    const bool separate = !joined && i + 1 < args->size() && (*args)[i + 1][0] != '\0' &&
                          (*args)[i + 1][0] != '-';
    if (joined ? arg.size() == OPTION.size() + 1 : !separate)
    {
      *error = "--omc-replay needs a match record (.omr)";
      return std::nullopt;
    }
    file = joined ? std::string(arg.substr(OPTION.size() + 1)) : std::string((*args)[i + 1]);
    args->erase(args->begin() + i, args->begin() + i + (joined ? 1 : 2));
  }
  return file.value_or(std::string());
}

std::optional<std::string> PrepareReplay(const std::string& record, std::string* error)
{
  omc_record* const loaded = Load(record);
  if (!loaded)
  {
    *error = fmt::format("--omc-replay: {} is no match record", record);
    return std::nullopt;
  }
  omc_record_free(loaded);
  const std::string folder = File::CreateTempDir();
  const std::string menus = folder + "/menus.txt";
  if (folder.empty() || !File::WriteStringToFile(menus, REPLAY_MENUS))
  {
    *error = "--omc-replay: no temporary folder for the replay";
    return std::nullopt;
  }
  UseReplay(record, folder + "/result.omr");
  // The kit's settings (Tools/orca/omc/adapter.ps1): a session, the Project+ launcher's profile
  // unless the launch names one, and the menus scripted. In real time unless YG_THROTTLE says not.
  PutEnv("ORCA_SESSION", "1");
  PutEnv("ORCA_PROFILE", "PPLUS321", false);
  PutEnv("YG_INPUT", menus);
  PutEnv("YG_THROTTLE", "1", false);
  // No network: none of the app's bridges, rooms or product replays.
  for (const char* name : {"YOUGAME_STDIO", "YOUGAME_BRIDGE", "YOUGAME_TOKEN", "ORCA_REPLAY_SOURCE",
                           "ORCA_TEST_DEV_GAME", "ORCA_TEST_COMMANDS"})
  {
    PutEnv(name, "");
  }
  return folder;
}
}  // namespace Omc::Records
