---
name: kit-layout
description: Implement a Kvadra screen, component or UI fix from a parent's spec — system apps (firmware/components/apps), ui_kit.h helpers, os.h nodes — with exact coordinates and a coordinate report. Use when a task says "layout", "свёрстай", "component", "fix in shell/kit/app" and names target files and acceptance.
---

# Layout and fixes in the Kvadra UI kit

You implement; the parent designs, builds and verifies (emulator, screenshots, frame times).
Unless the task says otherwise: **do not run builds, tests, the emulator or formatters**.

## Read first (only what the task touches)

- `docs/GUIDELINES.md` — rules (Russian): screen zones, tokens, type scale, components.
- `firmware/components/apps/ui_kit.h` — helpers and `KIT_*` geometry; check real signatures.
- `firmware/components/os/include/os.h` — node API and tokens (`OS_COLOR_*`, `OS_SPACE_*`,
  `OS_RADIUS_*`, `OS_TOUCH_MIN`, fonts, icons in `os_assets.h`).
- Style reference: `apps/settings.c` (nav, Wi-Fi/BT lists, charts, switches, text input) and
  `apps/launcher.c`. There is no `apps/system.c` any more.

## Geometry facts

- Screen 480×480. Safe area y 48..452 (status bar above, home indicator below).
- `kit_screen` / `kit_nav_root` / `kit_nav_push` return a page in screen coordinates at scroll 0;
  the large title is at y 94; first group at `KIT_CONTENT_Y` (192, with a caption) or
  `KIT_LIST_Y` (160, without). Rows `KIT_ROW_H` 68; between groups `KIT_SECTION_GAP` 52 (plus the
  footer height when a `kit_footer` is under the group).
- Margins: `KIT_MARGIN` (20) screen edge → group, `KIT_INSET` (16) group edge → text.
- Text node y = top of the line; height `os_font_height(font)`; centre text in a box with
  `KIT_CENTER(font, y, h)`. Icons: `os_icon_size()`; centre as `(box - size) / 2`.
- Touch targets ≥ 56 px (`OS_TOUCH_MIN`); a whole row is the tap target (invisible rect, opacity
  0, `os_node_on_tap`). Nothing interactive closer than 20 px to the left edge.
- Home gesture zone: the shell takes every touch at y ≥ `OS_SCREEN_H - HOME_ZONE` (440) before
  the app sees it. Nothing tappable may sit below 440 — keep the last button's bottom ≤ 440, or
  use `kit_nav_push_compact` / a shorter layout. This once made the update install button
  unreachable.
- Content must end above y 452 unless the page scrolls (it does inside `kit_screen`), but the
  first screenful should show the important rows.

## Back header (comes from `kit_screen_in`)

Do not hand-place a back link. `kit_screen_in` shortens the label to «Назад» and then to the
chevron alone when it would reach the centred compact title (gap 12 px); the tap area stays at
least 100 px wide. Give the correct previous screen title so the label is right.

## Compact screens

`kit_nav_push_compact(nav, title, closed)` is `kit_nav_push` without the large title: same
push/pop animation and `closed` callback, the header keeps «‹ Назад» and the title on one line,
and the first group goes at `KIT_COMPACT_Y` (120). Use it for short screens that must fit one
page — the update screen has one group and its install button ends above 440.

## Rules

- Tokens only: no raw colours/sizes a token covers; greys must be exact in RGB565.
- One line of text per node; Russian UI strings, English comments; C11, 4-space indent, braces
  on the same line, `(void)param` for unused params; must compile with `-Wall -Wextra -Werror`.
- Screens with navigation: pointers to pushed-screen nodes are cleared in its `closed` callback;
  `kit_switch_set` / `os_slider_set` must tolerate cleared pointers.
- No new widgets built from rectangles if the kit has one; if something is missing, say so in
  the report instead of improvising a second convention.
- Stay inside the files named in the task.

## Chart card

Copy `chart_card` in `apps/settings.c`: a group card at `KIT_MARGIN`, width
`OS_SCREEN_W - 2*KIT_MARGIN`, radius `OS_RADIUS_M`; caption line 10 px below the top (25 px
high), then 7 px gap, a 96 px chart, 12 px bottom. The chart spans the card minus `CHART_INSET`
(12) on each side and uses `os_node_chart(page, ..., MEM_POINTS, min, max, color)` with `0..total`.
Once per second set the caption «свободно X из Y» (columns show used; a dashed red line marks the total, scale 10 % above it) and call `os_chart_push`.

## Text input (`os_text_input`)

Call from a tap handler; the sheet owns the touch input while open.

```c
os_text_input(title, initial, secret, done_label, cb, ctx);
```

- `cb` runs on the UI task after the sheet has slid away; `text` is valid only during the call
  — copy it. Empty text leaves the done action inactive; `secret=true` shows dots + eye.
- One sheet at a time (a second call is ignored); max 63 bytes of UTF-8.
- Built-in layout: «Отмена» (60, 72) / done (400, 72), title line y 100..132, field (20, 142)
  440×56, key panel from y 210, rows at y 222 / 286 / 350 / 414, keys 56 high.

## List row with right-side icons (Wi-Fi network row)

Right-aligned from `OS_SCREEN_W - KIT_MARGIN - KIT_INSET`: signal bars first
(`OS_ICON_WIFI_1/2/3` by RSSI), then a lock (`OS_ICON_LOCK_SMALL`) if the network is secure,
8 px gaps. Fit the SSID to the remaining width (copy `fit_text` from `settings.c`; it ellipsizes
by pixels). The whole row is the tap target; no chevron on network rows. The same right-to-left
cluster works for any row with status icons; plain values use `kit_value_row`.

## UTF-8 buffers

Russian is 2 bytes per character. A buffer for a phrase plus a 32-byte SSID needs 96+ bytes;
`snprintf` of an unbounded `%s` is flagged by `-Werror=format-truncation`. Size by bytes, use
`memcpy` when the input length is already checked, or a pixel-fitting helper like `fit_text` for
display-only strings.

## Report (always)

- Files changed.
- **Coordinates** of every interactive element and key text: centre (x, y) and box; the parent
  uses them for taps in the smoke test and screenshot checks.
- Deviations from the spec and why. A syntax check (`clang -fsyntax-only -std=c11 -Wall -Wextra
  -Werror -I firmware/components/os/include -I firmware/components/apps -I sdk/include file.c`,
  or the xtensa command in `sonic-tasks`) is allowed; say if you ran it.
