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
