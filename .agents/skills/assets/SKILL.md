---
name: assets
description: Add or change AMOLED-2.16 fonts, glyphs and icons — the gen_assets.py pipeline (Golos Text, 4-bit masks), adding characters or sizes, drawing new monochrome icons. Use when text shows '?' boxes, a new icon or font size is needed, or the font looks wrong.
---

# Fonts and icons

Generated C data, never edited by hand:
`tools/gen_assets.py` → `firmware/components/os/assets.c` + `os/include/os_assets.h`.

```bash
emulator/.venv/bin/python tools/gen_assets.py   # needs Pillow (in emulator/.venv)
tools/build_firmware.sh
```

## Fonts

- Source: `firmware/assets/fonts/GolosText.ttf` (variable weight 400–900, SIL OFL 1.1, license
  in `OFL.txt` next to it). Chosen by the user; keep it.
- `FONTS` table (sized for a desk gadget seen from 50–70 cm, ~1.4x phone sizes in mm):
  CAPTION 20/500, STATUS 22/600, BODY 26/400, HEADLINE 26/600, TITLE 38/700, LARGE 64/600.
  Adding a size costs flash (LARGE alone ~145 KB). Line height at runtime: `os_font_height()`.
- `CHARSET`: ASCII, Cyrillic А–я, Ёё and listed symbols (° « » — – − ‹ › … № • · × € ₽).
  Characters outside it render as `?` — add them here and regenerate.
- Glyphs: FreeType at the exact size, 4-bit alpha, positioned on the baseline; text nodes take
  UTF-8. Do not scale fonts at runtime — add a size instead.
- If text looks broken in the emulator, first check the screenshot (`shot`) at 1:1: the firmware
  output is exact; window scaling lives in the emulator (`co5300.c` area resampling, Retina `hidpi`).

## Icons

- **Phosphor** (MIT) fonts in `firmware/assets/icons/` (Regular, Bold, Fill + `LICENSE`);
  `codepoints.json` maps names to code points (extracted from the package CSS; to add a name,
  take it from `@phosphor-icons/web` `src/<weight>/style.css`).
- `ICONS` table: enum, box size, draw function — `phosphor(name, weight, scale)` centres the
  glyph in the box; a few shapes are drawn by hand (`icon_battery`). Rendered at 4x, LANCZOS down
  to a 4-bit mask, tinted at draw time (`os_node_icon(..., color)`); `os_icon_size()` at runtime.
- Weights: Bold for line glyphs (Wi‑Fi arcs, Bluetooth, chevrons), Fill for solid ones
  (microphone, sun, speaker, app glyphs). Regular is too thin at these sizes.
- One enum per size: status bar 24–26, Control Center 34–36, rows 24–30, app glyphs 64.
- Check new icons in a contact sheet before building (render `ICONS` with PIL), then in the UI.
