// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BootAudit.h"

#include <chrono>
#include <filesystem>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/resource.h>
#include <sys/stat.h>
#endif
#ifdef __APPLE__
#include <pthread.h>
#include <pthread/qos.h>
#endif
#ifdef __linux__
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <fmt/format.h>
#include <xxh3.h>

#include "Common/CommonFuncs.h"
#include "Common/FileUtil.h"
#include "Common/IniFile.h"
#include "Common/Logging/Log.h"
#include "Common/Logging/LogManager.h"
#include "Common/StringUtil.h"
#include "Common/Thread.h"
#include "Common/Version.h"
#include "Core/Core.h"
#include "Core/Omc/YouGameMatch.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/Session/Online.h"
#include "Core/Orca/Status.h"

namespace Orca::BootAudit
{
namespace
{
std::optional<CacheRecord> Load(const std::string& path)
{
  // A local cache is only a hint, and must be cheap to reject even when damaged.
  if (!File::IsFile(path) || File::GetSize(path) > 16384)
    return std::nullopt;
  Common::IniFile ini;
  if (!ini.Load(path))
    return std::nullopt;
  const auto* section = ini.GetSection("Verified");
  CacheRecord record;
  int version = 0;
  if (!section || !section->Get("Version", &version) || version != 1 ||
      !section->Get("Path", &record.identity.path) ||
      !section->Get("Size", &record.identity.size) ||
      !section->Get("Modified", &record.identity.modified) ||
      !section->Get("Changed", &record.identity.changed) ||
      !section->Get("Volume", &record.identity.volume) ||
      !section->Get("FileId", &record.identity.file_id) ||
      !section->Get("Hash", &record.verified_hash) || !section->Get("Engine", &record.engine))
  {
    return std::nullopt;
  }
  return record;
}

void Save(const std::string& path, const Identity& identity, const std::string& hash)
{
  if (!File::CreateFullPath(path))
    return;
  Common::IniFile ini;
  auto* section = ini.GetOrCreateSection("Verified");
  section->Set("Version", 1);
  section->Set("Path", identity.path);
  section->Set("Size", identity.size);
  section->Set("Modified", identity.modified);
  section->Set("Changed", identity.changed);
  section->Set("Volume", identity.volume);
  section->Set("FileId", identity.file_id);
  section->Set("Hash", hash);
  section->Set("Engine", Common::GetScmRevGitStr());
  ini.Save(path);
}

void Drop(const std::string& path)
{
  if (File::Exists(path))
    File::Delete(path);
}
}  // namespace

std::optional<Identity> Identify(const std::string& path, std::string* reason)
{
  if (reason)
    reason->clear();
  const auto fail = [reason](std::string why) -> std::optional<Identity> {
    if (reason)
      *reason = std::move(why);
    return std::nullopt;
  };
  std::error_code ec;
#ifdef _WIN32
  // Not canonical() on Windows: its GetFinalPathNameByHandleW(FILE_NAME_NORMALIZED |
  // VOLUME_NAME_DOS) is refused inside the app's AppContainer even though the file itself opens
  // and reads (11-01, P+'s launcher). The identity is the volume serial and file id read below,
  // which another name for the same file can't change; the path is only recorded beside it.
  const auto canonical = std::filesystem::absolute(StringToPath(path), ec).lexically_normal();
  if (ec)
    return fail("file status failed: " + ec.message());
#else
  const auto canonical = std::filesystem::canonical(StringToPath(path), ec);
  if (ec)
    return fail(ec == std::errc::no_such_file_or_directory ? "missing" :
                "file status failed: " + ec.message());
#endif
  const auto status = std::filesystem::status(canonical, ec);
  if (status.type() == std::filesystem::file_type::not_found)
    return fail("missing");
  if (ec)
    return fail("file status failed: " + ec.message());
  if (!std::filesystem::is_regular_file(status))
    return fail("not a regular file");
  Identity identity;
  identity.path = PathToString(canonical);
#ifdef _WIN32
  const HANDLE file = CreateFileW(canonical.c_str(), FILE_READ_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE)
  {
    const DWORD code = GetLastError();
    return fail(fmt::format("open failed: {} (error {})",
                           StripWhitespace(Common::GetWin32ErrorString(code)), code));
  }
  FILE_BASIC_INFO basic{};
  FILE_STANDARD_INFO standard{};
  FILE_ID_INFO id{};
  const bool ok =
      GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic)) &&
      GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard)) &&
      GetFileInformationByHandleEx(file, FileIdInfo, &id, sizeof(id));
  const DWORD code = ok ? ERROR_SUCCESS : GetLastError();
  CloseHandle(file);
  if (!ok)
    return fail(fmt::format("file status failed: {} (error {})",
                           StripWhitespace(Common::GetWin32ErrorString(code)), code));
  if (standard.Directory || standard.EndOfFile.QuadPart < 0)
    return fail("not a regular file");
  identity.size = static_cast<u64>(standard.EndOfFile.QuadPart);
  identity.modified = fmt::format("{}", basic.LastWriteTime.QuadPart);
  identity.changed = fmt::format("{}", basic.ChangeTime.QuadPart);
  identity.volume = id.VolumeSerialNumber;
  for (const auto byte : id.FileId.Identifier)
    identity.file_id += fmt::format("{:02x}", byte);
#else
  struct stat info{};
  if (stat(identity.path.c_str(), &info) != 0)
    return fail("file status failed: " + Common::LastStrerrorString());
  if (!S_ISREG(info.st_mode) || info.st_size < 0)
    return fail("not a regular file");
  identity.size = static_cast<u64>(info.st_size);
#ifdef __APPLE__
  const auto modified = info.st_mtimespec;
  const auto changed = info.st_ctimespec;
#else
  const auto modified = info.st_mtim;
  const auto changed = info.st_ctim;
#endif
  identity.modified = fmt::format("{}:{}", modified.tv_sec, modified.tv_nsec);
  identity.changed = fmt::format("{}:{}", changed.tv_sec, changed.tv_nsec);
  identity.volume = static_cast<u64>(info.st_dev);
  identity.file_id = fmt::format("{}", info.st_ino);
#endif
  return identity;
}

bool CacheRecord::Matches(const Identity& current, std::string_view expected) const
{
  return identity == current && !expected.empty() && verified_hash == expected &&
         engine == Common::GetScmRevGitStr();
}

Audit::Audit(std::vector<FileToVerify> files, std::string cache_dir, Hasher hasher)
    : m_files(std::move(files)),
      m_hasher(hasher ? std::move(hasher) :
                        [](const std::string& path, const std::atomic<bool>& stop) {
                          std::string reason;
                          auto hash = HashFile(path, &stop, &reason);
                          return HashResult{std::move(hash), std::move(reason)};
                        })
{
  for (const auto& file : m_files)
  {
    std::string reason;
    auto identity = Identify(file.path, &reason);
    m_identity_errors.push_back(std::move(reason));
    const std::string key = (identity ? identity->path : file.path) + '\n' + file.expected;
    const std::string record =
        cache_dir + "/" + fmt::format("{:016x}.ini", XXH3_64bits(key.data(), key.size()));
    const auto cached = identity ? Load(record) : std::nullopt;
    m_cache_hit &= cached && cached->Matches(*identity, file.expected) &&
                   (!file.expected_size || identity->size == *file.expected_size);
    m_identities.push_back(std::move(identity));
    m_records.push_back(record);
  }
  m_worker = std::thread([this] { Run(); });
}

std::shared_ptr<Audit> Audit::Start(std::vector<FileToVerify> files, std::string cache_dir,
                                   Hasher hasher)
{
  return std::shared_ptr<Audit>(
      new Audit(std::move(files), std::move(cache_dir), std::move(hasher)));
}

Audit::~Audit()
{
  Cancel();
  m_worker.join();
}

namespace
{
// A cache hit boots at once and hashes behind the running game, so this read must not take CPU or
// disk time from emulation (players heard the music stutter while a 1.2 GB SD image was read).
// A miss is waited on before boot and keeps normal priority.
void EnterBackgroundMode()
{
#if defined(_WIN32)
  // Lowers this thread's CPU, I/O and memory priority together.
  SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
#elif defined(__APPLE__)
  // Below the game in CPU and disk priority. The background band under this (PRIO_DARWIN_BG)
  // throttles the reads themselves for minutes on an external drive. setiopolicy_np as well
  // would undo the class.
  pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#elif defined(__linux__)
  const auto tid = static_cast<int>(syscall(SYS_gettid));
  setpriority(PRIO_PROCESS, static_cast<id_t>(tid), 19);
  // IOPRIO_CLASS_IDLE for this thread (IOPRIO_WHO_PROCESS takes a thread id).
  constexpr int IOPRIO_WHO_PROCESS = 1, IOPRIO_CLASS_IDLE = 3, IOPRIO_CLASS_SHIFT = 13;
  syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, tid, IOPRIO_CLASS_IDLE << IOPRIO_CLASS_SHIFT);
#endif
}
}  // namespace

void Audit::Run()
{
  Common::SetCurrentThreadName("Orca boot audit");
  if (m_cache_hit)
    EnterBackgroundMode();
  m_started = std::chrono::steady_clock::now();
  for (std::size_t i = 0; i < m_files.size(); ++i)
  {
    if (m_stop.load(std::memory_order_relaxed))
    {
      Complete(false);
      return;
    }
    const auto& file = m_files[i];
    if (!m_identities[i])
    {
      Complete(false, file.refusal + " (" + m_identity_errors[i] + ")", i);
      return;
    }
    if (file.expected_size && m_identities[i]->size != *file.expected_size)
    {
      Complete(false, fmt::format("{} (size differs: actual {} bytes, expected {} bytes)",
                                  file.refusal, m_identities[i]->size, *file.expected_size), i);
      return;
    }
    const HashResult result = m_hasher(file.path, m_stop);
    const auto after = Identify(file.path);
    // A file replaced or edited during verification invalidates the record and ends online play.
    std::string reason;
    if (after != m_identities[i])
      reason = "changed while being verified";
    else if (!result.reason.empty())
      reason = result.reason;
    else if (result.hash.empty())
      reason = "hash failed";
    else if (result.hash != file.expected)
      reason = fmt::format("hash differs: actual {}, expected {}", result.hash.substr(0, 8),
                           file.expected.substr(0, 8));
    if (!reason.empty())
    {
      Complete(false, file.refusal + " (" + reason + ")", i);
      return;
    }
  }
  Complete(true);
}

void Audit::Complete(bool passed, std::string error, std::optional<std::size_t> failed)
{
  std::function<void()> failure;
  {
    std::lock_guard lock(m_mutex);
    // Publish cache changes only after the entire audit, serialized with Cancel. In particular,
    // cancelling the SD read must leave the launcher's record unchanged too.
    if (m_stop.load(std::memory_order_relaxed))
    {
      passed = false;
      error.clear();
    }
    else if (passed)
    {
      for (std::size_t i = 0; i < m_files.size(); ++i)
      {
        if (m_identities[i])
          Save(m_records[i], *m_identities[i], m_files[i].expected);
      }
    }
    else if (failed)
    {
      Drop(m_records[*failed]);
    }
    m_error = std::move(error);
    m_passed = passed;
    m_finished = true;
    failure = TakeFailureLocked();
  }
  m_done.notify_all();
  // Like BootPhase, this line reaches the normal listeners even with BOOT off.
  if (auto* const logs = Common::Log::LogManager::GetInstance())
  {
    const std::string line = fmt::format(
        "orca boot audit {} in {} ms ({})", passed ? "passed" : "did not pass",
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                              m_started)
            .count(),
        m_cache_hit ? "cache hit, background" : "cache miss, before boot");
    logs->LogWithFullPath(Common::Log::LogLevel::LNOTICE, Common::Log::LogType::BOOT,
                          "Orca/BootAudit.cpp", 0, line.c_str());
  }
  if (failure)
    failure();
}

bool Audit::OnlineAllowed() const
{
  // Finished publishes the immutable verdict. Never wait for a cache write on the game thread.
  return !m_stop && (Finished() ? m_passed : m_cache_hit);
}

std::function<void()> Audit::TakeFailureLocked()
{
  if (m_finished && !m_match_active && !m_error.empty())
    return std::exchange(m_failure, {});
  return {};
}

void Audit::SetMatchActive(bool active)
{
  if (m_match_active == active || (Finished() && m_passed))
    return;
  std::function<void()> failure;
  {
    std::lock_guard lock(m_mutex);
    // A later start cannot postpone a failure, even before the host dispatches it.
    if (active && !OnlineAllowed())
      return;
    m_match_active = active;
    failure = TakeFailureLocked();
  }
  if (failure)
    failure();
}

bool Audit::Wait(const std::atomic<bool>* stop)
{
  std::unique_lock lock(m_mutex);
  if (stop)
  {
    // A watch worker can be destroyed independently of the session's audit.
    while (!m_finished && !stop->load(std::memory_order_relaxed))
      m_done.wait_for(lock, std::chrono::milliseconds(10));
    if (stop->load(std::memory_order_relaxed))
      return false;
  }
  else
  {
    m_done.wait(lock, [this] { return m_finished.load(); });
  }
  return m_passed;
}

void Audit::Cancel()
{
  std::lock_guard lock(m_mutex);
  if (!m_finished)
    m_stop.store(true, std::memory_order_relaxed);
}

std::string Audit::Error() const
{
  std::lock_guard lock(m_mutex);
  return m_error;
}

void Audit::ReportFailure()
{
  std::string error;
  {
    std::lock_guard lock(m_mutex);
    if (!m_finished || m_passed || m_error.empty() || m_reported || m_match_active)
      return;
    m_reported = true;
    error = m_error;
  }
  Status::Error("profile", error);
}

void Audit::OnFailure(std::function<void()> handler)
{
  std::function<void()> failure;
  {
    std::lock_guard lock(m_mutex);
    m_failure = std::move(handler);
    failure = TakeFailureLocked();
  }
  if (failure)
    failure();
}

bool Audit::Finished() const
{
  return m_finished.load(std::memory_order_acquire);
}

std::shared_ptr<Audit> SessionAudit()
{
  const Profile* profile = ActiveProfile();
  return profile ? profile->boot_audit : nullptr;
}

bool WaitForOnline(const std::shared_ptr<Audit>& audit, const std::atomic<bool>* stop)
{
  if (!audit || (audit->CacheHit() ? audit->OnlineAllowed() : audit->Wait(stop)))
    return !stop || !stop->load(std::memory_order_relaxed);
  audit->ReportFailure();
  return false;
}

void CancelSession()
{
  if (const auto audit = SessionAudit())
  {
    audit->Cancel();
    audit->ReportFailure();
  }
}

void WatchSession(const std::shared_ptr<Audit>& audit)
{
  const std::weak_ptr<Audit> weak = audit;
  audit->OnFailure([weak] {
    Core::QueueHostJob(
        [weak](Core::System& system) {
          const auto failed = weak.lock();
          const Profile* active = ActiveProfile();
          if (failed && active && active->boot_audit == failed)
          {
            // The finder outlives emulation. Leave also cancels an idle search. The classic
            // transport stays owned by the CPU until normal teardown flushes its reports.
            if (Omc::YouGame::Started())
              Omc::YouGame::Leave("boot audit failed");
            Online::LeaveNow();
            failed->ReportFailure();
            Core::Stop(system);
          }
        },
        true);
  });
}
}  // namespace Orca::BootAudit
