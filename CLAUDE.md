# Cachysnap

KDE Plasma 6 (KWin Wayland) fork of Omasnap. Read these first:

- `docs/kde-port.md` — why this fork exists, the Hyprland→KWin mapping, the
  ScreenShot2 restriction, and the plan. **This overrides AGENTS.md's
  "Hyprland only" platform scope.**
- `AGENTS.md` — upstream's guide; its other principles (non-blocking main
  thread, undoable operations, minimal config, speed) still apply.

Remote `upstream` is tobi/omasnap; keep KDE changes localized so upstream
merges stay easy. Target machine: CachyOS, Plasma/KWin 6.8.3, Wayland.
