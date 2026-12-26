// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The match library (Externals/omc) saves every session's records. Without OMC_DATA_DIR they go to
// the folder of this computer's player, beside their real matches. Every program of ours that uses
// the library for a test or a simulation includes this header in one of its files. That is enough:
// before main() the program gets a fresh temporary folder of its own, or it stops there with an
// error. The folder goes away when the program ends normally.
//
// Call RequireOwnRecordFolder() before the first session too: a test may have changed the variable.
// UnitTestsMain.cpp does so before each test.

#pragma once

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>
#include <system_error>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

// The library's own rule for the folder (Externals/omc/src/evidence.h, not a public header).
// No `configured` means the player's folder. Not 0: no folder at all.
extern "C" int omc_data_root(char out[512], const char* configured);

namespace Omc::Test
{
constexpr int NO_OWN_RECORD_FOLDER = 86;

// Why sessions must not start with OMC_DATA_DIR set to `configured`, or nothing when they may.
inline std::string WhyNotThisRecordFolder(const char* configured)
{
  namespace fs = std::filesystem;
  if (!configured || !*configured)
    return "OMC_DATA_DIR isn't set, so records would go to the player's own folder";
  char chosen[512], players[512];
  if (omc_data_root(chosen, configured))
    return "the library can't use OMC_DATA_DIR";
  if (!fs::path(chosen).is_absolute())
    return "OMC_DATA_DIR isn't an absolute path";
  if (omc_data_root(players, nullptr))
    return {};  // This computer has no such folder.
  // Links and ".." count as the folder they lead to, and so does every folder inside it.
  std::error_code error;
  const fs::path ours = fs::weakly_canonical(chosen, error);
  if (error)
    return "OMC_DATA_DIR can't be read";
  const fs::path theirs = fs::weakly_canonical(players, error);
  if (error)
    return "the player's own record folder can't be told apart";
  for (fs::path at = ours;; at = at.parent_path())
  {
    if (at == theirs || fs::equivalent(at, theirs, error))
      return "OMC_DATA_DIR is the player's own record folder";
    if (at == at.parent_path())
      return {};
  }
}

inline void RequireOwnRecordFolder()
{
  const std::string why = WhyNotThisRecordFolder(std::getenv("OMC_DATA_DIR"));
  if (why.empty())
    return;
  std::fprintf(stderr, "Stopped before any match session: %s.\n", why.c_str());
  std::fflush(stderr);
  std::_Exit(NO_OWN_RECORD_FOLDER);
}

class OwnRecordFolder
{
public:
  OwnRecordFolder() : m_process(Process())
  {
    namespace fs = std::filesystem;
    std::error_code error;
    const fs::path temp = fs::temp_directory_path(error);
    std::random_device random;
    for (int i = 0; !error && m_path.empty() && i < 8; ++i)
    {
      const fs::path path = temp / ("omc-test-records-" + std::to_string(m_process) + "-" +
                                    std::to_string(random()));
      if (fs::create_directory(path, error))  // false for a folder that was already there
        m_path = path;
    }
    // Empty after a failure: a folder that came with the environment isn't ours either.
    Set(m_path.string());
    RequireOwnRecordFolder();
  }
  ~OwnRecordFolder()
  {
    // A forked death test shares its parent's folder and leaves it alone.
    std::error_code error;
    if (!m_path.empty() && Process() == m_process)
      std::filesystem::remove_all(m_path, error);
  }
  OwnRecordFolder(const OwnRecordFolder&) = delete;
  OwnRecordFolder& operator=(const OwnRecordFolder&) = delete;

  const std::filesystem::path& Path() const { return m_path; }

  static void Set(const std::string& value)
  {
#ifdef _WIN32
    _putenv_s("OMC_DATA_DIR", value.c_str());
#else
    setenv("OMC_DATA_DIR", value.c_str(), 1);
#endif
  }

private:
  static int Process()
  {
#ifdef _WIN32
    return _getpid();
#else
    return static_cast<int>(getpid());
#endif
  }

  std::filesystem::path m_path;
  int m_process;
};

inline const OwnRecordFolder own_record_folder;
}  // namespace Omc::Test
