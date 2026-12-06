---
name: assets
description: Add or change AMOLED-2.16 fonts, glyphs and icons — the gen_assets.py pipeline (Golos Text, 4-bit masks), adding characters or sizes, adding Phosphor icons by codepoint. Use when text shows '?' boxes, a new icon or font size is needed, or the font looks wrong.
---

# Fonts and icons

Generated C data, never edited by hand:
`tools/gen_assets.py` → `firmware/components/os/assets.c` + `os/include/os_assets.h`.

```bash
emulator/.venv/bin/python tools/gen_assets.py   # needs Pillow (in emulator/.venv)
tools/build_firmware.sh
```

Regeneration is deterministic: after adding entries the diff contains only those entries; churn
elsewhere means the generator or an input changed, not the build.

## Fonts

- Source: `firmware/assets/fonts/GolosText.ttf` (variable weight 400–900, SIL OFL 1.1, license
  in `OFL.txt` next to it). Chosen by the user; keep it.
- `FONTS` table (sized for a desk gadget seen from 50–70 cm, ~1.4x phone sizes in mm):
  CAPTION 20/500, STATUS 22/600, BODY 26/400, HEADLINE 26/600, SUBTITLE 32/600, TITLE 38/700,
  LARGE 64/600. One size per role: no runtime scaling anywhere — icons blit 1:1 and text is a
  pre-rendered mask. Adding a size costs flash (LARGE alone ~145 KB). Line height at runtime:
  `os_font_height()`.
- `CHARSET`: ASCII, Cyrillic А–я, Ёё and listed symbols (° « » — – − ‹ › … № • · × € ₽).
  Characters outside it render as `?` — add them here and regenerate.
- Glyphs: FreeType at the exact size, 4-bit alpha, positioned on the baseline; text nodes take
  UTF-8. If a screen needs another size, add it to the table — do not scale.
- If text looks broken in the emulator, first check the screenshot (`shot`) at 1:1: the firmware
  output is exact; window scaling lives in the emulator (`co5300.c` area resampling, Retina `hidpi`).

## Icons

- **Phosphor** (MIT) fonts in `firmware/assets/icons/` (Regular, Bold, Fill + `LICENSE`).
  `codepoints.json` maps name → code point per weight (`bold`/`fill`/`regular`, decimal values).
- `ICONS` table: enum, box size, draw function — `phosphor(name, weight, scale)` centres the
  glyph in the box; a few shapes are drawn by hand (`icon_battery`). Rendered at 4x, LANCZOS down
  to a 4-bit mask, tinted at draw time (`os_node_icon(..., color)`); `os_icon_size()` at runtime.
- Weights: Bold for line glyphs (Wi‑Fi arcs, Bluetooth, chevrons), Fill for solid ones
  (microphone, sun, speaker, app glyphs). Regular is too thin at these sizes.
- One enum per size: status bar 24–26, Control Center 34–36, rows 24–30, app glyphs 64.
- Weather has two parallel sets in the same order: `OS_ICON_W_SUN`..`OS_ICON_W_DRIZZLE` at 26 px
  and the same names with `_LARGE` at 36 px. `lock.c` static-asserts that both stay contiguous,
  so a new condition goes into both sets. AOD uses the large set, the lock screen and rows the
  small one.

### Add a Phosphor glyph (codepoint recipe)

1. Fetch the package CSS for the weight you will draw with and read the content code point:

```bash
curl -s https://unpkg.com/@phosphor-icons/web@2.1.1/src/bold/style.css \
  | grep -A1 '^\.ph-bold\.ph-cloud:before'
# .ph-bold.ph-cloud:before { content: "\e1aa"; }
```

2. Convert to decimal and add the name under that weight in
   `firmware/assets/icons/codepoints.json` (same names appear in all weight maps; add each weight
   you use):

```bash
python3 -c 'print(int("e1aa", 16))'      # 57770
```

   The selector is `.ph-bold.ph-<name>` for Bold, `.ph-fill.ph-<name>` for Fill and
   `.ph.ph-<name>` for Regular.

3. Add an `ICONS` entry in `tools/gen_assets.py`, naming the box size and weight:

```python
("OS_ICON_CLOUD", 26, 26, phosphor("cloud", "bold")),
```

4. Regenerate `emulator/.venv/bin/python tools/gen_assets.py`, rebuild, and check the icon in a
   contact sheet / screenshot before claiming it looks right.

The bundled codepoint table was checked against the TTFs with this recipe; a missing name fails
`gen_assets.py` with `KeyError` — fetch it rather than inventing a code point.
