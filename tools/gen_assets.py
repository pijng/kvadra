#!/usr/bin/env python3
"""Generate the system fonts and icons as C data (4-bit alpha masks).

Fonts: Golos Text (SIL OFL, firmware/assets/fonts) rendered by FreeType at fixed sizes and
weights; Latin, Cyrillic and a few typographic symbols. Icons: drawn here at 4x and downsampled.

Usage: emulator/.venv/bin/python tools/gen_assets.py   (needs Pillow)
Writes firmware/components/os/include/os_assets.h and firmware/components/os/assets.c.
"""
import os

from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FONT = os.path.join(ROOT, "firmware/assets/fonts/GolosText.ttf")
OUT_H = os.path.join(ROOT, "firmware/components/os/include/os_assets.h")
OUT_C = os.path.join(ROOT, "firmware/components/os/assets.c")

# (enum name, pixel size, weight)
FONTS = [
    ("OS_FONT_CAPTION", 15, 500),   # icon labels, small print
    ("OS_FONT_BODY", 19, 400),      # text
    ("OS_FONT_HEADLINE", 19, 600),  # status bar, buttons, list titles
    ("OS_FONT_TITLE", 28, 700),     # screen titles
    ("OS_FONT_LARGE", 48, 600),     # big numbers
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

def icon_wifi(d, s):
    w, h = 22 * s, 16 * s
    cx, cy = w / 2, h - 1.5 * s
    for r, start in ((15 * s, 0), (10 * s, 1), (5.2 * s, 2)):
        wd = int(2.6 * s)
        d.arc([cx - r, cy - r, cx + r, cy + r], 225, 315, fill=255, width=wd)
    d.ellipse([cx - 2 * s, cy - 2 * s, cx + 2 * s, cy + 2 * s], fill=255)


def icon_bt(d, s):
    w, h = 12 * s, 18 * s
    x0, x1, xm = 1.5 * s, w - 1.5 * s, w / 2 - 0.5 * s
    pts = [(x0, 5 * s), (x1, 13 * s), (xm, 17 * s), (xm, 1 * s), (x1, 5 * s), (x0, 13 * s)]
    d.line(pts, fill=255, width=int(1.9 * s), joint="curve")


def icon_battery(d, s):
    # Outline 25x13 plus a cap; the level is drawn by the system inside (x 3..22, y 3..10)
    d.rounded_rectangle([0.5 * s, 0.5 * s, 25 * s - 0.5 * s, 13 * s - 0.5 * s], radius=3.5 * s, outline=255,
                        width=int(1.3 * s))
    d.rounded_rectangle([26.2 * s, 4.5 * s, 28 * s, 8.5 * s], radius=1 * s, fill=255)


def icon_bolt(d, s):
    d.polygon([(6 * s, 0), (0.5 * s, 7 * s), (4 * s, 7 * s), (3 * s, 12 * s), (8.5 * s, 4.8 * s),
               (5 * s, 4.8 * s)], fill=255)


def icon_sun(size, ray_len, ray_w, core):
    def draw(d, s):
        import math
        c = size * s / 2
        r0, r1 = (core + 2.2) * s, (core + 2.2 + ray_len) * s
        for i in range(8):
            a = 2 * math.pi * i / 8
            d.line([(c + r0 * math.cos(a), c + r0 * math.sin(a)), (c + r1 * math.cos(a), c + r1 * math.sin(a))],
                   fill=255, width=int(ray_w * s))
        d.ellipse([c - core * s, c - core * s, c + core * s, c + core * s], fill=255)
    return draw


def icon_gear(d, s):
    import math
    c = 28 * s
    teeth, r_out, r_in = 8, 24 * s, 19 * s
    pts = []
    for i in range(teeth * 4):
        a = 2 * math.pi * i / (teeth * 4)
        r = r_out if i % 4 in (0, 1) else r_in
        pts.append((c + r * math.cos(a), c + r * math.sin(a)))
    d.polygon(pts, fill=255)
    d.ellipse([c - 8 * s, c - 8 * s, c + 8 * s, c + 8 * s], fill=0)


def icon_chip(d, s):
    d.rounded_rectangle([14 * s, 14 * s, 42 * s, 42 * s], radius=5 * s, outline=255, width=int(3.5 * s))
    d.rounded_rectangle([22 * s, 22 * s, 34 * s, 34 * s], radius=2 * s, fill=255)
    for i in range(3):
        p = (20 + 8 * i) * s
        for a, b in (((p, 6 * s), (p, 14 * s)), ((p, 42 * s), (p, 50 * s)),
                     ((6 * s, p), (14 * s, p)), ((42 * s, p), (50 * s, p))):
            d.line([a, b], fill=255, width=int(3 * s))


ICONS = [
    ("OS_ICON_WIFI", 22, 16, icon_wifi),
    ("OS_ICON_BLUETOOTH", 12, 18, icon_bt),
    ("OS_ICON_BATTERY", 29, 13, icon_battery),
    ("OS_ICON_BOLT", 9, 12, icon_bolt),
    ("OS_ICON_GEAR", 56, 56, icon_gear),
    ("OS_ICON_CHIP", 56, 56, icon_chip),
    ("OS_ICON_SUN_SMALL", 18, 18, icon_sun(18, 2.2, 1.6, 3.6)),
    ("OS_ICON_SUN_LARGE", 26, 26, icon_sun(26, 3.6, 2.0, 5.4)),
]


def render_icon(w, h, draw):
    img = Image.new("L", (w * SS, h * SS), 0)
    draw(ImageDraw.Draw(img), SS)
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
