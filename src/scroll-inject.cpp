/** @fileoverview Auto-scroll injection worker (see scroll-inject.hpp). */
#include "scroll-inject.hpp"

#include "kwin-script.hpp"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusVariant>
#include <QDebug>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>

#include <linux/input-event-codes.h>
#include <linux/uinput.h>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <optional>
#include <thread>

namespace {
using stitch::Axis;
using stitch::CaptureHandshake;

// The overlay waits for the page to settle itself (see scroll-capture.cpp);
// this only keeps the tick and the ready announcement from racing.
constexpr int kScrollSettleMs = 30;
constexpr int kInputRegionSettleMs = 50;
constexpr int kUinputDeviceSettleMs = 150;
constexpr int kPointerNudgeSettleMs = 20;
constexpr int kParkStepSettleMs = 15;
constexpr int kParkAttempts = 30;
constexpr int kParkTolerance = 2;
constexpr const char *kDeviceName = "Cachysnap Auto Scroll";

void sleepMs(int ms) {
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

/// Sleeps in short slices so a stop request interrupts the settle.
bool sleepUnlessStopped(int ms, const std::atomic<bool> &stop) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (stop.load(std::memory_order_acquire))
      return false;
    sleepMs(5);
  }
  return !stop.load(std::memory_order_acquire);
}

// --- uinput kernel mouse ------------------------------------------------------
class UinputMouse {
public:
  bool open(QString &error) {
    fd_ = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd_ < 0) {
      error = QStringLiteral("could not open /dev/uinput: %1")
                  .arg(QString::fromLocal8Bit(std::strerror(errno)));
      return false;
    }
    ioctl(fd_, UI_SET_EVBIT, EV_REL);
    for (const int axis : {REL_X, REL_Y, REL_WHEEL, REL_HWHEEL})
      ioctl(fd_, UI_SET_RELBIT, axis);
    // libinput requires a button before udev classifies the device as a
    // mouse (so the natural-scroll policy applies); advertised, never
    // emitted.
    ioctl(fd_, UI_SET_EVBIT, EV_KEY);
    ioctl(fd_, UI_SET_KEYBIT, BTN_LEFT);
    uinput_setup setup{};
    setup.id.bustype = BUS_USB;
    setup.id.vendor = 0x1d6b;
    setup.id.product = 0x0001;
    std::strncpy(setup.name, kDeviceName, sizeof(setup.name) - 1);
    if (ioctl(fd_, UI_DEV_SETUP, &setup) < 0 || ioctl(fd_, UI_DEV_CREATE) < 0) {
      error = QStringLiteral("uinput device setup failed");
      close();
      return false;
    }
    return true;
  }
  bool move(int dx, int dy) {
    return (dx == 0 || emitEvent(EV_REL, REL_X, dx)) &&
           (dy == 0 || emitEvent(EV_REL, REL_Y, dy)) &&
           emitEvent(EV_SYN, SYN_REPORT, 0);
  }
  bool nudge() {
    // ±1 px so the compositor re-hit-tests the surface under the pointer.
    if (!move(1, 0))
      return false;
    sleepMs(kPointerNudgeSettleMs);
    return move(-1, 0);
  }
  bool scroll(Axis axis, int notches, bool naturalScroll) {
    // REL_WHEEL follows the physical wheel: negative = down; HWHEEL positive
    // = right. The compositor then applies natural-scroll, so pre-negate.
    const int code = axis == Axis::Vertical ? REL_WHEEL : REL_HWHEEL;
    int amount = axis == Axis::Vertical ? -notches : notches;
    if (naturalScroll)
      amount = -amount;
    return emitEvent(EV_REL, code, amount) && emitEvent(EV_SYN, SYN_REPORT, 0);
  }
  void close() {
    if (fd_ >= 0) {
      ioctl(fd_, UI_DEV_DESTROY);
      ::close(fd_);
      fd_ = -1;
    }
  }
  ~UinputMouse() { close(); }

private:
  bool emitEvent(int type, int code, int value) {
    input_event event{};
    event.type = static_cast<std::uint16_t>(type);
    event.code = static_cast<std::uint16_t>(code);
    event.value = value;
    return write(fd_, &event, sizeof(event)) == sizeof(event);
  }
  int fd_ = -1;
};

// --- KWin ---------------------------------------------------------------------
QVariant inputDeviceProperty(const QString &sysName, const QString &property) {
  QDBusMessage call = QDBusMessage::createMethodCall(
      QStringLiteral("org.kde.KWin"),
      QStringLiteral("/org/kde/KWin/InputDevice/%1").arg(sysName),
      QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
  call << QStringLiteral("org.kde.KWin.InputDevice") << property;
  const QDBusMessage reply =
      QDBusConnection::sessionBus().call(call, QDBus::Block, 1000);
  if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty())
    return {};
  return reply.arguments().constFirst().value<QDBusVariant>().variant();
}

/// KWin applies natural scrolling per device, so the policy that matters is
/// the one on our own uinput mouse. It appears asynchronously after
/// UI_DEV_CREATE, so poll for it briefly. Nullopt when it never shows up.
std::optional<bool> kwinNaturalScroll(const std::atomic<bool> &stop) {
  for (int attempt = 0; attempt < 20; ++attempt) {
    QDBusMessage call = QDBusMessage::createMethodCall(
        QStringLiteral("org.kde.KWin"), QStringLiteral("/org/kde/KWin/InputDevice"),
        QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
    call << QStringLiteral("org.kde.KWin.InputDeviceManager")
         << QStringLiteral("devicesSysNames");
    const QDBusMessage reply =
        QDBusConnection::sessionBus().call(call, QDBus::Block, 1000);
    if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
      const QStringList devices =
          reply.arguments().constFirst().value<QDBusVariant>().variant().toStringList();
      // Newest devices are listed last.
      for (auto device = devices.crbegin(); device != devices.crend(); ++device) {
        if (inputDeviceProperty(*device, QStringLiteral("name")).toString() ==
            QLatin1String(kDeviceName)) {
          const QVariant natural =
              inputDeviceProperty(*device, QStringLiteral("naturalScroll"));
          if (natural.isValid())
            return natural.toBool();
        }
      }
    }
    if (!sleepUnlessStopped(50, stop))
      return std::nullopt;
  }
  return std::nullopt;
}

/// Where the cursor is and where it should go, both global logical: the park
/// point arrives in physical pixels of `outputName`.
struct ParkProbe {
  QPointF cursor;
  QPointF target;
};

std::optional<ParkProbe> probePark(const QString &outputName, int parkX,
                                   int parkY) {
  QString name = outputName;
  name.remove(QLatin1Char('"')).remove(QLatin1Char('\\'));
  const auto reply = runKWinScript(
      QStringLiteral("park"),
      QStringLiteral(
          "const s = workspace.screens.find(o => o.name === \"%1\");\n"
          "if (s) {\n"
          "  const r = s.devicePixelRatio || 1;\n"
          "  reply(JSON.stringify({cx: workspace.cursorPos.x, cy: workspace.cursorPos.y,\n"
          "    tx: s.geometry.x + %2 / r, ty: s.geometry.y + %3 / r}));\n"
          "}")
          .arg(name)
          .arg(parkX)
          .arg(parkY));
  if (!reply)
    return std::nullopt;
  const QJsonObject object = QJsonDocument::fromJson(*reply).object();
  if (!object.contains(QStringLiteral("tx")))
    return std::nullopt;
  return ParkProbe{{object.value(QStringLiteral("cx")).toDouble(),
                    object.value(QStringLiteral("cy")).toDouble()},
                   {object.value(QStringLiteral("tx")).toDouble(),
                    object.value(QStringLiteral("ty")).toDouble()}};
}

/// Walks the cursor onto the park point with relative uinput motion. Pointer
/// acceleration makes a single jump land wherever it likes, so each step is
/// a damped share of the remaining distance, corrected from KWin's actual
/// cursor position until it is within a couple of pixels.
bool parkPointer(UinputMouse &mouse, const QString &outputName, int parkX,
                 int parkY, const std::atomic<bool> &stop) {
  for (int attempt = 0; attempt < kParkAttempts; ++attempt) {
    if (stop.load(std::memory_order_acquire))
      return false;
    const std::optional<ParkProbe> probe = probePark(outputName, parkX, parkY);
    if (!probe)
      return false;
    const QPointF remaining = probe->target - probe->cursor;
    if (std::abs(remaining.x()) <= kParkTolerance &&
        std::abs(remaining.y()) <= kParkTolerance)
      return true;
    const auto step = [](qreal distance) {
      const int damped = static_cast<int>(std::lround(distance * 0.6));
      const int atLeastOne = damped == 0 ? (distance > 0 ? 1 : -1) : damped;
      return std::abs(distance) <= kParkTolerance ? 0
                                                  : std::clamp(atLeastOne, -600, 600);
    };
    if (!mouse.move(step(remaining.x()), step(remaining.y())))
      return false;
    sleepMs(kParkStepSettleMs);
  }
  return false;
}

/// One tick per acknowledged cycle, forever until stopped.
void runCaptureScrollLoop(const std::shared_ptr<std::atomic<bool>> &stop,
                          const std::shared_ptr<CaptureHandshake> &handshake,
                          const std::function<bool(int)> &inject) {
  std::uint64_t cycle = handshake->publishReady(); // cycle 1: unscrolled frame
  while (true) {
    const std::optional<int> notches = handshake->waitForCapture(cycle, *stop);
    if (!notches)
      break;
    if (stop->load(std::memory_order_acquire))
      break;
    // Parked once at the start and left alone after that. Re-parking every tick
    // kept the wheel on the page, but it also meant the pointer could never be
    // taken anywhere, and moving it away is how a person stops an auto scroll.
    // Left alone, moving out of the region sends the injected wheel somewhere
    // harmless, the scrolling stops, and the buttons and keys are reachable
    // again.
    if (!inject(*notches))
      break;
    if (!sleepUnlessStopped(kScrollSettleMs, *stop))
      break;
    cycle = handshake->publishReady();
  }
}
} // namespace

bool spawnScrollInjector(std::shared_ptr<std::atomic<bool>> stop,
                         std::shared_ptr<stitch::CaptureHandshake> handshake,
                         int parkX, int parkY, stitch::Axis axis,
                         const QString &outputName, QString &error) {
  // Called on a setup worker: probing may block, but never owns UI state.
  if (stop->load(std::memory_order_acquire))
    return false;
  auto uinput = std::make_shared<UinputMouse>();
  if (!uinput->open(error))
    return false;
  // Scrolling the wrong way would stitch nothing, so an unknown policy is a
  // reason to fall back to manual scrolling, not a guess.
  const std::optional<bool> naturalScroll = kwinNaturalScroll(*stop);
  if (stop->load(std::memory_order_acquire))
    return false;
  if (!naturalScroll) {
    error = QStringLiteral("KWin did not report the scroll device's "
                           "natural-scroll setting");
    return false;
  }
  qInfo().noquote() << QStringLiteral(
                           "scroll-inject: backend=uinput natural=%1 park=%2,%3 on %4")
                           .arg(*naturalScroll ? "true" : "false")
                           .arg(parkX)
                           .arg(parkY)
                           .arg(outputName);

  std::thread([stop, handshake, uinput, parkX, parkY, axis, outputName,
               natural = *naturalScroll] {
    // Let the overlay's input-region commit land, then settle the device and
    // park inside the selection so wheel events hit the page.
    if (!sleepUnlessStopped(kInputRegionSettleMs + kUinputDeviceSettleMs, *stop))
      return;
    if (!parkPointer(*uinput, outputName, parkX, parkY, *stop))
      qWarning().noquote() << QStringLiteral(
          "scroll-inject: could not park the pointer; scrolling where it is");
    if (!uinput->nudge()) {
      qWarning().noquote()
          << QStringLiteral("scroll-inject: pointer nudge failed");
      stop->store(true, std::memory_order_release);
      return;
    }
    const std::function<bool(int)> inject = [&](int notches) {
      qInfo().noquote() << QStringLiteral("scroll-inject: tick %1 notch%2")
                               .arg(notches)
                               .arg(notches == 1 ? QString() : QStringLiteral("es"));
      return uinput->scroll(axis, notches, natural);
    };
    runCaptureScrollLoop(stop, handshake, inject);
    // Worker death is always observable through the one flag.
    stop->store(true, std::memory_order_release);
    qInfo().noquote() << QStringLiteral("scroll-inject: worker exited");
  }).detach();
  return true;
}
