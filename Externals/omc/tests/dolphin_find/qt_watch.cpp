// Exercise the real Qt timer and window lifetime with a synchronous mock core.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include <QApplication>
#include <QDockWidget>
#include <QLabel>
#include <QMainWindow>
#include <QMenuBar>
#include <QPointer>
#include <QStackedWidget>
#include <QStatusBar>
#include <QTimer>
#include <QToolBar>
#include <QWindow>

#include "Core/Core.h"
#include "VideoCommon/VideoEvents.h"
#include "OmcKit.h"
#include "OmcKitFind.h"
#include "OmcKitEvents.h"
#include "OmcKitQt.h"
#include "check.h"

static bool watching = true, attached = false, done = false;
static int polls, detached;
static bool quitting, shutdown, playing;
static std::function<void()> request;

namespace OmcKit
{
bool Watching() { return watching; }
bool Attached() { return attached; }
void Detach() { watching = attached = false; ++detached; }
WatchProgress WatchStatus()
{
  return {done ? WatchPhase::Complete : playing ? WatchPhase::Playing : WatchPhase::Loading, 0, 0, "finished"};
}
}

namespace OmcKitFind
{
void Poll() { ++polls; }
bool QuitRequested() { return quitting; }
void ShutdownClient() { CHECK(!attached); shutdown = true; }
ReplayRequest EnableWatch(WatchBuild, std::function<void()> boot)
{
  request = std::move(boot);
  return nullptr;
}
}

enum class End { Match, BootFailed, Refused, Quit, Stop, Detach, EarlyEnd, Timeout, Manual, Live };

static void CheckCover(End end)
{
  using namespace OmcKit::detail;
  app_watch_launch = end != End::Manual && end != End::Live;
  watching = end != End::Live;
  watch_frame_ticks = UINT64_MAX;
  done = quitting = playing = false;
  Core::state = Core::State::Running;
  QMainWindow window;
  auto* stack = new QStackedWidget(&window);
  stack->addWidget(new QWidget);
  window.setCentralWidget(stack);
  OmcKitQt::InstallWatch(&window, [] { CHECK(false); });
  auto* page = qobject_cast<QLabel*>(stack->currentWidget());
  CHECK(bool(page) == app_watch_launch);
  auto* timer = OmcKitQt::detail::PollTimer(&window);
  auto tick = [&] { CHECK(QMetaObject::invokeMethod(timer, "timeout")); };
  window.setAttribute(Qt::WA_DontShowOnScreen);
  window.resize(640, 480);
  window.show();
  QPointer<QWindow> initial =
      window.windowHandle()->findChild<QWindow*>(QStringLiteral("omcWatchCover"));
  CHECK(bool(initial) == app_watch_launch);
  auto* render = new QWidget;
  render->setAttribute(Qt::WA_NativeWindow);
  stack->setCurrentIndex(stack->addWidget(render));
  auto* surface = render->windowHandle();
  CHECK(!initial && surface && render->isVisible() && render->size() == stack->size());
  const auto find_cover = [surface] {
    return surface->findChild<QWindow*>(QStringLiteral("omcWatchCover"));
  };
  QPointer<QWindow> cover = find_cover();
  auto& event = GetVideoEvents().after_present_event;
  if (!app_watch_launch)
  {
    tick();
    CHECK(!cover && !find_cover() && event.listener.expired());
    return;
  }
  CHECK(cover && cover->isVisible() && cover->size() == render->size());
  CHECK(page->text() == QStringLiteral("Opening replay…"));
  window.resize(800, 600);
  QCoreApplication::processEvents();
  CHECK(cover && cover->size() == render->size() && render->size() == stack->size());
  event.Trigger();  // menus
  tick();
  CHECK(cover && cover->isVisible());
  switch (end)
  {
  case End::Match:
    playing = true;
    event.Trigger({PresentInfo::PresentReason::Immediate, 100});  // Stage Select
    tick();
    CHECK(cover && cover->isVisible());
    event.Trigger({PresentInfo::PresentReason::Immediate, 120});  // Holding
    tick();
    CHECK(cover && cover->isVisible());
    watch_frame_ticks = 130;
    event.Trigger({PresentInfo::PresentReason::Immediate, 129});  // previous image still queued
    event.Trigger({PresentInfo::PresentReason::VideoInterfaceDuplicate, 130});
    tick();
    CHECK(cover);
    event.Trigger({PresentInfo::PresentReason::Immediate, 130});
    break;
  case End::BootFailed:
    Core::state = Core::State::Uninitialized;
    break;
  case End::Refused:
    watching = false;
    shared_launch.emplace().Fail();
    CHECK(OmcKitQt::detail::WatchNotice(&window, QStringLiteral("refused")));
    break;
  case End::Quit:
    quitting = true;
    break;
  case End::Stop:
    Core::state = Core::State::Stopping;
    break;
  case End::Detach:
    watching = false;
    break;
  case End::EarlyEnd:
    done = true;
    break;
  case End::Timeout:
  {
    auto* limit = page->findChild<QTimer*>(QStringLiteral("omcWatchLimit"));
    CHECK(limit && limit->isActive() && limit->interval() == 90000);
    CHECK(QMetaObject::invokeMethod(limit, "timeout"));
    break;
  }
  default:
    CHECK(false);
  }
  tick();
  CHECK(!cover && event.listener.expired() && render->isVisible());
  CHECK(stack->currentWidget() == render && render->windowHandle() == surface);
  if (end == End::BootFailed || end == End::Timeout)
    CHECK(page->text() == QStringLiteral("Couldn't start this replay."));
  if (end == End::Refused)
    CHECK(page->text() == QStringLiteral("refused"));
  if (end == End::EarlyEnd)
    CHECK(page->text() == QStringLiteral("finished"));
  stack->setCurrentWidget(page);
  stack->setCurrentWidget(render);
  event.Trigger();
  tick();
  CHECK(!find_cover());
  shared_launch.reset();
}

int main(int argc, char** argv)
{
  QApplication app(argc, argv);
  for (End end : {End::Match, End::BootFailed, End::Refused, End::Quit, End::Stop, End::Detach,
                  End::EarlyEnd, End::Timeout, End::Manual, End::Live})
    CheckCover(end);
  Core::stops = 0;
  QCoreApplication::processEvents();
  {
    QMainWindow window;
    window.menuBar();
    auto* tools = window.addToolBar(QStringLiteral("Tools"));
    auto* dock = new QDockWidget(&window);
    window.addDockWidget(Qt::LeftDockWidgetArea, dock);
    auto* stack = new QStackedWidget(&window);
    auto* games = new QWidget(stack);
    stack->addWidget(games);
    window.setCentralWidget(stack);
    watching = false;
    Core::state = Core::State::Uninitialized;
    OmcKit::detail::shared_launch.emplace();
    OmcKit::detail::app_watch_launch = true;
    OmcKitQt::InstallWatch(&window, [] { CHECK(false); });
    CHECK(qEnvironmentVariableIsSet("YOUGAME_EMBED") && !qEnvironmentVariableIntValue("YOUGAME_EMBED"));
    auto* page = qobject_cast<QLabel*>(stack->currentWidget());
    CHECK(page && games->isHidden());
    window.setAttribute(Qt::WA_DontShowOnScreen);
    window.show();
    auto* timer = OmcKitQt::detail::PollTimer(&window);
    CHECK(QMetaObject::invokeMethod(timer, "timeout"));  // verification still pending
    QPointer<QWindow> initial =
        window.windowHandle()->findChild<QWindow*>(QStringLiteral("omcWatchCover"));
    CHECK(initial && initial->isVisible());
    OmcKit::detail::shared_launch->Fail();
    const auto notice = QStringLiteral("Couldn't verify this shared replay.");
    CHECK(OmcKitQt::detail::WatchNotice(&window, notice) && page->text() == notice);
    CHECK(!initial);
    auto* render = new QWidget(stack);
    stack->setCurrentIndex(stack->addWidget(render));
    stack->removeWidget(render);
    CHECK(stack->currentWidget() == page && games->isHidden());
    dock->show();  // restored by the fork after the kit hook
    QCoreApplication::processEvents();
    CHECK(window.menuBar()->isHidden() && tools->isHidden() && dock->isHidden());
    watching = true;
    CHECK(QMetaObject::invokeMethod(timer, "timeout"));
    CHECK(!watching && OmcKit::detail::shared_launch->failed && games->isHidden());
    CHECK(page->text().contains(QStringLiteral("Couldn't start")));
    OmcKit::detail::shared_launch.reset();
    OmcKit::detail::app_watch_launch = false;
    CHECK(!qEnvironmentVariableIsSet("YOUGAME_EMBED"));
  }
  watching = true;
  polls = detached = 0;
  int drops = 0, boots = 0;
  {
    QMainWindow window;
    auto* timer = OmcKitQt::detail::PollTimer(&window);
    OmcKitQt::InstallWatch(&window, [&] {
      CHECK(!timer->isActive() && drops == boots + 2);
      if (++boots >= 2)
      {
        Core::state = Core::State::Running;
        attached = true;
      }
    }, {[&] { ++drops; }});
    CHECK(!OmcKitQt::detail::WatchNotice(&window, QStringLiteral("ordinary launch")));
    CHECK(drops == 1 && !boots && request && timer->isActive());
    CHECK(timer == OmcKitQt::detail::PollTimer(&window));
    auto tick = [&] { CHECK(QMetaObject::invokeMethod(timer, "timeout")); };
    Core::state = Core::State::Uninitialized;
    tick();  // cold boot failed
    CHECK(!watching && detached == 1 && polls == 1);
    watching = true;
    request();
    tick();  // the idle launcher couldn't build boot parameters
    CHECK(!watching && detached == 2 && timer->isActive());
    watching = true;
    request();
    tick();
    CHECK(boots == 2 && drops == 3 && !Core::stops);
    done = true;
    tick();
    tick();
    CHECK(Core::stops == 1 && window.statusBar()->currentMessage() == QStringLiteral("finished"));
    CHECK(attached && detached == 2);  // the emulation thread owns teardown
    OmcKit::Detach();
    // An idle push can boot again before the timer sees a non-Watch tick.
    watching = true;
    done = false;
    request();
    tick();
    done = true;
    tick();
    CHECK(boots == 3 && Core::stops == 2);
    OmcKit::Detach();
    tick();
    // A quit during Watch stops the core once. The emulation thread
    // detaches before the timer tears down the client and exits Qt.
    watching = attached = quitting = true;
    Core::state = Core::State::Paused;
    tick();
    CHECK(Core::stops == 3 && !shutdown && attached);
    Core::state = Core::State::Stopping;
    tick();
    CHECK(Core::stops == 3 && !shutdown && timer->isActive());
    OmcKit::Detach();
    Core::state = Core::State::Uninitialized;
    QTimer::singleShot(1000, [] { QCoreApplication::exit(1); });
    CHECK(app.exec() == 0 && shutdown && !timer->isActive());
  }
  CHECK(!request && detached == 5);
}
