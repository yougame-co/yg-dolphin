// The OMC kit's Qt menu (OmcKitQt.h).
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitQt.h"

#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QFile>
#include <QInputDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLayout>
#include <QLineEdit>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QPointer>
#include <QStackedWidget>
#include <QStatusBar>
#include <QThread>
#include <QTimer>
#include <QToolBar>
#include <QWindow>

#ifdef _WIN32
#include <windows.h>

#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "OmcKitKeyboardDevice.h"
#include "OmcKitRenderWindow.h"
#endif

#include "AudioCommon/AudioCommon.h"
#include "Common/Config/Config.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/System.h"
#include "DolphinQt/Host.h"
#include "DolphinQt/Settings.h"
#include "OmcKit.h"
#include "OmcKitEvents.h"
#include "OmcKitFind.h"
#include "OmcKitGeometry.h"
#include "OmcKitMenu.h"

namespace OmcKitQt
{
namespace
{
QPointer<QWidget> s_parent;
QPointer<QMessageBox> s_box;  // one box, reused: a new line replaces the old one
QString s_last;               // the search's latest line, for the status line

// ParseWatchArgs precedes QApplication and Dolphin's choice of user folder.
// UICommon loads the base layer after both are ready, before MainWindow exists.
std::optional<Config::ConfigChangedCallbackID> s_geometry_hook;
QRect RenderGeometry()
{
  return {Config::GetBase(Config::MAIN_RENDER_WINDOW_XPOS),
          Config::GetBase(Config::MAIN_RENDER_WINDOW_YPOS),
          Config::GetBase(Config::MAIN_RENDER_WINDOW_WIDTH),
          Config::GetBase(Config::MAIN_RENDER_WINDOW_HEIGHT)};
}

void CheckStartupGeometry()
{
  static bool checked = false;
  if (!qApp || QThread::currentThread() != qApp->thread() || checked)
    return;
  if (!Config::GetLayer(Config::LayerType::Base))
    return;
  checked = true;
  const auto screens = detail::WorkAreas();
  detail::CheckGeometry(Settings::GetQSettings(), screens);
  if (!detail::UsableWindow(RenderGeometry(), screens))
  {
    for (const auto* key : {&Config::MAIN_RENDER_WINDOW_XPOS, &Config::MAIN_RENDER_WINDOW_YPOS,
                            &Config::MAIN_RENDER_WINDOW_WIDTH, &Config::MAIN_RENDER_WINDOW_HEIGHT})
      Config::DeleteKey(Config::LayerType::Base, *key);
  }
}

void WatchStartupGeometry()
{
  s_geometry_hook = Config::AddConfigChangedCallback(CheckStartupGeometry);
}
Q_COREAPP_STARTUP_FUNCTION(WatchStartupGeometry)

bool KitQuit()
{
  return OmcKitFind::QuitRequested() || OmcKit::detail::app_watch_launch;
}

void KeepWindowSettings(QWidget* window)
{
  auto& settings = Settings::GetQSettings();
  // Without a saved size, a hidden toolbar or game list can give Qt a
  // tiny initial size hint. Set an initial size without limiting the host.
  if (!settings.contains(detail::main_geometry) && !qEnvironmentVariableIntValue("YOUGAME_EMBED") &&
      (OmcKit::detail::app_watch_launch || qEnvironmentVariableIntValue("YOUGAME_STDIO")))
    window->resize(window->size().expandedTo(QSize(640, 480)));
  detail::PreserveGeometry(window, settings, KitQuit);
  // Some forks also persist the render rectangle in Dolphin.ini. Restore
  // just these keys before UICommon shuts down and saves the base layer.
  QObject::connect(window, &QObject::destroyed, [original = RenderGeometry()] {
    if (!KitQuit() || RenderGeometry() == original)
      return;
    Config::SetBase(Config::MAIN_RENDER_WINDOW_XPOS, original.x());
    Config::SetBase(Config::MAIN_RENDER_WINDOW_YPOS, original.y());
    Config::SetBase(Config::MAIN_RENDER_WINDOW_WIDTH, original.width());
    Config::SetBase(Config::MAIN_RENDER_WINDOW_HEIGHT, original.height());
  });
}

#ifdef _WIN32
using detail::EmbedKeyboard;
#endif

// The launcher reparents the existing HWND without telling Qt. A rect can arrive before
// SetParent, and a rect received while hidden must not bring the window back.
class EmbedWindow final : public QObject
{
public:
  explicit EmbedWindow(QWidget* window) : QObject(window), m_window(window)
  {
    window->setAttribute(Qt::WA_ShowWithoutActivating);
#ifdef _WIN32
    // The launcher strips the frame behind Qt's back. Tell Qt before the first
    // show, or its layout still subtracts a caption and two resize borders.
    window->setWindowFlag(Qt::FramelessWindowHint);
#endif
    if (auto* main = qobject_cast<QMainWindow*>(window))
    {
      // Dolphin's first stack page contains the game list and search bar.
      if (auto* stack = qobject_cast<QStackedWidget*>(main->centralWidget()))
      {
        stack->setHidden(stack->currentIndex() == 0);
        connect(stack, &QStackedWidget::currentChanged, stack,
                [stack](int index) { stack->setHidden(index == 0); });
#ifdef _WIN32
        detail::WatchRenderWindow(stack, this);
#endif
      }
      // restoreState follows AddMenu in MainWindow's constructor.
      HideBars(main);
      QTimer::singleShot(0, main, [main] { HideBars(main); });
    }
    connect(&Settings::Instance(), &Settings::EmulationStateChanged, this,
            [this](Core::State state) {
              if (state == Core::State::Running)
              {
                if (auto* main = qobject_cast<QMainWindow*>(m_window))
                  HideBars(main);
                Apply();
              }
            });
#ifdef _WIN32
    m_settle.setSingleShot(true);
    connect(&m_settle, &QTimer::timeout, this, [this] { AlignRenderStack(); });
    m_wait.setInterval(50);
    connect(&m_wait, &QTimer::timeout, this, [this] { Apply(); });
#endif
  }

  void Command(const QByteArray& command)
  {
    if (command.startsWith("rect "))
    {
      const auto parts = command.split(' ');
      if (parts.size() != 5)
        return;
      int v[4];
      for (int i = 0; i < 4; ++i)
      {
        bool ok;
        v[i] = parts[i + 1].toInt(&ok);
        if (!ok || v[i] < -1000000 || v[i] > 1000000)
          return;
      }
      m_rect = QRect(v[0], v[1], v[2], v[3]);
    }
    else if (command == "show" || command == "hide")
      m_visible = command == "show";
    else if (command == "focus" || command == "blur")
      m_focus = command == "focus";
    else if (command.startsWith("volume "))
    {
      bool ok;
      const double value = command.mid(7).toDouble(&ok);
      if (ok && value >= 0 && value <= 1)
      {
        Config::Set(Config::LayerType::CommandLine, Config::MAIN_AUDIO_VOLUME, qRound(value * 100));
        AudioCommon::UpdateSoundStream(Core::System::GetInstance());
      }
      return;
    }
    else if (command == "quit")
    {
      QTimer::singleShot(0, m_window, &QWidget::close);
      return;
    }
    else if (command.startsWith("scale "))
    {
      bool ok;
      const double scale = command.mid(6).toDouble(&ok);
      if (!ok || !(scale >= 0.1 && scale <= 16))
        return;
      m_scale = scale;
    }
    else
      return;
    Apply();
  }

private:
  static void HideBars(QMainWindow* main)
  {
    for (auto* bar : main->findChildren<QToolBar*>(QString(), Qt::FindDirectChildrenOnly))
      bar->hide();
    if (auto* status = main->findChild<QStatusBar*>(QString(), Qt::FindDirectChildrenOnly))
      status->hide();
    if (main->menuWidget())
      main->menuWidget()->hide();
  }

#ifdef _WIN32
  void EnsureKeyboard()
  {
    bool simulate_missing = false;
#ifdef OMC_KIT_TEST_EMBED_FOCUS
    simulate_missing = qEnvironmentVariableIntValue("OMC_KIT_TEST_EMBED_FOCUS") == 1;
#endif
    detail::EnsureKeyboard(g_controller_interface, m_keyboard, simulate_missing);
    m_window->windowHandle()->installEventFilter(this);
#ifdef OMC_KIT_TEST_EMBED_FOCUS
    if (qEnvironmentVariableIntValue("OMC_KIT_TEST_EMBED_FOCUS") == 2)
    {
      if (auto keyboard = m_keyboard.lock(); keyboard && keyboard->HasNativeDevice())
        std::fprintf(stderr, "[omc-kit] embed native keyboard present\n");
    }
#endif
  }

  bool eventFilter(QObject* object, QEvent* event) override
  {
    const auto type = event->type();
    if (type == QEvent::KeyPress || type == QEvent::KeyRelease || type == QEvent::FocusOut ||
        type == QEvent::WindowDeactivate)
    {
      if (auto keyboard = m_keyboard.lock())
        detail::HandleWindowInput(keyboard->keys_down, event);
    }
    return QObject::eventFilter(object, event);
  }

  void AlignRenderStack()
  {
    // Qt still considers the adopted main window a top-level. During its first
    // layout it can add the host's screen origin again to the native stack.
    // Correct only that direct child, after Qt has processed the move/resize.
    auto* main = qobject_cast<QMainWindow*>(m_window);
    auto* stack = main ? qobject_cast<QStackedWidget*>(main->centralWidget()) : nullptr;
    if (!stack || stack->currentIndex() <= 0 || !stack->isVisible())
      return;
    const auto hwnd = reinterpret_cast<HWND>(main->internalWinId());
    const auto child = reinterpret_cast<HWND>(stack->internalWinId());
    if (!hwnd || !child || GetAncestor(child, GA_PARENT) != hwnd)
      return;
    // A native move can update Qt's own stack position too. If the stack now
    // extends outside the player, let the layout restore it, including any docks.
    if (!main->rect().contains(stack->geometry()))
    {
      main->layout()->invalidate();
      main->layout()->activate();
    }
    // Where Qt laid the stack out (docked panels can sit above or left of it), in
    // the backing pixels Win32 uses.
    const QPoint at = stack->mapTo(main, QPoint());
    const qreal dpr = stack->devicePixelRatioF();
    const POINT local{qRound(at.x() * dpr), qRound(at.y() * dpr)};
    POINT origin = local;
    RECT bounds{};
    if (ClientToScreen(hwnd, &origin) && GetWindowRect(child, &bounds) &&
        (bounds.left != origin.x || bounds.top != origin.y))
      SetWindowPos(child, nullptr, local.x, local.y, 0, 0,
                   SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
  }
#endif

  void Apply()
  {
    const bool show = m_visible && m_rect.isValid();
#ifdef _WIN32
    const auto hwnd = reinterpret_cast<HWND>(m_window->winId());
    if (!(GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) ||
        GetAncestor(hwnd, GA_PARENT) == GetDesktopWindow())
    {
      if (!m_wait.isActive())
        m_wait.start();
      return;
    }
    m_wait.stop();
    // On Windows GetRenderFocus compares this handle directly to GetForegroundWindow.
    // A child can't be the foreground HWND. On blur restore the child's own handle.
    const HWND root = GetAncestor(hwnd, GA_ROOT);
    const bool active = show && m_focus;
    Host::GetInstance()->SetMainWindowHandle(active ? root : hwnd);
    if (active)
      EnsureKeyboard();
    // Win32 already uses backing pixels. A resize must never activate the app.
    SetWindowPos(hwnd, HWND_TOP, m_rect.x(), m_rect.y(), m_rect.width(), m_rect.height(),
                 SWP_NOACTIVATE | SWP_FRAMECHANGED | (show ? SWP_SHOWWINDOW : SWP_HIDEWINDOW) |
                     (m_rect.isValid() ? 0 : SWP_NOMOVE | SWP_NOSIZE));
    if (auto keyboard = m_keyboard.lock())
    {
      // In an AppContainer only the focused window receives keyboard events.
      // Never activate a background host. Give the page its keys back on blur.
      const HWND focus = GetFocus();
      if (!active)
        keyboard->keys_down.Release();
      if (root && GetForegroundWindow() == root)
      {
        if (active && focus != hwnd && !IsChild(hwnd, focus))
          SetFocus(hwnd);
        else if (!active && (focus == hwnd || IsChild(hwnd, focus)))
          SetFocus(root);
      }
    }
    if (show)
      m_settle.start(100);
#else
    if (m_rect.isValid())
      m_window->setGeometry(qRound(m_rect.x() / m_scale), qRound(m_rect.y() / m_scale),
                            qRound(m_rect.width() / m_scale), qRound(m_rect.height() / m_scale));
    m_window->setVisible(show);
#endif
    Host::GetInstance()->SetRenderFocus(show && m_focus);
  }

  QWidget* const m_window;
  QRect m_rect;
  bool m_visible = true;
  bool m_focus = true;
  double m_scale = 1;
#ifdef _WIN32
  std::weak_ptr<EmbedKeyboard> m_keyboard;  // release native devices with ControllerInterface
  QTimer m_wait;
  QTimer m_settle;
#endif
};
QPointer<EmbedWindow> s_embed;

void ConfigureEmbed(QWidget* window)
{
  if (!window || qEnvironmentVariableIntValue("YOUGAME_EMBED") != 1)
    return;

  // ShowRenderWidget runs before Core starts, even on a pending NetPlay boot. Use Dolphin's
  // process-only command-line layer: RestoreConfig clears CurrentRun on stop but leaves this
  // override in place for the next ShowRenderWidget, without writing the user's preferences.
  Config::Set(Config::LayerType::CommandLine, Config::MAIN_RENDER_TO_MAIN, true);
  Config::Set(Config::LayerType::CommandLine, Config::MAIN_FULLSCREEN, false);
  Config::Set(Config::LayerType::CommandLine, Config::MAIN_RENDER_WINDOW_AUTOSIZE, false);
  Config::Set(Config::LayerType::CommandLine, Config::MAIN_CONFIRM_ON_STOP, false);
#ifdef _WIN32
  // A WGL child shares its parent's redirection surface. Electron's DirectComposition
  // window can have WS_EX_NOREDIRECTIONBITMAP, leaving a running game invisible.
  // Use a DXGI swap chain for this launch, before Core prepares the render window.
  if (Config::Get(Config::MAIN_GFX_BACKEND) == "OGL")
    Config::Set(Config::LayerType::CommandLine, Config::MAIN_GFX_BACKEND, std::string("D3D"));
#endif
  s_embed = new EmbedWindow(window);
  OmcKitFind::SetEmbedLine(EmbedLine);
  QFile spec(QCoreApplication::applicationDirPath() + QStringLiteral("/yougame-native.json"));
  if (!spec.open(QIODevice::ReadOnly))
    return;
  const QString title = QJsonDocument::fromJson(spec.readAll())
                            .object()
                            .value(QStringLiteral("embed"))
                            .toObject()
                            .value(QStringLiteral("title"))
                            .toString();
  if (title.isEmpty())
    return;

  window->setWindowTitle(title);
  // ShowRenderWidget reconnects frame statistics on each boot. Drop only that connection.
  QObject::connect(&Settings::Instance(), &Settings::EmulationStateChanged, window,
                   [window](Core::State state) {
                     if (state == Core::State::Starting)
                       QObject::disconnect(Host::GetInstance(), &Host::RequestTitle, window,
                                           &QWidget::setWindowTitle);
                   });
  // Still restore the title on direct writes (Dolphin's version on stop) and queued updates.
  QObject::connect(window, &QWidget::windowTitleChanged, window, [window, title](const QString& next) {
    if (next != title)
      window->setWindowTitle(title);
  });
}

void Tell(const QString& text)
{
  if (!s_box)
  {
    s_box = new QMessageBox(QMessageBox::Information, QStringLiteral("YouGame"), QString(),
                            QMessageBox::Ok, s_parent);
    s_box->setTextFormat(Qt::PlainText);
    s_box->setModal(false);  // never a nested event loop inside the poll
    s_box->setTextInteractionFlags(Qt::TextSelectableByMouse);  // sign-in addresses and codes
  }
  s_box->setText(text);
  s_box->show();
  s_box->raise();
}

QString Status()
{
  if (OmcKit::InMatch())
    return QString::fromStdString(OmcKit::StatusLine());
  return OmcKitFind::Searching() ? s_last :
                                   QString::fromStdString(OmcKitFind::LastResult().text);
}
}  // namespace

void EmbedLine(const char* line, size_t length)
{
  if (s_embed && line && length >= 6 && length <= 128)
  {
    const QByteArray bytes(line, static_cast<int>(length));
    if (bytes.startsWith("embed "))
      s_embed->Command(bytes.mid(6));
  }
}

void PlayByCode()
{
  if (!OmcKitFind::GameRunning())
    return Tell(QObject::tr("Start the game first: a code plays the game that is running."));
  bool ok = false;
  const QString code =
      QInputDialog::getText(s_parent, QObject::tr("Play by code"),
                            OmcKitFind::GuestRoomCodes() ?
                                QObject::tr("Playing a friend on YouGame? Ask them for their room code "
                                            "and type it here.\nOn the same network, enter the other "
                                            "player's code, or leave it empty to get one to give them.") :
                                QObject::tr("Enter a room code or the other player's code, or leave "
                                            "it empty to get a code to give them."),
                            QLineEdit::Normal, QString(), &ok)
          .trimmed();
  if (!ok)
    return;
  if (code.isEmpty())
  {
    const std::string mine = OmcKit::HostCode();
    return Tell(mine.empty() ? QObject::tr("Couldn't make a code: this game can't play by code, "
                                           "or a match is already on.") :
                               QObject::tr("Your code: %1\nGive it to the other player (it works on "
                                           "the same network). The match starts when they enter it.")
                                   .arg(QString::fromStdString(mine)));
  }
  std::string why;
  if (!OmcKitFind::Join(code.toStdString(), &why))
    Tell(QString::fromStdString(why));
}

QMenu* AddMenu(QMenuBar* bar, QWidget* parent)
{
  if (s_geometry_hook)
  {
    Config::RemoveConfigChangedCallback(*s_geometry_hook);
    s_geometry_hook.reset();
  }
  CheckStartupGeometry();  // also cover forks that load config before Qt
  // In batch mode Dolphin exits on core stop, before the notice can be shown.
  if (OmcKit::detail::app_watch_launch)
    Settings::Instance().SetBatchModeEnabled(false);
  if (parent)
    KeepWindowSettings(parent);
  ConfigureEmbed(parent);
  s_parent = parent;
  auto* const menu = new QMenu(QObject::tr("Online"), bar);
  QAction* const find = menu->addAction(QObject::tr("Find a match"));
  QAction* const stop = menu->addAction(QObject::tr("Stop searching"));
  QAction* const code = menu->addAction(QObject::tr("Play by code..."));
  menu->addSeparator();
  QAction* const status = menu->addAction(QString());
  status->setEnabled(false);
  QObject::connect(find, &QAction::triggered, menu, [] { OmcKitFind::Find(OmcKitFind::QUEUE); });
  QObject::connect(stop, &QAction::triggered, menu, [] { OmcKitFind::Cancel(); });
  QObject::connect(code, &QAction::triggered, menu, [] { PlayByCode(); });

  OmcKitFind::SetNotice(
      [](void*, const char* text, bool important) {
        s_last = QString::fromUtf8(text);
        if (important && !OmcKitFind::GameRunning() && !detail::WatchNotice(s_parent, s_last))
          Tell(s_last);
      },
      nullptr);
  // A game's in-game With Friends (OmcKitMenu::WaitForCode): the same box, opened from the event
  // loop rather than inside the host job that asked.
  OmcKitMenu::SetCodeEntry([] {
    if (s_parent)
      QTimer::singleShot(0, s_parent, [] { PlayByCode(); });
  });
  QObject::connect(menu, &QObject::destroyed, [] {
    OmcKitMenu::SetCodeEntry(nullptr);
    OmcKitFind::SetEmbedLine(nullptr);
    OmcKitFind::SetNotice(nullptr, nullptr);
    OmcKitFind::Cancel();
  });

  auto* const timer = detail::PollTimer(parent);
  QObject::connect(timer, &QTimer::timeout, menu, [=] {
    const bool searching = OmcKitFind::Searching();
    find->setEnabled(!searching && !OmcKit::InMatch() && !OmcKit::Watching());
    code->setEnabled(!OmcKit::Watching());
    stop->setVisible(searching);
    QString line = Status();
    line.replace(QLatin1Char('&'), QStringLiteral("&&"));
    if (status->text() != line)
      status->setText(line);
    status->setVisible(!line.isEmpty());
  });

  if (s_embed)
  {
    bar->hide();
    // Keep Find and Cancel reachable in forks without their own in-game menu.
    parent->setContextMenuPolicy(Qt::CustomContextMenu);
    QObject::connect(parent, &QWidget::customContextMenuRequested, menu,
                     [parent, menu](QPoint pos) { menu->popup(parent->mapToGlobal(pos)); });
  }

  // Before Help, which is last.
  const QList<QAction*> menus = bar->actions();
  bar->insertMenu(menus.isEmpty() ? nullptr : menus.last(), menu);
  return menu;
}
}  // namespace OmcKitQt
