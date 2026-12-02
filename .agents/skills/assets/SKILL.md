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
- `FONTS` table: enum name, pixel size, weight. Current: CAPTION 15/500, BODY 19/400,
  HEADLINE 19/600, TITLE 28/700, LARGE 48/600. Adding a size costs flash (LARGE alone ~80 KB).
- `CHARSET`: ASCII, Cyrillic А–я, Ёё and listed symbols (° « » — – − ‹ › … № • · × € ₽).
  Characters outside it render as `?` — add them here and regenerate.
- Glyphs: FreeType at the exact size, 4-bit alpha, positioned on the baseline; text nodes take
  UTF-8. Do not scale fonts at runtime — add a size instead.
- If text looks broken in the emulator, first check the screenshot (`shot`) at 1:1: the firmware
  output is exact; window scaling lives in the emulator (`co5300.c` area resampling, Retina `hidpi`).

## Icons

- `ICONS` table: enum name, size, draw function. Drawn white on black at 4× (`SS`) with Pillow
  `ImageDraw`, downsampled with LANCZOS to a 4-bit mask; tinted at draw time (`os_node_icon(..., color)`).
- Keep stroke widths ≥ 1.5 px at the final size; check the result in a screenshot.
- App icons: 56×56 glyph centred on a 104 px rounded tile (launcher draws the tile).
