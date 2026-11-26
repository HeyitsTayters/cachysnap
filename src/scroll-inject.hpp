/** @fileoverview The auto-scroll injection worker: drives the application
 *  under the capture region with real wheel input, one tick per acknowledged
 *  capture cycle, through a uinput kernel mouse (KWin offers no virtual
 *  pointer protocol). The pointer is walked onto the park point with
 *  relative motion checked against KWin's cursor position, and wheel events
 *  are pre-compensated for the natural-scroll setting KWin reports for that
 *  very device. */
#pragma once

#include "auto-capture.hpp"
#include "stitch.hpp"

#include <QString>

#include <atomic>
#include <memory>

/// Spawns the injection worker thread. `parkX/parkY` are physical pixels of
/// `outputName` where the pointer is parked so wheel events hit the page
/// inside the region. The worker publishes ready cycles on `handshake`
/// (cycle 1 = the unscrolled first frame), scrolls the acknowledged notch
/// count per cycle, and sets `stop` itself on any exit so its death is always
/// observable. Call off the GUI thread: backend probing can block. Returns
/// false when cancelled, or with `error` set when no backend is available.
[[nodiscard]] bool spawnScrollInjector(
    std::shared_ptr<std::atomic<bool>> stop,
    std::shared_ptr<stitch::CaptureHandshake> handshake, int parkX, int parkY,
    stitch::Axis axis, const QString &outputName, QString &error);
