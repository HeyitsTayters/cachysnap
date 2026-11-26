/** @fileoverview Declares KWin window discovery for window/smart capture. */
#pragma once

#include <QByteArray>

/**
 * JSON array of the active output's visible windows, bottom to top:
 * `[{"at":[x,y],"size":[w,h],"class":..,"title":..,"stableId":..}]` in
 * global logical coordinates. Empty on any failure (window snapping is a
 * convenience, never a reason to fail a capture). Blocks up to `timeoutMs`;
 * call on a worker. `OMASNAP_TEST_WINDOWS` stands in for KWin in tests.
 */
[[nodiscard]] QByteArray discoverKWinWindowsJson(int timeoutMs = 1000);
