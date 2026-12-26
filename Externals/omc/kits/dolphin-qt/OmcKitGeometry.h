// Keep a launcher-controlled window out of Dolphin's next standalone session.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <QDataStream>
#include <QGuiApplication>
#include <QScreen>
#include <QSettings>
#include <QWidget>

namespace OmcKitQt::detail
{
inline bool UsableWindow(const QRect& rect, const QList<QRect>& screens)
{
  if (rect.width() < 640 || rect.height() < 480)
    return false;
  // -1,-1 asks Dolphin to choose the position. Other negative coordinates
  // can be valid on a monitor to the left of or above the primary one.
  if (rect.topLeft() == QPoint(-1, -1) || screens.empty())
    return true;
  for (const auto& screen : screens)
  {
    const QRect visible = screen.intersected(rect);
    if (visible.width() >= 64 && visible.height() >= 32 && rect.top() >= screen.top() - 32)
      return true;
  }
  return false;
}

inline QList<QRect> WorkAreas()
{
  QList<QRect> screens;
  for (auto* screen : QGuiApplication::screens())
    screens.append(screen->availableGeometry());
  return screens;
}

inline const QString main_geometry = QStringLiteral("mainwindow/geometry");
inline const QString render_geometry = QStringLiteral("renderwidget/geometry");

inline void CheckGeometry(QSettings& settings, const QList<QRect>& screens)
{
  for (const auto& key : {main_geometry, render_geometry})
  {
    const auto bytes = settings.value(key).toByteArray();
    if (bytes.isEmpty())
      continue;
    // QWidget::saveGeometry versions 1-3 share this prefix. Check the
    // normal rectangle, even for a window saved maximized or fullscreen.
    QDataStream in(bytes);
    in.setVersion(QDataStream::Qt_4_0);
    quint32 magic;
    quint16 major, minor;
    QRect frame, normal;
    in >> magic >> major >> minor >> frame >> normal;
    if (in.status() == QDataStream::Ok && magic == 0x01D9D0CB && major >= 1 && major <= 3 &&
        !UsableWindow(normal, screens))
      settings.remove(key);  // no saved rectangle: use the fork's defaults
  }
}

// Dolphin writes its geometry in ~MainWindow, before QObject::destroyed.
// On kit quit skip that save, including any size imposed by the embed host.
inline void PreserveGeometry(QWidget* window, QSettings& settings, bool (*quitting)())
{
  const auto main = settings.value(main_geometry);
  const auto render = settings.value(render_geometry);
  QObject::connect(window, &QObject::destroyed, [&settings, main, render, quitting] {
    if (!quitting())
      return;
    const auto restore = [&](const QString& key, const QVariant& original) {
      if (original.isValid())
        settings.setValue(key, original);
      else
        settings.remove(key);
    };
    restore(main_geometry, main);
    restore(render_geometry, render);
  });
}
}  // namespace OmcKitQt::detail
