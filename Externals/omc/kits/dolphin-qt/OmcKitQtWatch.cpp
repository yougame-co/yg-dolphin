// Offline replay lifecycle shared by Dolphin frontends.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitQt.h"

#include <utility>

#include <QApplication>
#include <QBackingStore>
#include <QDockWidget>
#include <QElapsedTimer>
#include <QLabel>
#include <QMainWindow>
#include <QPainter>
#include <QPointer>
#include <QStackedWidget>
#include <QStatusBar>
#include <QTimer>
#include <QToolBar>
#include <QWindow>

#include "Core/Core.h"
#include "Core/System.h"
#if __has_include("VideoCommon/VideoEvents.h")
#include "VideoCommon/VideoEvents.h"
#endif
#include "OmcKit.h"
#include "OmcKitFind.h"
#include "OmcKitEvents.h"

namespace OmcKitQt
{
static void FinishQuit(QTimer* timer)
{
  timer->stop();
  OmcKitFind::ShutdownClient();
  QCoreApplication::exit(0);
}

QTimer* detail::PollTimer(QWidget* window)
{
  constexpr auto name = "omcFindPoll";
  if (auto* existing = window->findChild<QTimer*>(QLatin1String(name), Qt::FindDirectChildrenOnly))
    return existing;
  auto* timer = new QTimer(window);
  timer->setObjectName(QLatin1String(name));
  QObject::connect(timer, &QTimer::timeout, window, [timer] {
    OmcKitFind::Poll();
    if (!OmcKitFind::QuitRequested())
      return;
    // Dolphin's window close can wait indefinitely for a guest power event.
    // Ask the core directly and let Qt dispatch host jobs until teardown ends.
    auto& system = Core::System::GetInstance();
    const auto state = Core::GetState(system);
    if (state == Core::State::Uninitialized)
      FinishQuit(timer);
    else if (state != Core::State::Stopping)
      Core::Stop(system);
  });
  timer->start(16);
  return timer;
}

namespace
{
// A plain widget can paint behind a D3D/Vulkan HWND. Use a native child
// with its own raster store, independent of Dolphin's WA_PaintOnScreen
// widget. It follows the surface even if Dolphin moves it to fullscreen.
class WatchCover final : public QWindow
{
public:
  WatchCover(QWindow* render, const QLabel& page)
      : QWindow(render), m_text(page.text()), m_font(page.font()), m_palette(page.palette())
  {
    setObjectName(QStringLiteral("omcWatchCover"));
    setFlag(Qt::WindowTransparentForInput);
    setFlag(Qt::WindowDoesNotAcceptFocus);
    connect(render, &QWindow::widthChanged, this, [this](int w) { setWidth(w); });
    connect(render, &QWindow::heightChanged, this, [this](int h) { setHeight(h); });
    setGeometry(QRect(QPoint(), render->size()));
    show();
    raise();
    // File Watch enters BootCore from the window constructor, before
    // app.exec(). Flush now without pumping input or nested host jobs.
    Paint();
  }

private:
  void exposeEvent(QExposeEvent*) override { Paint(); }
  void resizeEvent(QResizeEvent*) override { Paint(); }

  void Paint()
  {
    if (!isVisible() || size().isEmpty())
      return;
    const QRect area(QPoint(), size());
    m_store.resize(size());
    m_store.beginPaint(area);
    QPainter painter(m_store.paintDevice());
    painter.fillRect(area, m_palette.window());
    painter.setFont(m_font);
    painter.setPen(m_palette.windowText().color());
    painter.drawText(area, Qt::AlignCenter | Qt::TextWordWrap, m_text);
    painter.end();
    m_store.endPaint();
    m_store.flush(area);
  }

  const QString m_text;
  const QFont m_font;
  const QPalette m_palette;
  QBackingStore m_store{this};
};

class OpeningPage final : public QLabel
{
public:
  explicit OpeningPage(QStackedWidget* stack) : QLabel(QObject::tr("Opening replay…"), stack)
  {
    setObjectName(QStringLiteral("omcWatchNotice"));
    setTextFormat(Qt::PlainText);
    setAlignment(Qt::AlignCenter);
    setWordWrap(true);
    stack->addWidget(this);
    stack->setCurrentWidget(this);
    connect(stack, &QStackedWidget::currentChanged, this, [this, stack](int index) {
      if (index > 0 && stack->currentWidget() != this)
        Cover(stack->currentWidget());
    });
    // Also catch a separate RenderWidget, which never enters the stack.
    qApp->installEventFilter(this);
    m_limit.setSingleShot(true);
    m_limit.setObjectName(QStringLiteral("omcWatchLimit"));
    connect(&m_limit, &QTimer::timeout, this, [this] {
      Finish(QObject::tr("Couldn't start this replay."));
    });
    m_limit.start(90 * 1000);  // fail open if no match or terminal event arrives
  }

  ~OpeningPage() override { delete m_cover.data(); }

  void Finish(const QString& reason = {})
  {
    if (!reason.isNull())
      setText(reason);
    if (!m_opening)
      return;
    m_opening = false;
    if (reason.isNull())
      clear();
    m_limit.stop();
    qApp->removeEventFilter(this);
#if __has_include("VideoCommon/VideoEvents.h")
    m_present.reset();
#endif
    delete m_cover.data();
  }

  bool ShowingMatch() const
  {
#if __has_include("VideoCommon/VideoEvents.h")
    return m_opening && m_presented;
#else
    return m_opening && OmcKit::detail::watch_frame_ticks != UINT64_MAX;
#endif
  }

private:
  bool eventFilter(QObject* object, QEvent* event) override
  {
    if (event->type() == QEvent::Show)
    {
      // Paint the notice on first show, before controller initialization
      // and the synchronous boot can keep Qt from painting the stack.
      if (object == window() && !m_cover && window()->windowHandle())
        m_cover = new WatchCover(window()->windowHandle(), *this);
      else if (object->inherits("RenderWidget"))
        Cover(static_cast<QWidget*>(object));
    }
    return false;
  }

  void Cover(QWidget* render)
  {
    if (!m_opening || !render || !render->windowHandle() ||
        (m_cover && m_cover->parent() == render->windowHandle()))
      return;
    qApp->removeEventFilter(this);
    auto* initial = m_cover.data();
    m_cover = new WatchCover(render->windowHandle(), *this);
    delete initial;
#if __has_include("VideoCommon/VideoEvents.h")
    // The GPU may still have menu or countdown frames queued.
    // Only read the guest timestamp here, never acquire the driver lock.
    m_present = GetVideoEvents().after_present_event.Register([this](const PresentInfo& info) {
      const uint64_t first = OmcKit::detail::watch_frame_ticks;
      if (first != UINT64_MAX && info.emulated_timestamp >= first &&
          info.reason != PresentInfo::PresentReason::VideoInterfaceDuplicate)
        m_presented = true;
    });
#endif
  }

  bool m_opening = true;
  QTimer m_limit{this};
  QPointer<WatchCover> m_cover;
#if __has_include("VideoCommon/VideoEvents.h")
  std::atomic<bool> m_presented{false};
  Common::EventHook m_present;
#endif
};

// A separate Watch window has no embed host to hide Dolphin's browser.
// Keep the render stack intact. Dolphin adds its game page at boot and
// removes it on stop, revealing the notice again instead of the game list.
OpeningPage* WatchPage(QMainWindow* window)
{
  // Project+ checks presence before starting its standalone updater in the
  // constructor. Explicit zero still means a separate window to ConfigureEmbed.
  if (!qEnvironmentVariableIsSet("YOUGAME_EMBED") && qputenv("YOUGAME_EMBED", "0"))
    QTimer::singleShot(0, [] { qunsetenv("YOUGAME_EMBED"); });

  auto* stack = qobject_cast<QStackedWidget*>(window->centralWidget());
  if (!stack)
    return nullptr;
  auto* page = new OpeningPage(stack);
  const auto hide_tools = [window] {
    if (window->menuWidget())
      window->menuWidget()->hide();
    for (auto* bar : window->findChildren<QToolBar*>(QString(), Qt::FindDirectChildrenOnly))
      bar->hide();
    for (auto* dock : window->findChildren<QDockWidget*>(QString(), Qt::FindDirectChildrenOnly))
      dock->hide();
    if (auto* status = window->findChild<QStatusBar*>(QString(), Qt::FindDirectChildrenOnly))
      status->hide();
  };
  hide_tools();
  QTimer::singleShot(0, window, hide_tools);  // restoreState follows InstallWatch
  return page;
}
}  // namespace

bool detail::WatchNotice(QWidget* window, const QString& text)
{
  auto* page = window ? window->findChild<QLabel*>(QStringLiteral("omcWatchNotice")) : nullptr;
  if (!page)
    return false;
  static_cast<OpeningPage*>(page)->Finish(text);
  return true;
}

void InstallWatch(QMainWindow* window, BootFn boot, Hooks hooks)
{
  if (!window || !boot)
    return;
  if (OmcKit::Watching() && hooks.drop_connections)
    hooks.drop_connections();  // the constructor will start the command-line game

  const bool app_launch = OmcKit::detail::app_watch_launch;
  QPointer<OpeningPage> page = app_launch ? WatchPage(window) : nullptr;
  auto* timer = detail::PollTimer(window);
  OmcKitFind::EnableWatch({{}, {}, {}, hooks.netplay_key, hooks.engine_release},
      [guard = QPointer<QTimer>(timer), boot = std::move(boot),
       drop = std::move(hooks.drop_connections)] {
        if (!guard)
          return;
        // StartGame may run a nested event loop. Don't mistake that for a
        // failed boot or pump the SDK recursively from a modal dialog.
        guard->stop();
        if (drop)
          drop();
        if (guard)
          boot();
        if (guard)
          guard->start();
      });
  QObject::connect(window, &QObject::destroyed, [] {
    OmcKitFind::EnableWatch({}, {});
    if (OmcKit::Watching() && !OmcKit::Attached())
      OmcKit::Detach();
  });
  QObject::connect(timer, &QTimer::timeout, window, [window, page, timer, app_launch,
                                                   stopping = false, notice = QElapsedTimer{}]() mutable {
    if (OmcKitFind::QuitRequested())
    {
      if (page)
        page->Finish();
      return;
    }
    // Detach clears Watching() on the emulation thread. Start the delay
    // only once teardown has uncovered the notice behind the render page.
    if (app_launch && stopping)
    {
      if (Core::GetState(Core::System::GetInstance()) == Core::State::Uninitialized)
      {
        if (!notice.isValid())
          notice.start();
        else if (notice.elapsed() >= 3000)
          FinishQuit(timer);
      }
      return;
    }
    if (!OmcKit::Watching())
    {
      const auto& launch = OmcKit::detail::shared_launch;
      if (page && (!launch || launch->failed))
        page->Finish();
      stopping = false;
      return;
    }
    auto& system = Core::System::GetInstance();
    const auto state = Core::GetState(system);
    if (state == Core::State::Uninitialized)
    {
      // BootCore failed before the scoped Boot existed, or the game was
      // abandoned. Never detach a running core on the GUI thread.
      if (page && !stopping)
      {
        page->Finish(QObject::tr("Couldn't start this replay."));
        OmcKit::detail::shared_launch.emplace().Fail();
      }
      OmcKit::Detach();
      return;
    }
    if (state == Core::State::Stopping)
    {
      if (page)
        page->Finish();
      return;
    }
    const auto status = OmcKit::WatchStatus();
    if (!status.Done())
    {
      if (page && page->ShowingMatch())
        page->Finish();
      stopping = false;  // the first poll after stop may already have booted another replay
    }
    else if (!stopping)
    {
      stopping = true;
      if (app_launch)
        OmcKitFind::EnableWatch({}, {});  // no new offers during teardown or the notice
      if (page)
        page->Finish(QString::fromStdString(status.reason));
      else
        window->statusBar()->showMessage(QString::fromStdString(status.reason), 5000);
      Core::Stop(system);
    }
  });
}
}  // namespace OmcKitQt
