/** @fileoverview Captures monitor outputs through KWin's ScreenShot2 D-Bus
 *  interface, Cachysnap's replacement for upstream's ext-image-copy-capture
 *  backend (KWin does not offer that protocol to ordinary clients).
 *
 *  KWin restricts ScreenShot2 to executables whose installed desktop file
 *  carries `X-KDE-DBUS-Restricted-Interfaces=org.kde.KWin.ScreenShot2`, so a
 *  binary run from the build tree is refused; see docs/kde-port.md. */
#include "capture.hpp"
#include "startup-timing.hpp"

#include <QByteArray>
#include <QDBusConnection>
#include <QDBusError>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QDBusPendingReply>
#include <QDBusUnixFileDescriptor>
#include <QDeadlineTimer>
#include <QImage>
#include <QVariantMap>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <poll.h>
#include <unistd.h>

namespace {
const QString kKWinService = QStringLiteral("org.kde.KWin");
const QString kScreenShotPath = QStringLiteral("/org/kde/KWin/ScreenShot2");
const QString kScreenShotInterface = QStringLiteral("org.kde.KWin.ScreenShot2");

/** Closes a file descriptor on scope exit. */
struct FdCloser {
  int fd = -1;
  ~FdCloser() {
    if (fd >= 0)
      ::close(fd);
  }
  void reset() {
    if (fd >= 0)
      ::close(fd);
    fd = -1;
  }
};

/** Reads `fd` until `done(data)` holds, EOF, or `deadline`. `done` is
 *  polled between reads too, so it can watch for the D-Bus reply that says
 *  how many bytes to expect: the pipe never reaches EOF on its own, because
 *  the pending call keeps a copy of the sent message and with it a duplicate
 *  of the write end. */
template <typename Done>
bool readUntil(int fd, QByteArray &data, const QDeadlineTimer &deadline,
               Done done, QString &error) {
  constexpr qsizetype kChunk = qsizetype(1) << 20;
  while (!done(data)) {
    if (deadline.hasExpired()) {
      error = QStringLiteral("KWin did not deliver the screenshot in time");
      return false;
    }
    pollfd waiter{fd, POLLIN, 0};
    const int wait = static_cast<int>(std::min<qint64>(deadline.remainingTime(), 5));
    const int ready = ::poll(&waiter, 1, wait);
    if (ready < 0) {
      if (errno == EINTR)
        continue;
      error = QStringLiteral("Could not wait for the KWin screenshot pipe: %1")
                  .arg(QString::fromLocal8Bit(std::strerror(errno)));
      return false;
    }
    if (ready == 0)
      continue;
    const qsizetype offset = data.size();
    data.resize(offset + kChunk);
    const ssize_t got = ::read(fd, data.data() + offset, kChunk);
    if (got < 0) {
      data.resize(offset);
      if (errno == EINTR || errno == EAGAIN)
        continue;
      error = QStringLiteral("Could not read the KWin screenshot pipe: %1")
                  .arg(QString::fromLocal8Bit(std::strerror(errno)));
      return false;
    }
    data.resize(offset + got);
    if (got == 0)
      return true;
  }
  return true;
}

/** Words a ScreenShot2 D-Bus failure for the user. */
QString describeScreenShotError(const QDBusError &dbusError) {
  if (dbusError.type() == QDBusError::AccessDenied ||
      dbusError.name() == QStringLiteral("org.kde.KWin.ScreenShot2.Error.NoAuthorized"))
    return QStringLiteral(
        "KWin refused the screenshot (%1). KWin only allows an installed "
        "cachysnap whose desktop file grants org.kde.KWin.ScreenShot2; run the "
        "installed binary, not the build tree.")
        .arg(dbusError.message());
  return QStringLiteral("KWin screenshot failed: %1 (%2)")
      .arg(dbusError.message(), dbusError.name());
}

/** Wraps raw pixels KWin wrote into an image that owns them. */
QImage imageFromRaw(QByteArray pixels, const QVariantMap &results,
                    QString &error) {
  const int width = results.value(QStringLiteral("width")).toInt();
  const int height = results.value(QStringLiteral("height")).toInt();
  const int stride = results.value(QStringLiteral("stride")).toInt();
  const auto format = static_cast<QImage::Format>(
      results.value(QStringLiteral("format")).toInt());
  const QString type = results.value(QStringLiteral("type"),
                                     QStringLiteral("raw")).toString();
  if (type != QStringLiteral("raw") || width <= 0 || height <= 0 ||
      stride < width || format <= QImage::Format_Invalid ||
      format >= QImage::NImageFormats) {
    error = QStringLiteral("KWin returned an unsupported screenshot (%1 %2x%3, "
                           "format %4)")
                .arg(type)
                .arg(width)
                .arg(height)
                .arg(int(format));
    return {};
  }
  if (pixels.size() < qsizetype(stride) * height) {
    error = QStringLiteral("KWin's screenshot was cut short (%1 of %2 bytes)")
                .arg(pixels.size())
                .arg(qsizetype(stride) * height);
    return {};
  }
  // Hand the buffer to the image instead of copying a full-resolution frame.
  auto *owned = new QByteArray(std::move(pixels));
  QImage image(reinterpret_cast<const uchar *>(owned->constData()), width,
               height, stride, format,
               [](void *buffer) { delete static_cast<QByteArray *>(buffer); },
               owned);
  if (image.isNull()) {
    delete owned;
    error = QStringLiteral("Could not decode KWin's screenshot");
  }
  return image;
}

/** One ScreenShot2 CaptureScreen round trip. `stopped` is set for failures a
 *  retry cannot fix (refused, output gone, KWin missing). */
bool captureScreen(const QString &outputName, QImage &image, qreal &scale,
                   QString &error, int timeoutMs, bool *stopped) {
  if (stopped)
    *stopped = false;
  int fds[2];
  if (::pipe2(fds, O_CLOEXEC) != 0) {
    error = QStringLiteral("Could not create a pipe for the KWin screenshot");
    return false;
  }
  FdCloser readEnd{fds[0]};
  FdCloser writeEnd{fds[1]};

  QDBusConnection bus = QDBusConnection::sessionBus();
  if (!bus.isConnected()) {
    error = QStringLiteral("No D-Bus session bus for the KWin screenshot");
    if (stopped)
      *stopped = true;
    return false;
  }

  const QDeadlineTimer deadline(timeoutMs);
  QDBusPendingCall pending = [&] {
    QDBusMessage call = QDBusMessage::createMethodCall(
        kKWinService, kScreenShotPath, kScreenShotInterface,
        QStringLiteral("CaptureScreen"));
    // The cursor would become a moving artefact in stitched scroll frames,
    // and an overlay always wants the output's own pixels.
    const QVariantMap options{
        {QStringLiteral("include-cursor"), false},
        {QStringLiteral("native-resolution"), true},
    };
    call << outputName << options
         << QVariant::fromValue(QDBusUnixFileDescriptor(writeEnd.fd));
    return bus.asyncCall(call, timeoutMs);
  }();
  writeEnd.reset();

  // KWin replies first and then writes the pixels from a thread, but the pipe
  // is drained while waiting in case it ever fills the buffer first.
  QByteArray pixels;
  QString readError;
  qsizetype expected = -1;
  const bool read = readUntil(
      readEnd.fd, pixels, deadline,
      [&](const QByteArray &data) {
        if (expected < 0 && pending.isFinished()) {
          const QDBusPendingReply<QVariantMap> finished = pending;
          if (finished.isError())
            return true;
          const QVariantMap results = finished.value();
          expected = qsizetype(results.value(QStringLiteral("stride")).toInt()) *
                     results.value(QStringLiteral("height")).toInt();
        }
        return expected >= 0 && data.size() >= expected;
      },
      readError);
  pending.waitForFinished();
  const QDBusPendingReply<QVariantMap> reply = pending;
  if (reply.isError()) {
    const QDBusError dbusError = reply.error();
    error = describeScreenShotError(dbusError);
    if (stopped)
      *stopped = dbusError.type() != QDBusError::Timeout &&
                 dbusError.type() != QDBusError::NoReply;
    return false;
  }
  if (!read) {
    error = readError;
    return false;
  }
  const QVariantMap results = reply.value();
  QImage captured = imageFromRaw(std::move(pixels), results, error);
  if (captured.isNull())
    return false;
  image = std::move(captured);
  scale = results.value(QStringLiteral("scale"), 0.0).toDouble();
  return true;
}
} // namespace

bool kwinActiveOutputName(QString &name, QString &error, int timeoutMs) {
  // Set but empty is meaningful: offscreen Qt's one screen has no name.
  if (qEnvironmentVariableIsSet("OMASNAP_TEST_OUTPUT")) {
    name = qEnvironmentVariable("OMASNAP_TEST_OUTPUT");
    return true;
  }
  QDBusMessage call = QDBusMessage::createMethodCall(
      kKWinService, QStringLiteral("/KWin"), QStringLiteral("org.kde.KWin"),
      QStringLiteral("activeOutputName"));
  const QDBusMessage reply =
      QDBusConnection::sessionBus().call(call, QDBus::Block, timeoutMs);
  if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
    error = QStringLiteral("KWin did not report the active output: %1")
                .arg(reply.errorMessage());
    return false;
  }
  name = reply.arguments().constFirst().toString();
  if (name.isEmpty()) {
    error = QStringLiteral("KWin reported an empty active output");
    return false;
  }
  return true;
}

bool captureKWinScreen(const QString &outputName, QImage &image, qreal &scale,
                       QString &error, int timeoutMs) {
  StartupTimingScope timing("KWin ScreenShot2 capture");
  if (outputName.isEmpty()) {
    error = QStringLiteral("Focused monitor has no output name");
    return false;
  }
  return captureScreen(outputName, image, scale, error, timeoutMs, nullptr);
}

bool captureOutputSurface(const MonitorInfo &monitor, QImage &image,
                          QString &error) {
  qreal scale = 0.0;
  return captureKWinScreen(monitor.name, image, scale, error);
}

struct OutputCapture::State {
  QString name;
  QSize bufferSize;
  bool stopped = false;
};

OutputCapture::OutputCapture() = default;
OutputCapture::~OutputCapture() = default;

bool OutputCapture::open(const QString &outputName, QString &error) {
  close();
  if (outputName.isEmpty()) {
    error = QStringLiteral("Focused monitor has no output name");
    return false;
  }
  // ScreenShot2 has no session to open; one probe frame proves access and
  // learns the frame size callers compare against.
  auto state = std::make_unique<State>();
  state->name = outputName;
  QImage probe;
  qreal scale = 0.0;
  if (!captureScreen(outputName, probe, scale, error, 2000, nullptr))
    return false;
  state->bufferSize = probe.size();
  state_ = std::move(state);
  return true;
}

bool OutputCapture::grab(QImage &image, QString &error, int timeoutMs) {
  if (!state_) {
    error = QStringLiteral("Output capture is not open");
    return false;
  }
  if (state_->stopped) {
    error = QStringLiteral("KWin stopped answering screenshots for %1")
                .arg(state_->name);
    return false;
  }
  qreal scale = 0.0;
  bool stopped = false;
  // Unlike a copy-capture session, ScreenShot2 answers at once rather than
  // waiting for damage, so the timeout only bounds a stalled compositor.
  if (!captureScreen(state_->name, image, scale, error,
                     std::max(timeoutMs, 1000), &stopped)) {
    state_->stopped = stopped;
    return false;
  }
  state_->bufferSize = image.size();
  return true;
}

bool OutputCapture::isOpen() const { return state_ != nullptr; }

bool OutputCapture::sessionStopped() const { return state_ && state_->stopped; }

QSize OutputCapture::bufferSize() const {
  return state_ ? state_->bufferSize : QSize();
}

void OutputCapture::close() { state_.reset(); }
