/** @fileoverview Tests KWin focused-monitor discovery and capture plumbing. */
#include "transform-smoke.hpp"

#include "capture.hpp"

#include <QDir>
#include <QGuiApplication>
#include <QImage>
#include <QScreen>
#include <QTemporaryDir>

bool runTransformSmoke(QString &error) {
  QTemporaryDir fixtures;
  if (!fixtures.isValid()) {
    error = QStringLiteral("Could not create capture-test directory");
    return false;
  }
  const QScreen *screen = QGuiApplication::primaryScreen();
  if (!screen) {
    error = QStringLiteral("No Qt screen for the capture test");
    return false;
  }
  QImage source(300, 200, QImage::Format_RGB32);
  source.fill(QColor(QStringLiteral("#123456")));
  const QString capturePath =
      QDir(fixtures.path()).filePath(QStringLiteral("source.png"));
  if (!source.save(capturePath, "PNG")) {
    error = QStringLiteral("Could not create capture-test image");
    return false;
  }

  qputenv("OMASNAP_TEST_OUTPUT", screen->name().toUtf8());
  qputenv("OMASNAP_TEST_CAPTURE", capturePath.toUtf8());
  // Global coordinates: the window straddles the screen's top-left corner,
  // so it must come back clipped and monitor-relative.
  const QPoint origin = screen->geometry().topLeft();
  qputenv("OMASNAP_TEST_WINDOWS",
          QStringLiteral("[{\"at\":[%1,%2],\"size\":[100,100],"
                         "\"title\":\"Test window\",\"class\":\"test\","
                         "\"stableId\":\"w1\"}]")
              .arg(origin.x() - 40)
              .arg(origin.y() - 10)
              .toUtf8());
  const auto restoreEnvironment = [] {
    qunsetenv("OMASNAP_TEST_OUTPUT");
    qunsetenv("OMASNAP_TEST_CAPTURE");
    qunsetenv("OMASNAP_TEST_WINDOWS");
  };

  CaptureData withWindows;
  if (!captureFocusedMonitor(withWindows, true, error) ||
      withWindows.monitor.name != screen->name() ||
      withWindows.monitor.geometry != screen->geometry() ||
      withWindows.previewSize != screen->geometry().size() ||
      withWindows.windows.size() != 1 ||
      withWindows.windows.constFirst().rect != QRect(0, 0, 60, 90)) {
    if (error.isEmpty())
      error = QStringLiteral("Focused-monitor capture or window clipping was "
                             "incorrect");
    restoreEnvironment();
    return false;
  }

  // Callers that never show the overlay skip window discovery entirely.
  CaptureData withoutWindows;
  if (!captureFocusedMonitor(withoutWindows, false, error) ||
      withoutWindows.source.size() != QSize(300, 200) ||
      !withoutWindows.windows.isEmpty()) {
    if (error.isEmpty())
      error = QStringLiteral("Capture without window discovery was incorrect");
    restoreEnvironment();
    return false;
  }

  // An output Qt does not know is a clear failure, not a wrong screen.
  qputenv("OMASNAP_TEST_OUTPUT", QByteArrayLiteral("NO-SUCH-OUTPUT"));
  MonitorInfo missing;
  QString missingError;
  if (probeFocusedMonitor(missing, missingError) || missingError.isEmpty()) {
    error = QStringLiteral("An unknown active output did not report an error");
    restoreEnvironment();
    return false;
  }

  // Without a test capture, ScreenShot2 refuses this uninstalled test binary
  // (or there is no KWin at all): either way the failure must be reported.
  qputenv("OMASNAP_TEST_OUTPUT", screen->name().toUtf8());
  qunsetenv("OMASNAP_TEST_CAPTURE");
  CaptureData refused;
  QString refusedError;
  if (captureFocusedMonitor(refused, false, refusedError) ||
      refusedError.isEmpty()) {
    error = QStringLiteral("A refused screen capture did not report an error");
    restoreEnvironment();
    return false;
  }

  restoreEnvironment();
  return true;
}
