// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca::PrioritizeThread (Profile.h): raises the priority of the threads on the input path. Kept
// out of Profile.cpp so the platform headers stay out of there.

#include "Core/Orca/Profile.h"

#if defined(_WIN32)
#include <windows.h>
#include <processthreadsapi.h>
#elif defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#endif

#if defined(__APPLE__) && defined(ORCA_DIAG_ENV_OVERRIDE)
#include <cstdio>
#include "Common/OrcaPresentDiag.h"
#endif
#include "Common/Logging/Log.h"
#include "Core/Orca/InteractiveGame.h"

namespace Orca
{
namespace
{
[[maybe_unused]] const char* Name(LatencyThread thread)
{
  switch (thread)
  {
  case LatencyThread::Cpu:
    return "CPU";
  case LatencyThread::Room:
    return "room";
  case LatencyThread::Controllers:
    return "controller stream";
  }
  return "?";
}

#if defined(__APPLE__) && defined(ORCA_DIAG_ENV_OVERRIDE)
void ReportQos(LatencyThread thread, const char* result, const char* reason, int error = 0)
{
  const bool interactive = qos_class_self() == QOS_CLASS_USER_INTERACTIVE;
  auto& state = thread == LatencyThread::Cpu  ? PresentDiag::cpu_qos :
                thread == LatencyThread::Room ? PresentDiag::room_qos :
                                                PresentDiag::controller_qos;
  state = interactive;
  std::fprintf(stderr, "omc qos diagnostic: thread=%s %s reason=%s session=%d interactive=%d "
                       "error=%d\n",
               Name(thread), result, reason, SessionActive(), interactive, error);
}
#endif

}  // namespace

void PrioritizeThread(LatencyThread thread)
{
  const char* reason = SkipThreadPriority(thread);
  if (reason)
  {
#if defined(__APPLE__) && defined(ORCA_DIAG_ENV_OVERRIDE)
    ReportQos(thread, "skipped", reason);
#endif
    return;
  }
#if defined(_WIN32)
  // The CPU thread runs flat out, so one notch up; the network threads mostly wait and should wake
  // at once. EcoQoS is also turned off per thread: Orca's window is a child of the app's, so
  // Windows never treats Orca as the foreground process.
  const bool ok = SetThreadPriority(GetCurrentThread(), thread == LatencyThread::Cpu ?
                                                            THREAD_PRIORITY_ABOVE_NORMAL :
                                                            THREAD_PRIORITY_HIGHEST) != 0;
  THREAD_POWER_THROTTLING_STATE throttling{};
  throttling.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
  throttling.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
  throttling.StateMask = 0;
  SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &throttling, sizeof(throttling));
  NOTICE_LOG_FMT(CORE, "Orca: {} thread at raised priority{}", Name(thread),
                 ok ? "" : " (refused)");
#elif defined(__APPLE__)
  const int error = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  const bool ok = error == 0;
#ifdef ORCA_DIAG_ENV_OVERRIDE
  ReportQos(thread, ok ? "applied" : "refused", "user-interactive", error);
#endif
  NOTICE_LOG_FMT(CORE, "Orca: {} thread at interactive QoS{}", Name(thread),
                 ok ? "" : " (refused)");
#endif
}
}  // namespace Orca
