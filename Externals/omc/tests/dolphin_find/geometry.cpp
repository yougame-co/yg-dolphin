// Use Qt's own saveGeometry format and the same destructor order as Dolphin.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include <QApplication>
#include <QTemporaryDir>
#include "OmcKitGeometry.h"
#include "check.h"

using namespace OmcKitQt::detail;

static bool quitting;
struct Window : QWidget
{
  QSettings& settings;
  explicit Window(QSettings& s) : settings(s) {}
  ~Window() override
  {
    settings.setValue(main_geometry, saveGeometry());
    settings.setValue(render_geometry, saveGeometry());
  }
};

int main(int argc, char** argv)
{
  QApplication app(argc, argv);
  QTemporaryDir dir;
  CHECK(dir.isValid());
  QSettings settings(dir.filePath(QStringLiteral("Qt.ini")), QSettings::IniFormat);
  const QList<QRect> screens{{0, 0, 1920, 1080}, {-1280, 0, 1280, 960}};
  CHECK(UsableWindow({-1, -1, 640, 480}, screens));
  CHECK(UsableWindow({-1200, 50, 800, 600}, screens));
  CHECK(!UsableWindow({-1, 0, 883, 249}, screens));
  CHECK(!UsableWindow({10, 0, 639, 600}, screens));
  CHECK(!UsableWindow({0, -900, 800, 600}, screens));
  CHECK(!UsableWindow({2500, 50, 800, 600}, screens));
  QWidget sample;
  sample.setGeometry(-1, 0, 883, 249);
  settings.setValue(main_geometry, sample.saveGeometry());
  sample.setGeometry(2500, 50, 800, 600);
  settings.setValue(render_geometry, sample.saveGeometry());
  CheckGeometry(settings, screens);
  CHECK(!settings.contains(main_geometry) && !settings.contains(render_geometry));
  sample.setGeometry(100, 50, 800, 600);
  const auto good = sample.saveGeometry();
  settings.setValue(main_geometry, good);
  CheckGeometry(settings, screens);
  CHECK(settings.value(main_geometry).toByteArray() == good);
  for (bool stop : {true, false})
  {
    quitting = stop;
    {
      Window window(settings);
      PreserveGeometry(&window, settings, [] { return quitting; });
      window.setGeometry(10, 50, 960, 720);
      if (stop)
      {
        window.setWindowState(Qt::WindowMinimized);
        window.hide();
        window.resize(883, 249);
      }
    }
    CHECK((settings.value(main_geometry).toByteArray() == good) == stop);
    CHECK(settings.contains(render_geometry) == !stop);
  }
}
