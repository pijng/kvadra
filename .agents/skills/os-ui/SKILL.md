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

In-app navigation: `kit_nav_t` in ui_kit.h (`kit_nav_root`, `kit_nav_push`, `kit_nav_pop`) slides
screens with `os_node_animate_pos` (anim.c, transition spring); wire `os_app_t.back_gesture` to
`kit_nav_gesture` so the left-edge swipe drags the top screen (parallax 1/3 on the one below) and
pops on release past W/3 or a flick (else springs back); at the first screen BEGIN returns false
and the swipe goes home. `os_node_set_pos` cancels a running `os_node_animate_pos` on that node
(anim.c moves nodes through `scene_set_pos_raw`). Rows: `kit_nav_row` (plaque, value,
chevron), `kit_choice_row` (check mark), `kit_footer`. A popped screen's nodes are freed when it
has slid out: clear pointers in its `closed` callback. Freeing a node also releases sliders,
pagers, scrolls and animations bound to it (`*_forget`). Every screen background swallows taps
so they never reach the screen under it, and widget grabs (slider, pager, scroll) require
`scene_reachable(widget, x, y)`: nothing outside the widget's subtree is drawn over the point.
A new touch-grabbing widget must do the same check.

## WASM apps

Installed apps live in `apps/<id>/` (C + app.json) and run under WAMR (docs/WASM.md). They use
the same os.h/ui_kit.h; the app defines `const os_app_t kvadra_app`. Only functions in
`s_natives` (firmware/components/wasm/wasm_apps.c) exist for them — adding an os.h function
that apps should use means adding a native there (handles, not pointers; validate everything).
`tools/build_firmware.sh` builds them into the /storage image; the smoke test opens "counter".

## Workflow (user preference)

Delegate component layout and bug fixes to the fast model: `task` with `agent: "sonic"` and a
precise spec (files, function contract, call sites, acceptance). Point the agent at its skill file
in the task text (it may not load project skills by itself): `.agents/skills/kit-layout/SKILL.md`
(layout/fixes), `wasm-app-dev` (WASM apps / host API), `wakeword-training` (wake word stand),
`tech-research` (external project analysis). Keep design decisions and
verification here: build, smoke, screenshots and frame stats after the agent returns.

Lock screen, sleep and power menu live in os/lock.c (layer under the shade + top layer over the
status bar); the shell routes strokes to it (STROKE_LOCK / STROKE_MENU / STROKE_WAKE) before any
other zone except the top-edge shade pull. lock_frame owns the panel brightness (sleep fades
ramp the panel brightness, not a tint). STATS has `locked=`, `display=on|aod|off`, `menu=`.

Control Center (shade) = full-screen glass with `os_node_glass_raised` buttons (accent disc when
on) and `os_node_slider_fill` sliders; geometry in shell.c `CC_*`.

## iOS style rules (ui_kit.h)

The full rules live in `docs/GUIDELINES.md` (Russian) — read it before UI work and add new
decisions there. Short version:

- Colours: `OS_COLOR_*` tokens — black background, groups (32,32,32), secondary text
  (152,152,160), accent indigo (94,92,230), switch on green (48,209,88); greys exact in RGB565.
  Radii `OS_RADIUS_S/M/L` 10/18/28 (groups 18).
- Large title (`OS_FONT_TITLE` 38) under "‹ <previous title>"; section captions in caps
  `OS_FONT_CAPTION`; rows 68 px, touch targets ≥ 56 px.
- Whole row is the tap target for switches. Sliders: thin track 6, white 34 px knob, icons at ends.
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
