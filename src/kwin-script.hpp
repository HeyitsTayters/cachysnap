/** @fileoverview Declares one-shot KWin scripts: window discovery for
 *  capture, and the queries and dispatches pins use to place themselves. */
#pragma once

#include <QByteArray>
#include <QString>

#include <optional>

/**
 * Runs `body` as a one-shot KWin script and returns what it passed to
 * `reply(text)` (empty when it never called it). The body may also use
 * `byId(id)` to find a window by its `internalId`. Nullopt when KWin is
 * unreachable, the script threw, or nothing came back within `timeoutMs`.
 * Blocks: call on a worker. `kind` names the request in logs and tests;
 * `OMASNAP_TEST_KWIN` names a program that answers instead of KWin (kind as
 * its argument, body on stdin, reply on stdout, nonzero exit = failure).
 */
[[nodiscard]] std::optional<QByteArray>
runKWinScript(const QString &kind, const QString &body, int timeoutMs = 1000);

/**
 * JSON array of the current desktop's visible windows, bottom to top:
 * `[{"at":[x,y],"size":[w,h],"class":..,"title":..,"stableId":..}]` in
 * global logical coordinates. Empty on any failure (window snapping is a
 * convenience, never a reason to fail a capture). Blocks up to `timeoutMs`;
 * call on a worker. `OMASNAP_TEST_WINDOWS` stands in for KWin in tests.
 */
[[nodiscard]] QByteArray discoverKWinWindowsJson(int timeoutMs = 1000);
