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
    ("OS_FONT_SUBTITLE", 32, 600),  # the AOD weather reading, between the date and a title
    ("OS_FONT_TITLE", 38, 700),     # large screen titles
    ("OS_FONT_LARGE", 64, 600),     # big numbers
    ("OS_FONT_CLOCK", 136, 600, "0123456789: "),  # lock screen clock (digits only)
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


def render_font(size, weight, charset=None):
    f = ImageFont.truetype(FONT, size)
    f.set_variation_by_axes([weight])
    ascent, descent = f.getmetrics()
    glyphs = []
    for ch in sorted(charset or CHARSET, key=ord):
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
    # 41x18: rounded 38x18 body with a 1.6 px outline and a 2.5x7 cap on the right;
    # the level is drawn by the system inside the body (x 3..35, y 3..15)
    d.rounded_rectangle([0.5 * s, 0.5 * s, 37.5 * s, 17.5 * s], radius=5 * s, outline=255,
                        width=int(1.6 * s))
    d.rounded_rectangle([38 * s, 5.5 * s, 40.5 * s, 12.5 * s], radius=1 * s, fill=255)


ICONS = [
    # status bar
    ("OS_ICON_STATUS_WIFI", 26, 26, phosphor("wifi-high", "bold")),
    ("OS_ICON_STATUS_BT", 24, 24, phosphor("bluetooth", "bold")),
    ("OS_ICON_STATUS_MIC_OFF", 24, 24, phosphor("microphone-slash")),
    ("OS_ICON_BATTERY", 41, 18, icon_battery),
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
    # settings: row plaque glyphs (on a 40 px tile), chevron, check mark
    ("OS_ICON_ROW_WIFI", 26, 26, phosphor("wifi-high", "bold")),
    ("OS_ICON_ROW_BT", 26, 26, phosphor("bluetooth", "bold")),
    ("OS_ICON_ROW_DISPLAY", 26, 26, phosphor("sun")),
    ("OS_ICON_ROW_SOUND", 26, 26, phosphor("speaker-high")),
    ("OS_ICON_ROW_LOCK", 26, 26, phosphor("lock-simple")),
    ("OS_ICON_ROW_INFO", 26, 26, phosphor("info")),
    ("OS_ICON_CHEVRON", 22, 22, phosphor("caret-right", "bold", 0.8)),
    ("OS_ICON_CHECK", 26, 26, phosphor("check", "bold")),
    # power menu
    ("OS_ICON_POWER", 36, 36, phosphor("power", "bold")),
    ("OS_ICON_RESTART", 36, 36, phosphor("arrow-clockwise", "bold")),
    ("OS_ICON_CLOSE", 32, 32, phosphor("x", "bold")),
    # buttons in apps
    ("OS_ICON_PLUS", 36, 36, phosphor("plus", "bold")),
    ("OS_ICON_MINUS", 36, 36, phosphor("minus", "bold")),
    # keyboard and text fields
    ("OS_ICON_KEY_BACKSPACE", 28, 28, phosphor("backspace", "bold")),
    ("OS_ICON_KEY_SHIFT", 26, 26, phosphor("arrow-fat-up", "bold")),
    ("OS_ICON_KEY_LANG", 26, 26, phosphor("globe", "bold")),
    ("OS_ICON_EYE", 26, 26, phosphor("eye", "bold")),
    ("OS_ICON_EYE_OFF", 26, 26, phosphor("eye-slash", "bold")),
    # Wi-Fi signal 1..3 bars (lists and the status bar) and the lock of secured networks
    ("OS_ICON_WIFI_1", 26, 26, phosphor("wifi-low", "bold")),
    ("OS_ICON_WIFI_2", 26, 26, phosphor("wifi-medium", "bold")),
    ("OS_ICON_WIFI_3", 26, 26, phosphor("wifi-high", "bold")),
    ("OS_ICON_LOCK_SMALL", 18, 18, phosphor("lock-simple", "fill")),
    # app icons (on a 112 px tile)
    ("OS_ICON_GEAR", 64, 64, phosphor("gear-six")),
    ("OS_ICON_CHIP", 64, 64, phosphor("cpu")),
    ("OS_ICON_HASH", 64, 64, phosphor("hash", "bold")),
    ("OS_ICON_CLOCK", 64, 64, phosphor("clock", "fill")),
    ("OS_ICON_ALARM_SMALL", 26, 26, phosphor("alarm", "bold")),
    ("OS_ICON_TRASH", 26, 26, phosphor("trash", "bold")),
    # weather (lock screen line: 26 px; a future widget: 64 px)
    ("OS_ICON_W_SUN", 26, 26, phosphor("sun", "bold")),
    ("OS_ICON_W_MOON", 26, 26, phosphor("moon-stars", "bold")),
    ("OS_ICON_W_PARTLY", 26, 26, phosphor("cloud-sun", "bold")),
    ("OS_ICON_W_CLOUD", 26, 26, phosphor("cloud", "bold")),
    ("OS_ICON_W_FOG", 26, 26, phosphor("cloud-fog", "bold")),
    ("OS_ICON_W_RAIN", 26, 26, phosphor("cloud-rain", "bold")),
    ("OS_ICON_W_SNOW", 26, 26, phosphor("cloud-snow", "bold")),
    ("OS_ICON_W_STORM", 26, 26, phosphor("cloud-lightning", "bold")),
    ("OS_ICON_W_DRIZZLE", 26, 26, phosphor("drop", "bold")),
    # the same weather set larger, for the always-on display (36 px)
    ("OS_ICON_W_SUN_LARGE", 36, 36, phosphor("sun", "bold")),
    ("OS_ICON_W_MOON_LARGE", 36, 36, phosphor("moon-stars", "bold")),
    ("OS_ICON_W_PARTLY_LARGE", 36, 36, phosphor("cloud-sun", "bold")),
    ("OS_ICON_W_CLOUD_LARGE", 36, 36, phosphor("cloud", "bold")),
    ("OS_ICON_W_FOG_LARGE", 36, 36, phosphor("cloud-fog", "bold")),
    ("OS_ICON_W_RAIN_LARGE", 36, 36, phosphor("cloud-rain", "bold")),
    ("OS_ICON_W_SNOW_LARGE", 36, 36, phosphor("cloud-snow", "bold")),
    ("OS_ICON_W_STORM_LARGE", 36, 36, phosphor("cloud-lightning", "bold")),
    ("OS_ICON_W_DRIZZLE_LARGE", 36, 36, phosphor("drop", "bold")),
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
    h_out += [f"    {name},   /* {f[0]} px, weight {f[1]} */" for name, *f in FONTS]
    h_out += ["    OS_FONT_COUNT", "} os_font_t;", "", "/* Monochrome icons (drawn in any colour) */",
              "typedef enum {"]
    h_out += [f"    {name},   /* {w}x{h} */" for name, w, h, _ in ICONS]
    h_out += ["    OS_ICON_COUNT", "} os_icon_t;", ""]

    c = ["/* Generated by tools/gen_assets.py — do not edit. */", '#include "assets.h"', ""]
    font_defs = []
    for name, size, weight, *charset in FONTS:
        ascent, descent, glyphs = render_font(size, weight, charset[0] if charset else None)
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
    # Names for installed apps' manifests ("icon": "chip" -> OS_ICON_CHIP)
    names = ",\n".join(f'    "{name[len("OS_ICON_"):].lower()}"' for name, *_ in ICONS)
    c.append("const char *const asset_icon_names[OS_ICON_COUNT] = {\n" + names + ",\n};")

    with open(OUT_H, "w") as f:
        f.write("\n".join(h_out))
    with open(OUT_C, "w") as f:
        f.write("\n".join(c) + "\n")


if __name__ == "__main__":
    main()
