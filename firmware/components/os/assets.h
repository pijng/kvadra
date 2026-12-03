/* Font and icon data from tools/gen_assets.py: 4-bit alpha, two pixels per byte, high nibble first,
 * rows padded to whole bytes. */
#pragma once

#include <stdint.h>

#include "os_assets.h"

typedef struct {
    uint16_t cp;        /* code point */
    uint8_t w, h;       /* bitmap size */
    int8_t x, y;        /* bitmap offset from the pen position on the baseline */
    uint8_t adv;        /* pen advance */
    uint32_t off;       /* into the bitmap */
} asset_glyph_t;

typedef struct {
    uint8_t ascent, descent;
    uint16_t count;
    const asset_glyph_t *glyphs;    /* sorted by code point */
    const uint8_t *bitmap;
} asset_font_t;

typedef struct {
    uint8_t w, h;
    const uint8_t *bitmap;
} asset_icon_t;

extern const asset_font_t asset_fonts[OS_FONT_COUNT];
extern const asset_icon_t asset_icons[OS_ICON_COUNT];
extern const char *const asset_icon_names[OS_ICON_COUNT];
