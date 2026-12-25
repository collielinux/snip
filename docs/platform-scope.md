# Platform scope: Wayland + Niri, on purpose

Snip targets one platform: **Wayland, on Niri, on Collie.** This is Collie's fork; upstream targets Hyprland. Supporting a single compositor keeps the code small and lets it use real platform facilities instead of lowest-common-denominator abstractions.

## What is specific to Niri

- Monitor and window discovery goes through `niri msg --json` (`src/niri.cpp`).
- Niri reports where floating windows are, but only the size and order of tiled ones, not how far their workspace is scrolled. `locateNiriTiles` finds that in the capture itself: it looks for the straight edges that fit the tiles' sizes and order. A tile it cannot place with confidence is not offered, and the user can still drag a region.
- Niri has no runtime window rules. The editor, the Save As dialog and the pins are floated by rules in Collie's `default/niri/window-rules.kdl`. Without them Snip floats the editor and the pins itself, a moment after they open.
- Niri has no windows that show on every workspace. A pin listens to the event stream and moves itself to the workspace that comes up on its output.
- Niri does not report the area a bar leaves free. A pin measures it by moving to two known fractions of it, and the result is shared between pins (`PinPlacement::measureWorkArea`).
- Niri does not report the pointer. The hovered pin owns the open stack and closes it once the pointer has left.
- A window has no position while it is being dragged, so the other pins only make room once it is dropped.

## What is plain Wayland

- `wlr-screencopy` reads pixels (`src/surface-capture.cpp`). `copy_with_damage` is not used: Niri only looks for damage when it redraws, so a change drawn just before the request would be missed.
- `zwlr_virtual_pointer_v1` injects scrolling (`src/scroll-inject.cpp`).
- `layer-shell` shows every overlay.

Working on another compositor is a side effect, not a target. Don't add branches on the compositor, a second discovery backend, or dependencies for one. X11, macOS and Windows are out of scope.

## Checking a change

The offscreen tests fake `niri`, so they cannot show that a real one behaves. After changing capture, placement or injection, try it in a live session, or in a Niri running nested in a window.
