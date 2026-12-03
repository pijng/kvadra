#!/usr/bin/env python3
"""Generate the system fonts and icons as C data (4-bit alpha masks).

Fonts: Golos Text (SIL OFL, firmware/assets/fonts) rendered by FreeType at fixed sizes and
weights; Latin, Cyrillic and a few typographic symbols. Icons: Phosphor (MIT, firmware/assets/icons)
glyphs and a few drawn shapes, rendered at 4x and downsampled.

Usage: emulator/.venv/bin/python tools/gen_assets.py   (needs Pillow)
Writes firmware/components/os/include/os_assets.h and firmware/components/os/assets.c.
"""
import json
import os

from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FONT = os.path.join(ROOT, "firmware/assets/fonts/GolosText.ttf")
OUT_H = os.path.join(ROOT, "firmware/components/os/include/os_assets.h")
OUT_C = os.path.join(ROOT, "firmware/components/os/assets.c")

# (enum name, pixel size, weight). Sized for a desk gadget read from 50–70 cm (and in the hand):
# about 1.4x the iOS phone sizes measured in millimetres on this 315 ppi panel.
FONTS = [
    ("OS_FONT_CAPTION", 20, 500),   # section captions, small print, icon labels
    ("OS_FONT_STATUS", 22, 600),    # status bar
    ("OS_FONT_BODY", 26, 400),      # text, row labels, values
    ("OS_FONT_HEADLINE", 26, 600),  # buttons, "‹ Назад", compact titles
    ("OS_FONT_TITLE", 38, 700),     # large screen titles
    ("OS_FONT_LARGE", 64, 600),     # big numbers
]

CHARSET = ([chr(c) for c in range(0x20, 0x7F)] + [chr(c) for c in range(0x410, 0x450)] +
           ["Ё", "ё", "°", "«", "»", "—", "–", "−", "‹", "›", "…", "№", "•", "·", "×", "€", "₽"])

SS = 4  # icon supersampling


def a4(img):
    """L image -> list of rows of 4-bit alpha"""
    w, h = img.size
    px = img.load()
    return [[(px[x, y] * 15 + 127) // 255 for x in range(w)] for y in range(h)]


def pack(rows):
    """4-bit rows -> bytes, two pixels per byte (high nibble first), rows padded to whole bytes"""
    out = bytearray()
    for r in rows:
        if len(r) % 2:
            r = r + [0]
        for i in range(0, len(r), 2):
            out.append(r[i] << 4 | r[i + 1])
    return out


def render_font(size, weight):
    f = ImageFont.truetype(FONT, size)
    f.set_variation_by_axes([weight])
    ascent, descent = f.getmetrics()
    glyphs = []
    for ch in sorted(CHARSET, key=ord):
        adv = round(f.getlength(ch))
        x0, y0, x1, y1 = f.getbbox(ch, anchor="ls")
        w, h = max(0, x1 - x0), max(0, y1 - y0)
        rows = []
        if w and h:
            img = Image.new("L", (w, h), 0)
            ImageDraw.Draw(img).text((-x0, -y0), ch, font=f, fill=255, anchor="ls")
            rows = a4(img)
            # Trim empty edge rows (anti-aliasing margins of the bbox)
            while rows and not any(rows[0]):
                rows.pop(0)
                y0 += 1
            while rows and not any(rows[-1]):
                rows.pop()
            h = len(rows)
            if not h:
                w = 0
        glyphs.append((ord(ch), w, h, x0, y0, adv, rows))
    return ascent, descent, glyphs


# ---- icons: (name, width, height, draw(d, scale)) drawn white on black at SS x ----

# Phosphor icons (MIT, firmware/assets/icons): the font glyph centred in a size x size box
PHOSPHOR = {
    "regular": os.path.join(ROOT, "firmware/assets/icons/Phosphor.ttf"),
    "bold": os.path.join(ROOT, "firmware/assets/icons/Phosphor-Bold.ttf"),
    "fill": os.path.join(ROOT, "firmware/assets/icons/Phosphor-Fill.ttf"),
}
PHOSPHOR_CP = json.load(open(os.path.join(ROOT, "firmware/assets/icons/codepoints.json")))


def phosphor(name, style="fill", scale=1.0):
    """Draw function for a Phosphor glyph filling `scale` of the box"""
    def draw(d, s, w, h):
        size = int(min(w, h) * s * scale)
        f = ImageFont.truetype(PHOSPHOR[style], size)
        ch = chr(PHOSPHOR_CP[style][name])
        x0, y0, x1, y1 = f.getbbox(ch)
        d.text(((w * s - (x1 - x0)) / 2 - x0, (h * s - (y1 - y0)) / 2 - y0), ch, font=f, fill=255)
    return draw


def icon_battery(d, s, w, h):
    # Outline 30x14 plus a cap; the level is drawn by the system inside (x 3..27, y 3..11)
    d.rounded_rectangle([0.5 * s, 0.5 * s, 30 * s - 0.5 * s, 14 * s - 0.5 * s], radius=4 * s, outline=255,
                        width=int(1.4 * s))
    d.rounded_rectangle([31.2 * s, 4.5 * s, 33 * s, 9.5 * s], radius=1 * s, fill=255)


ICONS = [
    # status bar
    ("OS_ICON_STATUS_WIFI", 26, 26, phosphor("wifi-high", "bold")),
    ("OS_ICON_STATUS_BT", 24, 24, phosphor("bluetooth", "bold")),
    ("OS_ICON_STATUS_MIC_OFF", 24, 24, phosphor("microphone-slash")),
    ("OS_ICON_BATTERY", 33, 14, icon_battery),
    ("OS_ICON_BOLT", 16, 16, phosphor("lightning")),
    # control center buttons and sliders
    ("OS_ICON_WIFI", 36, 36, phosphor("wifi-high", "bold")),
    ("OS_ICON_BLUETOOTH", 36, 36, phosphor("bluetooth", "bold")),
    ("OS_ICON_MIC", 36, 36, phosphor("microphone")),
    ("OS_ICON_MIC_OFF", 36, 36, phosphor("microphone-slash")),
    ("OS_ICON_SUN", 34, 34, phosphor("sun")),
    ("OS_ICON_SPEAKER", 34, 34, phosphor("speaker-high")),
    # settings rows
    ("OS_ICON_SUN_SMALL", 24, 24, phosphor("sun-dim")),
    ("OS_ICON_SUN_LARGE", 30, 30, phosphor("sun")),
    ("OS_ICON_SPEAKER_SMALL", 24, 24, phosphor("speaker-low")),
    ("OS_ICON_SPEAKER_LARGE", 30, 30, phosphor("speaker-high")),
    ("OS_ICON_BACK", 28, 28, phosphor("caret-left", "bold", 0.9)),
    # app icons (on a 112 px tile)
    ("OS_ICON_GEAR", 64, 64, phosphor("gear-six")),
    ("OS_ICON_CHIP", 64, 64, phosphor("cpu")),
]


def render_icon(w, h, draw):
    img = Image.new("L", (w * SS, h * SS), 0)
    draw(ImageDraw.Draw(img), SS, w, h)
    return a4(img.resize((w, h), Image.LANCZOS))


def c_bytes(data, indent="    "):
    lines = []
    for i in range(0, len(data), 20):
        lines.append(indent + ", ".join(f"0x{b:02x}" for b in data[i:i + 20]) + ",")
    return "\n".join(lines)


def main():
    h_out = ["/* Generated by tools/gen_assets.py — do not edit. */", "#pragma once", "",
             "/* System fonts: Golos Text (SIL Open Font License 1.1) */", "typedef enum {"]
    h_out += [f"    {name},   /* {size} px, weight {weight} */" for name, size, weight in FONTS]
    h_out += ["    OS_FONT_COUNT", "} os_font_t;", "", "/* Monochrome icons (drawn in any colour) */",
              "typedef enum {"]
    h_out += [f"    {name},   /* {w}x{h} */" for name, w, h, _ in ICONS]
    h_out += ["    OS_ICON_COUNT", "} os_icon_t;", ""]

    c = ["/* Generated by tools/gen_assets.py — do not edit. */", '#include "assets.h"', ""]
    font_defs = []
    for name, size, weight in FONTS:
        ascent, descent, glyphs = render_font(size, weight)
        tag = name.lower()
        bitmap = bytearray()
        entries = []
        for cp, w, h, x, y, adv, rows in glyphs:
            entries.append(f"    {{ 0x{cp:04x}, {w}, {h}, {x}, {y}, {adv}, {len(bitmap)} }},")
            bitmap += pack(rows)
        c.append(f"static const uint8_t {tag}_bitmap[] = {{\n{c_bytes(bitmap)}\n}};")
        c.append(f"static const asset_glyph_t {tag}_glyphs[] = {{\n" + "\n".join(entries) + "\n};")
        font_defs.append(f"    [{name}] = {{ {ascent}, {descent}, {len(glyphs)}, {tag}_glyphs, {tag}_bitmap }},")
        print(f"{name}: {size}px w{weight}, {len(glyphs)} glyphs, {len(bitmap)} bytes")
    c.append("const asset_font_t asset_fonts[OS_FONT_COUNT] = {\n" + "\n".join(font_defs) + "\n};")
    c.append("")

    icon_defs = []
    for name, w, h, draw in ICONS:
        data = pack(render_icon(w, h, draw))
        tag = name.lower()
        c.append(f"static const uint8_t {tag}_bitmap[] = {{\n{c_bytes(data)}\n}};")
        icon_defs.append(f"    [{name}] = {{ {w}, {h}, {tag}_bitmap }},")
    c.append("const asset_icon_t asset_icons[OS_ICON_COUNT] = {\n" + "\n".join(icon_defs) + "\n};")

    with open(OUT_H, "w") as f:
        f.write("\n".join(h_out))
    with open(OUT_C, "w") as f:
        f.write("\n".join(c) + "\n")


if __name__ == "__main__":
    main()
