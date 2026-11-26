# Cachysnap — KDE Plasma port of Omasnap

Cachysnap is a fork of [Omasnap](https://github.com/tobi/omasnap) (MIT) that
runs on **KDE Plasma 6 / KWin Wayland** (target: CachyOS, Plasma 6.8.3).
Upstream is Hyprland-only and explicitly rejects backend abstractions
(see `AGENTS.md`, "Wayland only, Hyprland only"), so this is a **KDE-only
fork**: replace the Hyprland code paths with KWin ones directly, no runtime
compositor switching.

Remote `upstream` = github.com/tobi/omasnap. Keep KDE changes concentrated in
the compositor-facing files so editor/stitch/pin fixes from upstream keep
merging cleanly. Don't reformat or restructure code you don't need to touch.

## Why stock omasnap fails on KDE (verified 2026-11-25)

Running the v1.26.3 release binary on KWin 6.8.3 exits 1 at startup:
`hyprctl monitors` (focused-monitor discovery in `capture.cpp`) is missing.
Even with Hyprland installed it would fail: `hyprctl` needs a running
Hyprland, and KWin does **not** expose `ext_image_copy_capture_manager_v1`
(or `zwlr_screencopy`) to ordinary clients — `wayland-info` shows only
`zwlr_layer_shell_v1` of the relevant protocols. Layer-shell works.

## Hyprland touchpoints → KWin replacements

| Need | Upstream (Hyprland) | Cachysnap (KWin) |
|---|---|---|
| Frame capture | `ext-image-copy-capture`, `src/surface-capture.cpp` | D-Bus `org.kde.KWin.ScreenShot2` at `/org/kde/KWin/ScreenShot2`: `CaptureScreen(name, opts, pipe)`, `CaptureActiveScreen`, `CaptureArea`, `CaptureWindow`, `CaptureWorkspace`. Image is written raw to the pipe fd; the returned map has width/height/stride/format/scale. Use `native-resolution: true` for scaled outputs. |
| Focused monitor | `hyprctl -j monitors`, `src/capture.cpp` (~L466, L1371) | `org.kde.KWin /KWin org.kde.KWin.activeOutputName()` (returns e.g. `DP-3`) + `QScreen` for geometry/scale |
| Window rects (smart/window mode) | `hyprctl -j clients`, `src/capture.cpp` (~L1407) | KWin script loaded via `org.kde.KWin /Scripting loadScript(path, name)` that walks `workspace.windowList()` (skip minimized/other-desktop/special windows, keep stacking order) and returns geometry via `callDBus` to a service omasnap exposes; unload afterwards |
| Pins / preview placement | `hyprctl dispatch`/`eval` rules, `src/pin.cpp`, `src/pin-layout.*`, `src/main.cpp` (~L515–549) | Layer-shell surfaces (overlay/top layer, anchored bottom-right) — no compositor rules needed |
| Save-as dialog | `hyprctl` float rule, `src/editor-save-as.cpp` | Delete; KWin doesn't tile |
| Natural scroll (scroll capture) | `hyprctl getoption`, `src/scroll-inject.cpp` | KWin input config (`kcminputrc`) / D-Bus `org.kde.KWin /org/kde/KWin/InputDevice`. Note: `wlr-virtual-pointer` is unsupported on KWin; only the uinput backend can work. Lowest priority. |
| Theme | Omarchy theme files, `src/chrome-theme.cpp` | KDE color scheme from `~/.config/kdeglobals` (fall back to defaults) |
| Notifications | `omarchy-notification-send` | `notify-send` / org.freedesktop.Notifications with actions |

## The ScreenShot2 restriction (important)

`ScreenShot2` is a restricted interface. KWin only allows callers whose
installed `.desktop` file contains
`X-KDE-DBUS-Restricted-Interfaces=org.kde.KWin.ScreenShot2` **and** whose
executable path matches that desktop file's `Exec`. So:
- Rename the desktop file to `cachysnap.desktop`, binary `cachysnap`, add that key.
- Testing capture requires installing (e.g. `cmake --install` to `/usr` or
  `~/.local` with a matching desktop file in `~/.local/share/applications`).
  A binary run from the build dir will be refused (`AccessDenied`).
- Spectacle's desktop file (`/usr/share/applications/org.kde.spectacle.desktop`)
  is a working reference.

## Plan

1. Rename to Cachysnap (binary, desktop file, icon, CLI help, state dirs such
   as `/run/user/<UID>/omasnap` → `cachysnap`); build stock code; tests pass.
2. **Core capture**: replace `surface-capture.cpp` with a ScreenShot2 backend
   and monitor discovery with `activeOutputName` + QScreen. Goal: fullscreen
   and region capture → editor → copy/save working on Plasma.
3. Window/smart mode via the KWin script.
4. Pins and floating preview on layer-shell; KDE theme colors; notifications.
5. Scroll capture (uinput only) — last.
6. Packaging (PKGBUILD) and KDE global shortcut (Print / Meta+Shift+S).

Keep upstream's principles from `AGENTS.md`: main thread never blocks,
every operation undoable, minimal config, speed first.

## Status (2026-11-25)

Done (steps 1–3):
- Renamed: binary `cachysnap`, `cachysnap.desktop` (generated from
  `cachysnap.desktop.in` with an absolute `Exec` and the ScreenShot2
  restricted-interface key), icon, app/desktop name, CLI help, runtime dir
  `/run/user/<UID>/cachysnap`, config `~/.config/cachysnap/cachysnap.conf`.
  Internal identifiers (`OMASNAP_*` env vars and CMake names, `omasnap_core`,
  `omasnap_tests`, PNG metadata key) are deliberately unchanged to keep
  upstream merges small.
- Capture: `src/kwin-screenshot.cpp` replaces `surface-capture.cpp`
  (ScreenShot2 `CaptureScreen`, native resolution, no cursor). Same public API
  (`captureOutputSurface`, `OutputCapture`), so scroll capture runs on it
  unchanged. ~14 ms for a 3440×1440 output. The `ext-image-copy-capture`
  protocols and the `wayland-protocols` build dependency are gone; Qt6::DBus
  is added.
  Gotcha: `QDBusPendingCall` keeps the sent message, so our process holds a
  dup of the pipe's write end and the pipe never hits EOF — read until the
  reply's `stride * height` bytes instead.
- Focused monitor: `activeOutputName()` + the matching `QScreen` (main thread
  only); the scale is then measured from the captured image.
- Windows: `src/kwin-windows.cpp` loads a one-shot KWin script that posts
  `workspace.stackingOrder` back over a private D-Bus connection.
- Test seams: `OMASNAP_TEST_OUTPUT` (active output; may be set empty, the
  offscreen screen has no name), `OMASNAP_TEST_WINDOWS` (window JSON),
  existing `OMASNAP_TEST_CAPTURE`.
- Verify capture with an install: `cmake -S . -B build
  -DCMAKE_INSTALL_PREFIX=$HOME/.local && cmake --install build &&
  kbuildsycoca6`, then run `~/.local/bin/cachysnap`.

Known on this machine, unrelated to the port: `runChromeFontCheck` fails
because Qt 6.12 reports fontconfig's `monospace` (Noto Sans Mono) as not
fixed-pitch, and the save test's "≤1.5× Qt's PNG size" bound is exceeded
(59.6 KB vs 38.6 KB). With those two bypassed locally, the whole suite passes.

Next: step 4 — pins/preview still call `hyprctl` (placement fails) and
notifications still call `omarchy-notification-send`.
