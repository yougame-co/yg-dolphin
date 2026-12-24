// A native render surface created before the kit applies RenderToMain.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include <QApplication>
#include "OmcKitRenderWindow.h"
#include "check.h"

using namespace OmcKitQt::detail;

struct WindowInput : QObject
{
  Keyboard keys;
  bool eventFilter(QObject*, QEvent* event) override
  {
    HandleWindowInput(keys, event);
    return false;
  }
};

int main(int argc, char** argv)
{
  QApplication app(argc, argv);
  WindowInput input;
  QStackedWidget stack;
  stack.addWidget(new QWidget);
  auto* render = new QWidget;
  render->setAttribute(Qt::WA_NativeWindow);
  stack.addWidget(render);

  auto* host = Host::GetInstance();
  host->config_render_to_main = false;
  auto* surface = reinterpret_cast<void*>(render->winId());
  host->SetRenderHandle(surface);
  host->config_render_to_main = true;
  CHECK(!host->GetRenderFocus());  // the original latch is stale
  WatchRenderWindow(&stack, &input);
  CHECK(!host->GetRenderFocus());  // the game list cannot take input
  stack.setCurrentWidget(render);
  CHECK(host->GetRenderFocus() && host->surface == surface && host->surface_changes == 1);

  for (QWindow* window : {stack.windowHandle(), render->windowHandle()})
  {
    CHECK(window);
    QKeyEvent down(QEvent::KeyPress, Qt::Key_X, Qt::NoModifier, 0x2d, 0x58, 0);
    QCoreApplication::sendEvent(window, &down);
    CHECK(input.keys.Key(0x2d));
    QFocusEvent blur(QEvent::FocusOut);
    QCoreApplication::sendEvent(window, &blur);
    CHECK(!input.keys.Key(0x2d));
    host->focused = false;
    QCoreApplication::sendEvent(window, &down);
    CHECK(!input.keys.Key(0x2d));
    host->focused = true;
  }
  stack.setCurrentIndex(0);
  auto* next = new QWidget;
  next->setAttribute(Qt::WA_NativeWindow);
  stack.addWidget(next);
  stack.setCurrentWidget(next);
  CHECK(host->surface == reinterpret_cast<void*>(next->winId()) && host->surface_changes == 2);
}
