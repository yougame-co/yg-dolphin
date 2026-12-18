// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/Reboot.h"

#include <atomic>
#include <cstdlib>
#include <mutex>
#include <utility>

#include "Common/Logging/Log.h"

namespace Orca::Reboot
{
namespace
{
std::atomic<bool> s_supported{false};
std::mutex s_mutex;
std::optional<Request> s_request;
std::string s_first_boot;
std::function<void()> s_stopper;
}  // namespace

void SetSupported(bool supported)
{
  s_supported.store(supported);
}

bool Supported()
{
  return s_supported.load();
}

void SetStopper(std::function<void()> stopper)
{
  std::lock_guard lock(s_mutex);
  s_stopper = std::move(stopper);
}

void SetFirstBoot(std::string path)
{
  std::lock_guard lock(s_mutex);
  s_first_boot = std::move(path);
}

std::string FirstBoot()
{
  std::lock_guard lock(s_mutex);
  return s_first_boot;
}

bool Ask(Request request)
{
  if (!Supported() || request.path.empty())
    return false;
  std::function<void()> stopper;
  {
    std::lock_guard lock(s_mutex);
    if (s_request)
      return false;
    NOTICE_LOG_FMT(CORE, "Orca: boot again ({}): {}", request.reason, request.path);
    s_request = std::move(request);
    stopper = s_stopper;
  }
  if (stopper)
    stopper();
  return true;
}

std::optional<Request> Take()
{
  std::lock_guard lock(s_mutex);
  return std::exchange(s_request, std::nullopt);
}

bool Pending()
{
  std::lock_guard lock(s_mutex);
  return s_request.has_value();
}

void SetEnv(const std::string& name, const std::string& value)
{
#ifdef _WIN32
  // An empty value removes the variable on Windows.
  _putenv_s(name.c_str(), value.c_str());
#else
  if (value.empty())
    unsetenv(name.c_str());
  else
    setenv(name.c_str(), value.c_str(), 1);
#endif
}
}  // namespace Orca::Reboot
