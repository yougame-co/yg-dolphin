// Copyright 2018 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "Common/Flag.h"
#include "Common/WindowSystemInfo.h"
#include "Core/Orca/Bridge.h"
#include "DolphinNoGUI/Embed.h"

class Platform
{
public:
  virtual ~Platform();

  bool IsRunning() const { return m_running.IsSet(); }
  bool IsWindowFocused() const { return m_window_focus; }
  bool IsWindowFullscreen() const { return m_window_fullscreen; }

  virtual bool Init();
  virtual void SetTitle(const std::string& title);
  virtual void MainLoop() = 0;

  virtual WindowSystemInfo GetWindowSystemInfo() const = 0;

  // Requests a window title from any thread; the main loop applies it.
  void ShowTitle(const std::string& title);

  // Safe from SIGINT/SIGTERM, including during platform teardown.
  static void RequestShutdown();

  // Request an immediate shutdown.
  void Stop();
  // Booting again in the same window (Orca/Reboot.h): MainLoop runs once more after a Stop. The
  // page's menu counts as closed for the new run (InputCommon/MenuClick.h).
  void Restart();

  // Orca netplay (Netplay.h): `pass` runs on every main-loop pass, before the game boots and while
  // it runs; `command` sees each app command first and returns true when it took it. Main thread.
  void SetNetplayHooks(std::function<void()> pass,
                       std::function<bool(const std::string&)> command);

  // Embed mode (Embed.h): draw inside the parent window. Call before Init.
  void SetEmbed(const Embed::Options& options);
  bool IsEmbedded() const { return m_embed.enabled && !m_embed_fallback; }
  // Tests: accept embed commands on stdin without embedding (ORCA_TEST_COMMANDS=1).
  void EnableTestCommands() { m_test_commands = true; }
  // Test commands in mod mode: `orca caps` goes out from the main loop once the caps are settled.
  void RequestTestCaps() { m_test_caps_pending = true; }
  // Called when the first frame is presented; "ready" is sent on the next main loop pass.
  void NotifyFirstFrame(int width, int height, double fps);
  // Hides the view and drops focus once the main loop ends, while emulation stops.
  void EmbedTeardown();

  static std::unique_ptr<Platform> CreateHeadlessPlatform();
#ifdef HAVE_X11
  static std::unique_ptr<Platform> CreateX11Platform();
#endif

#ifdef __linux__
  static std::unique_ptr<Platform> CreateFBDevPlatform();
#endif

#ifdef _WIN32
  static std::unique_ptr<Platform> CreateWin32Platform();
#endif

#ifdef __APPLE__
  static std::unique_ptr<Platform> CreateMacOSPlatform();

  // Orca.app: native dialogs shown before the game window opens. ChooseFileMacOS returns nullopt
  // if the player cancels.
  static std::optional<std::string> ChooseFileMacOS(const std::string& message);
  static void ShowErrorMacOS(const std::string& title, const std::string& message);
#endif

protected:
  void UpdateRunningFlag();
  // On the main loop's thread: runs commands read from stdin and sends "ready" once.
  void ProcessEmbedCommands();
  void StopFromApp();
  // Ends a solo pause when drop-in needs the game running (a friend arriving, an invite, a join or
  // leave) and tells the app "state running".
  void EndSoloPauseForDropIn();
  // During a solo pause, every 2 s: watches this game's room as a boundary would
  // (Rollback::OnlineMatch::WatchRoomWhilePaused), so a room lost while paused opens again.
  void WatchRoomWhilePaused();
  // Per-platform handlers for the window commands. The rect is relative to the parent; its units
  // depend on the OS (see ORCA.md, "Embedding").
  // Main/window thread only. Fallback retains the protocol while using a standalone window.
  void EmbedSucceeded();
  bool EmbedResultDecided() const { return m_embed_result.Decided(); }
  void EmbedFallback(std::string_view reason);
  // Queried only with ORCA_EMBED_TRACE=1; each backend reads only our own window.
  virtual std::optional<Embed::WindowBounds> EmbedGetBounds() const { return std::nullopt; }
  void TraceEmbedRect(const Embed::Rect& requested) const;
  virtual void EmbedSetRect(const Embed::Rect& rect) {}
  virtual void EmbedSetVisible(bool visible) {}
  virtual void EmbedSetFocus(bool focus) {}
  // Test only (`test click`, Embed::ParseTestLine): posts the click's press and release to Orca's
  // own window as the system's button messages, which its message loop then takes as a real
  // click's (InputCommon/MenuClick.h TestClick). False: no window a click could land on (none yet,
  // hidden, or a platform without the injection), and the line answers "unsupported test click".
  virtual bool InjectTestClick(const InputCommon::MenuClick::TestClick& click) { return false; }
  // Shows the view only when the app said "show" and the rect is big enough.
  void ApplyEmbedVisible();
  // The page's menu over the game (`menu on|off`, InputCommon/MenuClick.h): while it is open a
  // mouse press on the picture only closes it. Logs a change.
  void SetEmbedMenu(bool open);
  // Tells the presenter where to lay out the picture: the `view` box relative to the window
  // (`rect`), or the whole window when there is no view.
  void ApplyEmbedView();
  // Applies the newest requested title on the main loop's thread. In a session it also refreshes
  // the title (at most every 250 ms) to follow the room status.
  void UpdateTitle();

  Common::Flag m_running{true};
  inline static std::atomic<bool> s_shutdown_requested{false};
  Common::Flag m_tried_graceful_shutdown{false};
  // How long a game has to turn itself off after the power button, and until when. Main thread.
  static constexpr std::chrono::seconds POWER_OFF_WAIT{5};
  std::optional<std::chrono::steady_clock::time_point> m_power_off_by;

  // Host_RendererHasFocus and Host_RendererIsFullscreen can read these off the window thread.
  std::atomic<bool> m_window_focus = true;
  std::atomic<bool> m_window_fullscreen = false;

  Embed::Options m_embed;
  bool m_test_commands = false;
  bool m_test_caps_pending = false;

private:
  std::function<void()> m_netplay_pass;
  std::function<bool(const std::string&)> m_netplay_command;
  // Titles are set only on the main loop's thread. On Win32, setting one from the emulation thread
  // blocks on the main thread, which could deadlock with this lock.
  std::mutex m_title_lock;
  std::optional<std::string> m_requested_title;
  std::string m_shown_title;
  std::chrono::steady_clock::time_point m_next_title_check{};
  std::chrono::steady_clock::time_point m_next_room_watch{};
  bool m_room_watch_lost = false;
  // `orca alive` to the app on the stdio bridge (Orca/Bridge.h Heartbeat): UpdateRunningFlag.
  Orca::Bridge::Heartbeat m_heartbeat;

  std::mutex m_ready_lock;
  std::optional<std::string> m_ready_line;
  std::chrono::steady_clock::time_point m_ready_by{};
  bool m_ready_sent = false;
  Embed::Result m_embed_result;
  bool m_embed_fallback = false;
  // The view is visible only when the app's last command was "show" and the last rect wasn't
  // TooSmall.
  bool m_embed_shown = true;
  bool m_embed_too_small = false;
  // Where the picture is laid out, in `rect`'s units and origin. Unset means the whole window.
  // m_embed_rect_known is false until --rect or a `rect` command gives one.
  std::optional<Embed::Rect> m_embed_view;
  bool m_embed_rect_known = false;
  // A "pause" that arrived before the game was running, applied once it is. Never set in a session.
  bool m_pause_pending = false;
};
