---
name: os-ui
description: Work on the AMOLED-2.16 system layer and UI — app API (os.h), services (Wi-Fi, Bluetooth, text input, charts, console), system apps, shell (status bar, home, shade, switcher, transitions, gestures), widgets, iOS design rules. Use for any feature in firmware/components/os or firmware/components/apps.
---

# System layer and UI

Design reference: **iOS** (dark). Apps describe UI as a node tree; the system draws it. App
callbacks run one at a time on the UI task — no locking in apps.

## Map

| File | What |
| --- | --- |
| `os/include/os.h` | public app API, `OS_API_VERSION` 2 (bump on breaking change) |
| `os/os_internal.h` | interfaces between OS modules; `spring_t` |
| `os/scene.c` | nodes (group, rect, text, icon, image, glass), damage, renderer, hit test |
| `os/shell.c` | system UI + gestures + app lifecycle + transitions + status bar; `os_start()` |
| `os/frame.c` | frame loop, scan pacing, 2-core bands, snapshots, STATS line |
| `os/pager.c`, `os/slider.c`, `os/scroll.c` | widgets with their own touch handling (scroll clips with `scene_set_clip`) |
| `os/wallpaper.c` | generated wallpaper + precomputed blur levels |
| `os/wifi.c` | Wi-Fi station service: own task + command queue, NVS `"wifi"` 8 saved creds, SNTP→`clock_set`, `OS_EVT_WIFI` / `OS_EVT_WIFI_SCAN_DONE` |
| `os/bt.c` | NimBLE observer-only scan service: own task, `OS_EVT_BT_SCAN_DONE` |
| `os/keyboard.c` | `os_text_input` sheet: top text layer, ru/en/digits, shift one-shot/double=caps, hold-repeat backspace, secret + eye |
| `os/chart.c` | `os_node_chart` / `os_chart_push`: columns, ring of 8 charts × 64 points, released with the scene node |
| `os/console.c` | service console commands (board and emulator) |
| `os/bus.c`, `settings.c`, `storage.c`, `clock.c`, `power.c`, `lock.c` | services, lock/sleep/power menu |
| `apps/launcher.c`, `apps/settings.c`, `apps/ui_kit.h` | system apps and their shared look |

Layers bottom→top: wallpaper · `app_layer` (home pager + running apps) · home bar · switcher
cards · transition snapshot · text layer (the text sheet) · lock screen · shade · status bar ·
lock top (power menu/sleep cover). While the sheet is open every touch goes to it
(`STROKE_KEYBOARD`); there are no edge gestures and no home bar.

## App model

- `os_app_t { id, name, color, icon, create, destroy, event, back_gesture }`, registered in
  `main.c`.
- `create` builds nodes under `root` (full screen, content inside `OS_SAFE_TOP..OS_SAFE_BOTTOM`).
- Apps stay running after leaving; the switcher closes them (`destroy` + nodes freed).
- `event` receives bus events (also in background): `OS_EVT_SETTING_CHANGED`, `OS_EVT_TIME_TICK`
  (1 s), `OS_EVT_APP_STARTED/STOPPED`, `OS_EVT_BATTERY`, `OS_EVT_WIFI`,
  `OS_EVT_WIFI_SCAN_DONE`, `OS_EVT_BT_SCAN_DONE`. Refresh UI from events, not timers.
- Settings: `os_setting_get/set` (RAM cache, flushed to NVS later). Changes reach every app;
  the shell applies `wifi`/`bt` via `wifi_set_enabled`/`bt_set_enabled`.
- `os_app_launch(id)` / `os_app_home()` take effect after the current callback.
- Home must call `os_app_set_icon_node(app, icon)` so apps open from / shrink into icons.

## Boot and screens

`os_start` starts frames with the splash, then brings up storage/clock/wallpaper/power/radios;
the UI task builds the shell when `services_ready` and the splash fades. Touches are ignored
during the splash. `kit_screen(root, title)` returns the page to build on (inside a scroll view,
screen coordinates at offset 0), with a fixed "‹ Назад" header and a compact title that fades in
(`os_scroll_link_opacity`). Widgets with per-frame logic must skip hidden apps (empty geometry).

## Gestures (`shell.c`)

Touch-down priority: power menu/sleep → open text sheet → open shade → switcher → top edge
(shade, 40 px) → bottom edge (home, 28 px) → left edge in an app (back, 20 px) → slider under
finger → app (tap; first move: horizontal = pager, vertical = scroll). In the open shade,
vertical closes it, horizontal drags brightness. A touch on a coasting scroll only stops it.
New touch widgets: add a `STROKE_*` kind, `*_grab` / `*_drag` / `*_release`, and register the
owner with `*_set_owner` around `create`, `*_release_owner` on close (copy `slider.c`/`pager.c`).

## Adding a widget

1. Public constructor in `os.h` returning a group; state in a small static registry.
2. Build from existing nodes; no new draw primitives without a measured need (`render-performance`).
3. Values set from outside must not fight the finger (ignore while active).
4. Use it in a system app, add a smoke step with coordinates read from a screenshot.

## Settings screens (`apps/settings.c`)

| Screen | Content |
| --- | --- |
| root | Wi-Fi, Bluetooth · Экран, Звук · Система, Об устройстве (no captions, `KIT_LIST_Y`) |
| Wi-Fi | switch; current network row with check; «СЕТИ» list with lock then signal bars at the right; tap secure network → `os_text_input` password sheet; details screen with Сеть/IP/Сигнал/MAC and red «Забыть эту сеть»; scans every 10 s while open |
| Bluetooth | switch, «Адрес», «УСТРОЙСТВА ПОБЛИЗОСТИ» (name + dBm), «Искать снова» |
| Система | ПРОИЗВОДИТЕЛЬНОСТЬ (fps, RAM, PSRAM), УСТРОЙСТВО (storage, battery, firmware, uptime), ПАМЯТЬ (two charts: columns = used, dashed red line = total, caption «свободно X из Y») |

## Status bar (`shell.c bar_layout`)

Time left. Right cluster: mic-off (orange), Wi-Fi **only when CONNECTED** (`OS_ICON_STATUS_WIFI`
at ≥ 3 bars, `OS_ICON_WIFI_2` at 2, `OS_ICON_WIFI_1` at ≤ 1), Bluetooth when on, bolt when
charging, percent, battery 41×18 (fill white; red at ≤ 20 %; green while charging).

## Design tokens

Tokens in `os.h` (`OS_COLOR_*`, `OS_SPACE_*`, `OS_MARGIN`, `OS_RADIUS_*`, `OS_TOUCH_MIN`);
`ui_kit.h` maps them and has `kit_screen`, `kit_caption`, `kit_group`, `kit_value_row`,
`kit_switch`, `kit_nav_row`, `kit_choice_row`, `kit_footer`. Never hard-code a token value;
greys exact in RGB565 (`docs/GUIDELINES.md`).

In-app navigation: `kit_nav_t` (`kit_nav_root/push/pop`) slides screens; wire
`os_app_t.back_gesture` to `kit_nav_gesture` for the drag-following back swipe (parallax 1/3 on
the screen below, pops past W/3 or a flick). Clear pushed-screen pointers in its `closed`
callback. Freeing a node releases sliders, pagers, scrolls, charts and animations (`*_forget`).
Every screen background swallows taps; a touch-grabbing widget requires
`scene_reachable(widget, x, y)`.

## WASM apps

Installed apps live in `apps/<id>/` (C + app.json) and run under WAMR (`docs/WASM.md`). They use
the same `os.h`/`ui_kit.h` and define `const os_app_t kvadra_app`. Only functions in `s_natives`
(`firmware/components/wasm/wasm_apps.c`) exist for them, including `os_node_chart`,
`os_chart_push` and `os_text_input`; Wi-Fi/BT are **not** exposed yet. Adding an os.h function
for apps means adding a native (handles, not pointers; validate everything).
`tools/build_firmware.sh` builds them into /storage. The repo currently ships none — the SDK
(`sdk/`) and `docs/WASM.md` are the reference; the smoke test checks the home screen has only the
built-in tiles.

## Workflow

Delegate component layout and bug fixes to `sonic` (`task` with `agent: "sonic"`) using a precise
spec — see skill `sonic-tasks`. Point the worker at its skill: `kit-layout` (layout/fixes),
`wasm-app-dev` (WASM/API), `assets` (icons/fonts), `radio-services` (Wi-Fi/BT),
`memory-budget` (buffers/stacks). Keep design, builds, smoke, screenshots and frame stats here.

## Done means

Build clean (the `Wrote ...flash_image.bin` line), smoke PASS (update it for changed flows),
frames reviewed with `tools/emu_capture.py`, radio/panel claims checked on the board
(`board-verify`), `PLAN.md` updated (Russian), README if structure changed.
