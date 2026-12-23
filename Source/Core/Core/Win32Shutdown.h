// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <thread>
#include <windows.h>

namespace Core
{
// DXGI can synchronously message the render window while the emulation or GPU thread
// releases the swap chain. Answer sends without dequeuing input or commands during teardown.
inline void JoinWithSentMessages(std::thread& thread)
{
  const HANDLE handle = thread.native_handle();
  while (MsgWaitForMultipleObjectsEx(1, &handle, INFINITE, QS_SENDMESSAGE,
                                     MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0 + 1)
  {
    MSG msg;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
  }
  thread.join();
}
}  // namespace Core
