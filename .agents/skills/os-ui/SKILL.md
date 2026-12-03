---
name: os-ui
description: Work on the AMOLED-2.16 system layer and UI — the app API (os.h), system apps, shell (status bar, home pages, quick settings shade, app switcher, transitions, gestures), adding widgets, iOS-style design rules. Use for any feature in firmware/components/os or firmware/components/apps.
---

# System layer and UI

Design reference: **iOS** (dark style). Apps describe UI as a node tree; the system draws it.
App callbacks run one at a time on the UI task — no locking in apps.

## Map

| File                                                        | What                                                                      |
| ----------------------------------------------------------- | ------------------------------------------------------------------------- |
| `os/include/os.h`                                           | public app API, `OS_API_VERSION` (bump on breaking change)                |
| `os/os_internal.h`                                          | interfaces between OS modules; `spring_t`                                 |
| `os/scene.c`                                                | nodes (group, rect, text, icon, image, glass), damage, renderer, hit test |
| `os/shell.c`                                                | system UI + gestures + app lifecycle + transitions; `os_start()`          |
| `os/frame.c`                                                | frame loop, scan pacing, 2-core bands, snapshots, STATS line              |
| `os/pager.c`, `os/slider.c`, `os/scroll.c` | system widgets with their own touch handling (scroll uses clipping groups: `scene_set_clip`) |
| `os/wallpaper.c`                                            | generated wallpaper + precomputed blur levels                             |
| `os/bus.c`, `settings.c`, `storage.c`, `clock.c`, `power.c` | services                                                                  |
| `apps/*.c`, `apps/ui_kit.h`                                 | system apps (launcher, Настройки, Система) and their shared look          |

## App model

- `os_app_t { id, name, color, icon, create(root), destroy, event }`, registered in `main.c`.
- `create` builds nodes under `root` (full screen, keep content inside `OS_SAFE_TOP..OS_SAFE_BOTTOM`).
- Apps stay running after leaving; the switcher closes them (`destroy` + nodes freed by the system).
- `event` receives bus events (also in background): `SETTING_CHANGED`, `TIME_TICK` (1 s),
  `APP_STARTED/STOPPED`, `BATTERY`. Refresh UI from events, not timers.
- Settings: `os_setting_get/set` (RAM cache, flushed to NVS later); setting changes reach every app
  as events — UIs bound to settings stay in sync (shade ↔ Settings).
- `os_app_launch(id)`, `os_app_home()` take effect after the current callback.
- Home screen must call `os_app_set_icon_node(app, icon)` so apps open from / shrink into icons.

## Boot and screens

- Boot: `os_start` starts frames at once with the splash (`splash_create`), then brings up
  storage/clock/wallpaper/power; the UI task builds the shell (`shell_build`) when
  `services_ready`, and the splash fades out over it. Touches are ignored during the splash.
- App screens: `kit_screen(root, title)` returns the **page** to build on (inside a scroll
  view, screen coordinates at offset 0) with a fixed "‹ Назад" header and a compact title that
  fades in (`os_scroll_link_opacity`). Long content just goes below; the height is measured.
- Widgets with per-frame logic (scroll, pager, slider) must skip nodes that are not shown:
  hidden apps have empty geometry and would reset their state.

## Gestures (shell.c `stroke_start/move/end`)

Priority at touch-down: open shade → switcher → top edge (shade, 40 px) → bottom edge (home, 28 px)
→ left edge in an app (back, 20 px) → slider under finger → app (tap; first move decides:
horizontal → pager, vertical → scroll). In the open shade: vertical closes it, horizontal drags
the brightness slider. A touch on a coasting scroll only stops it (no tap).
New touch-driven widgets: add a `STROKE_*` kind, a `*_grab(x, y)` at stroke start or first move,
`*_drag`, `*_release`; register owner with the app root (`*_set_owner` around `create`,
`*_release_owner` on close) — copy `slider.c`/`pager.c`.

## Adding a widget

1. Public constructor in `os.h` returning a group node; internal state in a small static registry.
2. Build from existing nodes (rects with radius, text, icons); no new draw primitives unless a
   measured need (see `render-performance`).
3. Values set from outside must not fight the finger (ignore while active).
4. Use it in a system app, add a smoke step with exact coordinates read from a screenshot.

## Design tokens

Tokens live in `os/include/os.h` (`OS_COLOR_*`, `OS_SPACE_*`, `OS_MARGIN`, `OS_RADIUS_*`,
`OS_TOUCH_MIN`); `apps/ui_kit.h` maps them for system apps and has the row/group/switch helpers
(`kit_screen`, `kit_caption`, `kit_group`, `kit_value_row`, `kit_switch`). Never hard-code a colour
or size that a token covers; greys must be exact in RGB565 (see GUIDELINES).

Control Center (shade) = full-screen glass with `os_node_glass_raised` buttons (accent disc when
on) and `os_node_slider_fill` sliders; geometry in shell.c `CC_*`.

## iOS style rules (ui_kit.h)

The full rules live in `docs/GUIDELINES.md` (Russian) — read it before UI work and add new
decisions there. Short version:

- Colours: background black, grouped rows `KIT_GROUP` (28,28,30), secondary text (152,152,159),
  accent blue (10,132,255), switch on green (48,209,88), radius 14 for groups.
- Large title (`OS_FONT_TITLE`) under "‹ Назад"; section captions in caps `OS_FONT_CAPTION`.
- Whole row is the tap target for switches. Sliders: thin track, white 28 px knob, icons at ends.
- Text in Russian for user-facing strings; Golos Text has Latin + Cyrillic + common symbols
  (others need `tools/gen_assets.py` — see `assets`).
- Motion: springs, things move from where the user expects (icon ↔ app, cards from the side),
  follow the finger during gestures, no instant pops; end animations crisply (no slow tails).

## Motion

Every visible change is an animation; debug motion by measuring frames — see `animation-debug`.
Mode flags that change how things move are tied to state (opening/closing), not to the end of
another animation.

## Done means

Build clean, smoke PASS (update it for changed flows), frames reviewed via
`tools/emu_capture.py`, `PLAN.md` updated (stage notes in Russian), README if structure changed.
