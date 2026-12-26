// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <mutex>
#include <thread>

#include <gtest/gtest.h>

#include "Common/ScopeGuard.h"
#include "Core/Win32Shutdown.h"
#include "DolphinNoGUI/Win32Resize.h"

namespace
{
struct Window
{
  bool IsRunning() const { return running; }
  bool running = true;
  int sizes = 0;

  struct Presenter
  {
    std::mutex swap_mutex;
    int resizes = 0;
    void ResizeSurface()
    {
      // A blocking lock here would deadlock the test on regression.
      std::unique_lock lock(swap_mutex, std::try_to_lock);
      EXPECT_TRUE(lock.owns_lock());
      ++resizes;
    }
  };
  Presenter presenter;

  // Even a null check races a concurrent reset of the real owning pointer.
  struct PresenterRef
  {
    Presenter* ptr;
    mutable int reads = 0;
    explicit operator bool() const
    {
      ++reads;
      return ptr != nullptr;
    }
    Presenter* operator->() const { return ptr; }
  };
  PresenterRef ref{&presenter};
};

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
  auto* window = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_SIZE && window)
  {
    ++window->sizes;
    ResizeWin32Surface(window, window->ref);
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

TEST(Win32Shutdown, JoinAnswersSentResizesWithoutTouchingPresenterOrDrainingPosts)
{
  WNDCLASSW wc{};
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"OrcaShutdownTest";
  wc.lpfnWndProc = WindowProc;
  ASSERT_NE(RegisterClassW(&wc), 0);
  const Common::ScopeGuard unregister([&] { UnregisterClassW(wc.lpszClassName, wc.hInstance); });
  Window window;
  const HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                    wc.hInstance, nullptr);
  ASSERT_NE(hwnd, nullptr);
  const Common::ScopeGuard destroy([&] { DestroyWindow(hwnd); });
  SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&window));

  WINDOWPOS pos{hwnd, nullptr, 0, 0, 640, 360, SWP_NOZORDER | SWP_NOMOVE};
  for (const UINT msg : {WM_SIZE, WM_WINDOWPOSCHANGED})
  {
    SCOPED_TRACE(msg);
    const LPARAM param = msg == WM_SIZE ? MAKELPARAM(640, 360) : reinterpret_cast<LPARAM>(&pos);
    // Verify both routes actually produce a resize while the loop runs.
    window.running = true;
    window.sizes = window.presenter.resizes = window.ref.reads = 0;
    SendMessageW(hwnd, msg, SIZE_RESTORED, param);
    ASSERT_EQ(window.sizes, 1);
    ASSERT_EQ(window.presenter.resizes, 1);
    ASSERT_EQ(window.ref.reads, 1);

    window.running = false;
    ASSERT_TRUE(PostMessageW(hwnd, WM_APP, 0, 0));
    bool delivered = false;
    std::thread sender([&] {
      std::lock_guard lock(window.presenter.swap_mutex);
      DWORD_PTR result;
      delivered =
          SendMessageTimeoutW(hwnd, msg, SIZE_RESTORED, param, SMTO_BLOCK, 3000, &result) != 0;
    });
    Core::JoinWithSentMessages(sender);
    EXPECT_TRUE(delivered);
    EXPECT_EQ(window.sizes, 2);
    EXPECT_EQ(window.presenter.resizes, 1);
    EXPECT_EQ(window.ref.reads, 1);
    MSG queued{};
    EXPECT_TRUE(PeekMessageW(&queued, hwnd, WM_APP, WM_APP, PM_REMOVE));
  }
}
}  // namespace
