// The OMC kit's menu for a Dolphin fork's Qt frontend: Find a match, Stop searching, Play by code and
// a status line, over OmcKitFind and OmcKit. A fork adds one line where its main window has made its
// menu bar (MainWindow's constructor), and omc_kit_attach_qt(<frontend target>) in its CMake:
//   OmcKitQt::AddMenu(m_menu_bar, this);
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <cstddef>
#include <functional>
#include <string>

class QMainWindow;
class QMenu;
class QMenuBar;
class QString;
class QTimer;
class QWidget;

namespace OmcKitQt
{
namespace detail
{
QTimer* PollTimer(QWidget* window);
bool WatchNotice(QWidget* window, const QString& text);
}

using BootFn = std::function<void()>;
struct Hooks
{
  std::function<void()> drop_connections{};
  std::string netplay_key{}, engine_release{};
};
// Once in MainWindow before AddMenu. The normal launcher handles file replays.
// For idle requests and shared launches, boot starts the game synchronously. It can
// simply return on failure. The window owns the poll and completion timer.
void InstallWatch(QMainWindow* window, BootFn boot, Hooks hooks = {});

// Adds the "Online" menu before the bar's last menu (Help) and returns it, so a fork can add items of
// its own (friends, invites). Owns OmcKitFind's notice hook and polls it every 16 ms; important lines
// show in a message box while no game is on screen (on screen they are already on the game's OSD).
// Call once.
QMenu* AddMenu(QMenuBar* bar, QWidget* parent);
// With OMC_KIT_YG_CLIENT off, forward the game's own yg_config.on_line here on the UI
// thread. Otherwise the kit does this automatically. Ignored outside embedded runs.
void EmbedLine(const char* line, size_t length);
// The menu's Play by code box (an empty box hosts), for a fork's own button. UI thread, after AddMenu.
// AddMenu also gives it to OmcKitMenu::SetCodeEntry, so a game's in-game With Friends opens it.
void PlayByCode();
}  // namespace OmcKitQt
