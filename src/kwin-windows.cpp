/** @fileoverview Lists the active output's visible windows through a
 *  short-lived KWin script, Cachysnap's replacement for `hyprctl clients`.
 *
 *  KWin has no D-Bus call that lists windows, but its scripting API does: the
 *  script walks `workspace.stackingOrder` (bottom to top, which is the order
 *  window hit-testing expects) and hands the JSON back with `callDBus` to a
 *  private bus connection that exists only for the round trip. */
#include "kwin-windows.hpp"
#include "capture.hpp"

#include <QAtomicInteger>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QObject>
#include <QTimer>
#include <QUuid>

#include <unistd.h>

namespace {
/** Receives the script's one callback on the private connection. */
class WindowListReceiver : public QObject {
  Q_OBJECT
  Q_CLASSINFO("D-Bus Interface", "dev.cachysnap.WindowList")

public:
  QByteArray json;
  bool received = false;

public Q_SLOTS:
  Q_SCRIPTABLE void Windows(const QString &list) {
    json = list.toUtf8();
    received = true;
    Q_EMIT done();
  }

Q_SIGNALS:
  void done();
};

/** The script. `%1`/`%2` are the reply service and object path. Geometry is
 *  logical and global, the same space QScreen reports; the caller clips to
 *  the captured output. */
QString windowScript(const QString &service, const QString &path) {
  return QStringLiteral(R"JS(
(function () {
  const out = [];
  const desktop = workspace.currentDesktop;
  const activity = workspace.currentActivity;
  for (const w of workspace.stackingOrder) {
    if (!w || w.deleted || w.minimized || w.hidden) continue;
    if (!(w.normalWindow || w.dialog || w.utility)) continue;
    if (w.skipSwitcher && !w.dialog) continue;
    if (!w.onAllDesktops && !w.desktops.some(d => d.id === desktop.id)) continue;
    if (w.activities.length && !w.activities.includes(activity)) continue;
    const g = w.frameGeometry;
    out.push({at: [Math.round(g.x), Math.round(g.y)],
              size: [Math.round(g.width), Math.round(g.height)],
              class: String(w.resourceClass || ""),
              title: String(w.caption || ""),
              stableId: String(w.internalId)});
  }
  callDBus("%1", "%2", "dev.cachysnap.WindowList", "Windows",
           JSON.stringify(out));
})();
)JS")
      .arg(service, path);
}

/** Blocking call on `bus`; false when KWin answers with an error. */
bool callKWin(QDBusConnection &bus, const QString &path,
              const QString &interface, const QString &method,
              const QVariantList &arguments, QVariant *result, int timeoutMs) {
  QDBusMessage call = QDBusMessage::createMethodCall(
      QStringLiteral("org.kde.KWin"), path, interface, method);
  call.setArguments(arguments);
  const QDBusMessage reply = bus.call(call, QDBus::Block, timeoutMs);
  if (reply.type() != QDBusMessage::ReplyMessage)
    return false;
  if (result && !reply.arguments().isEmpty())
    *result = reply.arguments().constFirst();
  return true;
}
} // namespace

QByteArray discoverKWinWindowsJson(int timeoutMs) {
  const QByteArray testWindows = qgetenv("OMASNAP_TEST_WINDOWS");
  if (!testWindows.isEmpty())
    return testWindows;

  static QAtomicInteger<int> serial = 0;
  const QString tag = QStringLiteral("cachysnap-windows-%1-%2")
                          .arg(::getpid())
                          .arg(serial.fetchAndAddRelaxed(1));
  const QString runtime = secureRuntimeDirectory();
  if (runtime.isEmpty())
    return {};
  const QString scriptPath = QDir(runtime).filePath(tag + QStringLiteral(".js"));

  QByteArray result;
  {
    QDBusConnection bus =
        QDBusConnection::connectToBus(QDBusConnection::SessionBus, tag);
    WindowListReceiver receiver;
    const QString objectPath = QStringLiteral("/WindowList");
    if (bus.isConnected() &&
        bus.registerObject(objectPath, &receiver,
                           QDBusConnection::ExportScriptableSlots)) {
      QFile script(scriptPath);
      if (script.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
          script.write(windowScript(bus.baseService(), objectPath).toUtf8()) > 0) {
        script.close();
        const QString scripting = QStringLiteral("/Scripting");
        const QString scriptingInterface = QStringLiteral("org.kde.kwin.Scripting");
        QVariant id;
        if (callKWin(bus, scripting, scriptingInterface,
                     QStringLiteral("loadScript"), {scriptPath, tag}, &id,
                     timeoutMs) &&
            id.toInt() >= 0) {
          QEventLoop loop;
          QTimer timeout;
          timeout.setSingleShot(true);
          QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
          QObject::connect(&receiver, &WindowListReceiver::done, &loop,
                           &QEventLoop::quit);
          timeout.start(timeoutMs);
          if (callKWin(bus,
                       QStringLiteral("/Scripting/Script%1").arg(id.toInt()),
                       QStringLiteral("org.kde.kwin.Script"),
                       QStringLiteral("run"), {}, nullptr, timeoutMs) &&
              !receiver.received)
            loop.exec();
          if (receiver.received)
            result = receiver.json;
          callKWin(bus, scripting, scriptingInterface,
                   QStringLiteral("unloadScript"), {tag}, nullptr, timeoutMs);
        }
      }
      bus.unregisterObject(objectPath);
    }
  }
  QDBusConnection::disconnectFromBus(tag);
  QFile::remove(scriptPath);
  return result;
}

#include "kwin-windows.moc"
