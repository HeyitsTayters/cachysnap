/** @fileoverview Declares KWin monitor and capture smoke checks. */
#pragma once

#include <QString>

/** Checks focused-monitor discovery, window discovery, and capture errors. */
[[nodiscard]] bool runTransformSmoke(QString &error);
