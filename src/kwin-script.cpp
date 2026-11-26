/** @fileoverview Runs short-lived KWin scripts and collects their reply:
 *  Cachysnap's replacement for `hyprctl` queries and dispatches.
 *
 *  KWin has no D-Bus calls that list or move windows, but its scripting API
 *  does. Each request loads a one-shot script, runs it, and receives its one
 *  `callDBus` reply on a private bus connection that exists only for the
 *  round trip, then unloads it. */
#include "kwin-script.hpp"
#include "capture.hpp"

#include <QAtomicInteger>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QObject>
#include <QProcess>
#include <QTimer>

#include <unistd.h>

namespace {
/** Receives the script's one callback on the private connection. */
class ScriptReceiver : public QObject {
  Q_OBJECT
  Q_CLASSINFO("D-Bus Interface", "dev.cachysnap.ScriptReply")

public:
  QByteArray reply;
  bool received = false;

public Q_SLOTS:
  Q_SCRIPTABLE void Reply(const QString &text) {
    reply = text.toUtf8();
    received = true;
    Q_EMIT done();
  }

Q_SIGNALS:
  void done();
};

/** The wrapper every request runs in. `reply(text)` sets the answer and
 *  `byId(id)` finds a window by its internalId; a thrown error replies with
 *  a leading NUL so it can never be mistaken for data. */
QString wrapScript(const QString &body, const QString &service,
                   const QString &path) {
  return QStringLiteral(R"JS(
(function () {
  let answer = "";
  const reply = text => { answer = String(text); };
  const byId = id => workspace.windowList().find(w => String(w.internalId) === id);
  try {
%3
  } catch (e) {
    answer = "\u0000" + e;
  }
  callDBus("%1", "%2", "dev.cachysnap.ScriptReply", "Reply", answer);
})();
)JS")
      .arg(service, path, body);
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

/** Test seam: the fake gets the kind as its argument and the body on stdin,
 *  and its stdout is the reply; a nonzero exit is a failed script. */
std::optional<QByteArray> runTestScript(const QString &program,
                                        const QString &kind,
                                        const QString &body, int timeoutMs) {
  QProcess process;
  process.start(program, {kind});
  process.write(body.toUtf8());
  process.closeWriteChannel();
  if (!process.waitForFinished(timeoutMs)) {
    process.kill();
    process.waitForFinished(500);
    return std::nullopt;
  }
  if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
    return std::nullopt;
  return process.readAllStandardOutput().trimmed();
}
} // namespace

std::optional<QByteArray> runKWinScript(const QString &kind,
                                        const QString &body, int timeoutMs) {
  const QString testProgram = qEnvironmentVariable("OMASNAP_TEST_KWIN");
  if (!testProgram.isEmpty())
    return runTestScript(testProgram, kind, body, timeoutMs);

  static QAtomicInteger<int> serial = 0;
  const QString tag = QStringLiteral("cachysnap-%1-%2-%3")
                          .arg(kind)
                          .arg(::getpid())
                          .arg(serial.fetchAndAddRelaxed(1));
  const QString runtime = secureRuntimeDirectory();
  if (runtime.isEmpty())
    return std::nullopt;
  const QString scriptPath = QDir(runtime).filePath(tag + QStringLiteral(".js"));

  std::optional<QByteArray> result;
  {
    QDBusConnection bus =
        QDBusConnection::connectToBus(QDBusConnection::SessionBus, tag);
    ScriptReceiver receiver;
    const QString objectPath = QStringLiteral("/ScriptReply");
    if (bus.isConnected() &&
        bus.registerObject(objectPath, &receiver,
                           QDBusConnection::ExportScriptableSlots)) {
      QFile script(scriptPath);
      if (script.open(QIODevice::WriteOnly | QIODevice::Truncate) &&
          script.write(wrapScript(body, bus.baseService(), objectPath).toUtf8()) > 0) {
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
          QObject::connect(&receiver, &ScriptReceiver::done, &loop,
                           &QEventLoop::quit);
          timeout.start(timeoutMs);
          if (callKWin(bus,
                       QStringLiteral("/Scripting/Script%1").arg(id.toInt()),
                       QStringLiteral("org.kde.kwin.Script"),
                       QStringLiteral("run"), {}, nullptr, timeoutMs) &&
              !receiver.received)
            loop.exec();
          if (receiver.received && !receiver.reply.startsWith('\0'))
            result = receiver.reply;
          else if (receiver.received)
            qWarning("cachysnap: KWin %s script failed: %s", qUtf8Printable(kind),
                     receiver.reply.constData() + 1);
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

QByteArray discoverKWinWindowsJson(int timeoutMs) {
  const QByteArray testWindows = qgetenv("OMASNAP_TEST_WINDOWS");
  if (!testWindows.isEmpty())
    return testWindows;
  // Geometry is logical and global, the same space QScreen reports; the
  // caller clips to the captured output. Pins skip the switcher, so they
  // are never offered as capture targets.
  return runKWinScript(QStringLiteral("windows"), QStringLiteral(R"JS(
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
    reply(JSON.stringify(out));
)JS"),
                       timeoutMs)
      .value_or(QByteArray());
}

#include "kwin-script.moc"
