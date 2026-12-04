---
name: kit-layout
description: Implement a screen, component or UI fix in Kvadra from a parent's spec — system apps (firmware/components/apps), ui_kit.h helpers, os.h nodes — with exact coordinates and a coordinate report. Use when a task says "layout", "свёрстай", "component", "fix in shell/kit/app" and gives target files and acceptance.
---

# Layout and fixes in the Kvadra UI kit

You implement; the parent designs, builds and verifies (emulator, screenshots, frame times).
Unless the task says otherwise: **do not run builds, tests, the emulator or formatters**.

## Read first (only what the task touches)

- `docs/GUIDELINES.md` — rules (Russian): screen zones, tokens, type scale, components.
- `firmware/components/apps/ui_kit.h` — helpers and `KIT_*` geometry; check real signatures before use.
- `firmware/components/os/include/os.h` — the node API and tokens (`OS_COLOR_*`, `OS_SPACE_*`,
  `OS_RADIUS_*`, `OS_TOUCH_MIN`, fonts `OS_FONT_*`, icons `OS_ICON_*` in `os_assets.h`).
- A sibling as the style reference: `apps/settings.c` (navigation, groups, switches, sliders),
  `apps/system.c` (value rows), `apps/launcher.c`.

## Geometry facts

- Screen 480×480. Safe area y 48..452 (status bar above, home indicator below).
- `kit_screen` / `kit_nav_root` / `kit_nav_push` return a page in screen coordinates at scroll 0;
  the large title is at y 94; first group at `KIT_CONTENT_Y` (192, with a section caption) or
  `KIT_LIST_Y` (160, without). Rows `KIT_ROW_H` 68; between groups `KIT_SECTION_GAP` 52 (plus
  footer height when a `kit_footer` is under the group).
- Margins: `KIT_MARGIN` (20) screen edge → group, `KIT_INSET` (16) group edge → text.
- Text node y = top of the line; height `os_font_height(font)`; centre text in a box with
  `KIT_CENTER(font, y, h)`. Icons: `os_icon_size()`; centre as `(box - size) / 2`.
- Touch targets ≥ 56 px (`OS_TOUCH_MIN`); a whole row is the tap target (invisible rect,
  opacity 0, with `os_node_on_tap`). Nothing interactive closer than 20 px to the left edge.
- Content must end above y 452 unless the page scrolls (it does inside `kit_screen`), but the
  first screenful should show the important rows.

## Rules

- Tokens only: no raw colours/sizes a token covers; greys must be exact in RGB565.
- One line of text per node; Russian UI strings, English comments; C11, 4-space indent,
  braces on the same line, `(void)param` for unused params; must compile with
  `-Wall -Wextra -Werror`.
- Screens of an app with navigation: pointers to nodes of a pushed screen are cleared in its
  `closed` callback; `kit_switch_set` / `os_slider_set` must tolerate cleared pointers.
- No new widgets built from rectangles if the kit has one; if something is missing, say so in
  the report instead of improvising a second convention.
- Stay inside the files named in the task.

## Report (always)

- Files changed.
- **Coordinates** of every interactive element and key text: centre (x, y) and box; the parent
  uses them for taps in the smoke test and screenshot checks.
- Deviations from the spec and why. A syntax check (`clang -fsyntax-only -std=c11 -Wall -Wextra
  -Werror -I firmware/components/os/include -I firmware/components/apps -I sdk/include file.c`)
  is allowed and welcome; say if you ran it.
