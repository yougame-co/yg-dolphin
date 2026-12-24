// Input at the embedded Windows render window.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <QKeyEvent>
#include <QStackedWidget>
#include <QWindow>

#include "DolphinQt/Host.h"
#include "OmcKitKeyboard.h"

namespace OmcKitQt::detail
{
inline void WatchRenderWindow(QStackedWidget* stack, QObject* filter)
{
  auto bind = [stack, filter](int index) {
    QWidget* render = stack->currentWidget();
    if (index <= 0 || !render || !render->testAttribute(Qt::WA_NativeWindow))
      return;
    // MainWindow constructs RenderWidget before AddMenu sets RenderToMain.
    // Dolphin caches that flag in SetRenderHandle even for an unchanged HWND.
    // Refresh it on ShowRenderWidget, before Core boots, using the actual surface.
    Host::GetInstance()->SetRenderHandle(reinterpret_cast<void*>(render->winId()));

    // A click can transfer keyboard focus from the main HWND to either child.
    for (QWindow* window : {stack->windowHandle(), render->windowHandle()})
      if (window)
        window->installEventFilter(filter);
  };
  QObject::connect(stack, &QStackedWidget::currentChanged, filter, bind);
  bind(stack->currentIndex());
}

inline void HandleWindowInput(Keyboard& keyboard, QEvent* event)
{
  const auto type = event->type();
  if (type == QEvent::FocusOut || type == QEvent::WindowDeactivate)
    keyboard.Release();
  else if ((type == QEvent::KeyPress || type == QEvent::KeyRelease) &&
           Host::GetInstance()->GetRenderFocus())
  {
    const auto* key = static_cast<QKeyEvent*>(event);
    keyboard.SetKey(key->nativeScanCode(), type == QEvent::KeyPress, key->isAutoRepeat());
  }
}
}  // namespace OmcKitQt::detail
