/*
 * Retained scene: a tree of groups, rectangles, texts, icons, images and glass.
 *
 * Nodes live in PSRAM. Any change marks the node dirty; scene_prepare() turns dirty nodes into
 * damaged rows (where the node was drawn last time and where it is now) and fixes the absolute
 * geometry used by rendering and hit testing until the next prepare. Rendering only reads the
 * tree, so two cores can draw two halves of a band at once.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "assets.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "os_internal.h"
#include "os_system.h"

#define W OS_SCREEN_W
#define H OS_SCREEN_H

typedef enum { NODE_GROUP, NODE_RECT, NODE_TEXT, NODE_ICON, NODE_IMAGE, NODE_GLASS } node_kind_t;

typedef struct {
    int16_t x0, y0, x1, y1;     /* exclusive end */
} box_t;

struct os_node {
    uint8_t kind;
    bool visible;
    bool watched;               /* os_node_watch: report when freed */
    bool dirty;
    uint8_t opacity;
    uint8_t font;               /* text */
    uint8_t align;              /* text */
    uint8_t icon;               /* icon */
    int16_t sw, sh;             /* image: source size (drawn scaled to w x h) */
    int16_t x, y, w, h, radius;
    os_color_t color;
    char *text;
    const uint16_t *pixels;     /* image: sw x sh, panel byte order */
    os_tap_cb_t tap;
    void *tap_ctx;
    os_node_t *parent, *first, *last, *prev, *next;

    /* Frame state from scene_prepare() */
    int16_t ax, ay;             /* absolute origin */
    bool shown;                 /* visible including all ancestors */
    box_t box;                  /* where it is drawn now */
    box_t drawn;                /* where it was drawn last frame */
    bool drawn_valid;
    bool clips;                 /* group: children are cut to (x, y, w, h) */
    box_t vis;                  /* box cut by the clipping groups above: what is really drawn */
    box_t clip;                 /* clip region for the children (screen when none) */
};

static os_node_t s_root = { .kind = NODE_GROUP, .visible = true, .dirty = true, .opacity = 255 };
static damage_t s_pending;      /* damage from destroyed nodes */
static const uint16_t *s_glass[2]; /* blurred wallpaper 240x240 (scale 2): backdrop, raised */

/* 4-bit coverage -> 0..32 blend alpha */
static const uint8_t A4_TO_A32[16] = { 0, 2, 4, 6, 9, 11, 13, 15, 17, 19, 21, 23, 26, 28, 30, 32 };

void damage_add(damage_t *dmg, int y0, int y1)
{
    y0 = y0 < 0 ? 0 : y0;
    y1 = y1 > H ? H : y1;
    if (y0 >= y1) {
        return;
    }
    if (dmg->y1 <= dmg->y0) {
        dmg->y0 = y0;
        dmg->y1 = y1;
        return;
    }
    dmg->y0 = y0 < dmg->y0 ? y0 : dmg->y0;
    dmg->y1 = y1 > dmg->y1 ? y1 : dmg->y1;
}

os_node_t *scene_root(void)
{
    return &s_root;
}

void scene_set_glass(const uint16_t *backdrop, const uint16_t *raised)
{
    s_glass[0] = backdrop;
    s_glass[1] = raised;
}

/* ---- tree ---- */

static os_node_t *node_new(os_node_t *parent, node_kind_t kind, int x, int y)
{
    os_node_t *n = heap_caps_calloc(1, sizeof(*n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!n) {
        return NULL;
    }
    n->kind = kind;
    n->visible = true;
    n->dirty = true;
    n->opacity = 255;
    n->x = x;
    n->y = y;
    if (!parent) {
        parent = &s_root;
    }
    n->parent = parent;
    n->prev = parent->last;
    if (parent->last) {
        parent->last->next = n;
    } else {
        parent->first = n;
    }
    parent->last = n;
    return n;
}

os_node_t *os_node_group(os_node_t *parent, int x, int y)
{
    return node_new(parent, NODE_GROUP, x, y);
}

os_node_t *os_node_rect(os_node_t *parent, int x, int y, int w, int h, int radius, os_color_t color)
{
    os_node_t *n = node_new(parent, NODE_RECT, x, y);
    if (n) {
        n->w = w;
        n->h = h;
        n->radius = radius;
        n->color = color;
    }
    return n;
}

os_node_t *os_node_text(os_node_t *parent, int x, int y, os_font_t font, os_align_t align, os_color_t color,
                        const char *text)
{
    os_node_t *n = node_new(parent, NODE_TEXT, x, y);
    if (n) {
        n->font = font < OS_FONT_COUNT ? font : OS_FONT_BODY;
        n->align = align;
        n->color = color;
        n->text = strdup(text ? text : "");
    }
    return n;
}

os_node_t *os_node_icon(os_node_t *parent, int x, int y, os_icon_t icon, os_color_t color)
{
    os_node_t *n = node_new(parent, NODE_ICON, x, y);
    if (n) {
        n->icon = icon < OS_ICON_COUNT ? icon : 0;
        n->w = asset_icons[n->icon].w;
        n->h = asset_icons[n->icon].h;
        n->color = color;
    }
    return n;
}

os_node_t *os_node_glass_raised(os_node_t *parent, int x, int y, int w, int h, int radius)
{
    os_node_t *n = os_node_glass(parent, x, y, w, h, radius);
    if (n) {
        n->icon = 1;    /* tone */
    }
    return n;
}

os_node_t *os_node_glass(os_node_t *parent, int x, int y, int w, int h, int radius)
{
    os_node_t *n = node_new(parent, NODE_GLASS, x, y);
    if (n) {
        n->w = w;
        n->h = h;
        n->radius = radius;
    }
    return n;
}

os_node_t *scene_image(os_node_t *parent, int x, int y, int w, int h, int sw, int sh, const uint16_t *pixels)
{
    os_node_t *n = node_new(parent, NODE_IMAGE, x, y);
    if (n) {
        n->w = w;
        n->h = h;
        n->sw = sw;
        n->sh = sh;
        n->pixels = pixels;
    }
    return n;
}

void scene_image_set(os_node_t *n, const uint16_t *pixels, int sw, int sh)
{
    if (n->pixels != pixels || n->sw != sw || n->sh != sh) {
        n->pixels = pixels;
        n->sw = sw;
        n->sh = sh;
        n->dirty = true;
    }
}

void scene_set_radius(os_node_t *n, int radius)
{
    if (n->radius != radius) {
        n->radius = radius;
        n->dirty = true;
    }
}

void scene_box(const os_node_t *n, int *x, int *y, int *w, int *h)
{
    *x = n->box.x0;
    *y = n->box.y0;
    *w = n->box.x1 - n->box.x0;
    *h = n->box.y1 - n->box.y0;
}

/* Set the parent-relative position without cancelling a running animation (anim_step uses it) */
void scene_set_pos_raw(os_node_t *n, int x, int y)
{
    if (n->x != x || n->y != y) {
        n->x = x;
        n->y = y;
        n->dirty = true;
    }
}

void os_node_set_pos(os_node_t *n, int x, int y)
{
    anim_forget(n);     /* an explicit position wins over a running animation */
    scene_set_pos_raw(n, x, y);
}

void os_node_set_size(os_node_t *n, int w, int h)
{
    if (n->kind != NODE_TEXT && n->kind != NODE_ICON && (n->w != w || n->h != h)) {
        n->w = w;
        n->h = h;
        n->dirty = true;
    }
}

void os_node_set_color(os_node_t *n, os_color_t color)
{
    if (n->color != color) {
        n->color = color;
        n->dirty = true;
    }
}

void os_node_set_text(os_node_t *n, const char *text)
{
    if (n->kind != NODE_TEXT || !strcmp(n->text, text)) {
        return;
    }
    char *copy = strdup(text);
    if (copy) {
        free(n->text);
        n->text = copy;
        n->dirty = true;
    }
}

void os_node_set_visible(os_node_t *n, bool visible)
{
    if (n->visible != visible) {
        n->visible = visible;
        n->dirty = true;
    }
}

void os_node_set_opacity(os_node_t *n, uint8_t opacity)
{
    if (n->opacity != opacity) {
        n->opacity = opacity;
        n->dirty = true;
    }
}

void scene_pos(const os_node_t *n, int *x, int *y)
{
    *x = n->x;
    *y = n->y;
}

void scene_origin(const os_node_t *n, int *x, int *y)
{
    *x = n->ax;
    *y = n->ay;
}

void os_node_on_tap(os_node_t *n, os_tap_cb_t cb, void *ctx)
{
    n->tap = cb;
    n->tap_ctx = ctx;
}

bool scene_shown(const os_node_t *n)
{
    return n->shown;
}

bool scene_contains(const os_node_t *n, int x, int y)
{
    return n->shown && x >= n->vis.x0 && x < n->vis.x1 && y >= n->vis.y0 && y < n->vis.y1;
}

bool scene_contains_clip(const os_node_t *n, int x, int y)
{
    return n->shown && x >= n->clip.x0 && x < n->clip.x1 && y >= n->clip.y0 && y < n->clip.y1;
}

static void (*s_freed_cb)(os_node_t *node);

void os_set_node_freed_cb(void (*cb)(os_node_t *node))
{
    s_freed_cb = cb;
}

void os_node_watch(os_node_t *n)
{
    n->watched = true;
}

static void free_subtree(os_node_t *n)
{
    if (n->watched && s_freed_cb) {
        s_freed_cb(n);
    }
    if (n->kind == NODE_GROUP) {
        pager_forget(n);
        slider_forget(n);
        wheel_forget(n);
        scroll_forget(n);
        chart_forget(n);
    }
    anim_forget(n);
    for (os_node_t *c = n->first; c;) {
        os_node_t *next = c->next;
        free_subtree(c);
        c = next;
    }
    if (n->drawn_valid) {
        damage_add(&s_pending, n->drawn.y0, n->drawn.y1);
    }
    free(n->text);
    free(n);
}

void os_node_destroy(os_node_t *n)
{
    if (!n || n == &s_root) {
        return;
    }
    os_node_t *p = n->parent;
    if (n->prev) {
        n->prev->next = n->next;
    } else {
        p->first = n->next;
    }
    if (n->next) {
        n->next->prev = n->prev;
    } else {
        p->last = n->prev;
    }
    free_subtree(n);
}

/* ---- text ---- */

/* Next code point of a UTF-8 string (invalid bytes come out as U+FFFD) */
static uint32_t utf8_next(const char **s)
{
    const uint8_t *p = (const uint8_t *)*s;
    uint32_t cp = 0xFFFD;
    int len = 1;
    if (p[0] < 0x80) {
        cp = p[0];
    } else if ((p[0] & 0xE0) == 0xC0 && (p[1] & 0xC0) == 0x80) {
        cp = (uint32_t)(p[0] & 0x1F) << 6 | (p[1] & 0x3F);
        len = 2;
    } else if ((p[0] & 0xF0) == 0xE0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        cp = (uint32_t)(p[0] & 0x0F) << 12 | (uint32_t)(p[1] & 0x3F) << 6 | (p[2] & 0x3F);
        len = 3;
    } else if ((p[0] & 0xF8) == 0xF0 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
        cp = (uint32_t)(p[0] & 0x07) << 18 | (uint32_t)(p[1] & 0x3F) << 12 | (uint32_t)(p[2] & 0x3F) << 6 |
             (p[3] & 0x3F);
        len = 4;
    }
    *s += len;
    return cp;
}

/* Glyph for a code point; '?' for characters the font does not have */
static const asset_glyph_t *glyph(const asset_font_t *f, uint32_t cp)
{
    for (int pass = 0; pass < 2; pass++) {
        int lo = 0, hi = f->count - 1;
        while (lo <= hi) {
            const int mid = (lo + hi) / 2;
            if (f->glyphs[mid].cp == cp) {
                return &f->glyphs[mid];
            }
            if (f->glyphs[mid].cp < cp) {
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }
        cp = '?';
    }
    return &f->glyphs[0];
}

int os_font_height(os_font_t font)
{
    const asset_font_t *f = &asset_fonts[font < OS_FONT_COUNT ? font : OS_FONT_BODY];
    return f->ascent + f->descent;
}

void os_icon_size(os_icon_t icon, int *w, int *h)
{
    const asset_icon_t *ic = &asset_icons[icon < OS_ICON_COUNT ? icon : 0];
    *w = ic->w;
    *h = ic->h;
}

int os_text_width(os_font_t font, const char *s)
{
    const asset_font_t *f = &asset_fonts[font < OS_FONT_COUNT ? font : OS_FONT_BODY];
    int w = 0;
    while (*s) {
        w += glyph(f, utf8_next(&s))->adv;
    }
    return w;
}

/* ---- geometry and damage ---- */

static box_t node_box(const os_node_t *n)
{
    box_t b = { 0, 0, 0, 0 };
    switch (n->kind) {
    case NODE_RECT:
    case NODE_ICON:
    case NODE_IMAGE:
    case NODE_GLASS:
        b = (box_t){ n->ax, n->ay, n->ax + n->w, n->ay + n->h };
        break;
    case NODE_TEXT: {
        const asset_font_t *f = &asset_fonts[n->font];
        const int tw = os_text_width(n->font, n->text);
        const int x0 = n->align == OS_ALIGN_CENTER ? n->ax - tw / 2 : n->align == OS_ALIGN_RIGHT ? n->ax - tw : n->ax;
        /* Glyph ink may stick out of the advance box by a pixel or two */
        b = (box_t){ x0 - 2, n->ay, x0 + tw + 2, n->ay + f->ascent + f->descent };
        break;
    }
    default:
        break;
    }
    return b;
}

static box_t box_and(box_t a, box_t b)
{
    box_t r = { a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0, a.x1 < b.x1 ? a.x1 : b.x1,
                a.y1 < b.y1 ? a.y1 : b.y1 };
    if (r.x1 < r.x0) {
        r.x1 = r.x0;
    }
    if (r.y1 < r.y0) {
        r.y1 = r.y0;
    }
    return r;
}

static void prepare(os_node_t *n, int ox, int oy, bool parent_shown, bool force, box_t clip, damage_t *dmg)
{
    const bool changed = n->dirty || force;
    n->ax = ox + n->x;
    n->ay = oy + n->y;
    n->shown = parent_shown && n->visible;
    n->box = node_box(n);
    n->vis = box_and(n->box, clip);
    n->clip = n->clips ? box_and(clip, (box_t){ n->ax, n->ay, n->ax + n->w, n->ay + n->h }) : clip;
    const bool draws = n->shown && n->kind != NODE_GROUP && n->vis.x1 > n->vis.x0 && n->vis.y1 > n->vis.y0;
    if (changed) {
        if (n->drawn_valid) {
            damage_add(dmg, n->drawn.y0, n->drawn.y1);
        }
        if (draws) {
            damage_add(dmg, n->vis.y0, n->vis.y1);
        }
    }
    n->drawn = n->vis;
    n->drawn_valid = draws;
    n->dirty = false;
    /* A moved, shown or hidden group changes everything below it */
    for (os_node_t *c = n->first; c; c = c->next) {
        prepare(c, n->ax, n->ay, n->shown, changed && n->kind == NODE_GROUP, n->clip, dmg);
    }
}

static const box_t SCREEN = { 0, 0, W, H };

int scene_content_bottom(const os_node_t *n)
{
    int bottom = n->kind != NODE_GROUP && n->box.y1 > n->box.y0 ? n->box.y1 : INT16_MIN;
    for (const os_node_t *c = n->first; c; c = c->next) {
        if (c->shown) {
            const int b = scene_content_bottom(c);
            bottom = b > bottom ? b : bottom;
        }
    }
    return bottom;
}

void scene_set_clip(os_node_t *n, int w, int h)
{
    n->clips = true;
    n->w = w;
    n->h = h;
    n->dirty = true;
}

void scene_prepare_keep(void)
{
    damage_t dmg = { 0, 0 };
    prepare(&s_root, 0, 0, true, false, SCREEN, &dmg);
    damage_add(&s_pending, dmg.y0, dmg.y1);
}

void scene_prepare(damage_t *dmg)
{
    damage_add(dmg, s_pending.y0, s_pending.y1);
    s_pending = (damage_t){ 0, 0 };
    prepare(&s_root, 0, 0, true, false, SCREEN, dmg);
}

/* ---- drawing ---- */

/*
 * Blend panel-order RGB565 src over dst, alpha 0..32. The fields are spread apart (g in bits
 * 21..26, r 11..15, b 0..4) so one multiply weights all three without overlapping.
 */
static inline uint16_t blend(uint16_t dst, uint16_t src, uint32_t a)
{
    uint32_t d = (uint16_t)((dst >> 8) | (dst << 8)), s = (uint16_t)((src >> 8) | (src << 8));
    d = (d | d << 16) & 0x07E0F81F;
    s = (s | s << 16) & 0x07E0F81F;
    const uint32_t m = ((d * (32 - a) + s * a) >> 5) & 0x07E0F81F;
    const uint16_t c = (uint16_t)(m | m >> 16);
    return (uint16_t)((c >> 8) | (c << 8));
}

static uint32_t alpha32(uint8_t opacity)
{
    return (opacity + 4u) >> 3;
}

/* Row fill, two pixels per store (band rows start 4-byte aligned: the stride is even) */
static void fill_span(uint16_t *row, int xs, int xe, uint16_t color)
{
    if (xs >= xe) {
        return;
    }
    if (xs & 1) {
        row[xs++] = color;
    }
    uint32_t *p = (uint32_t *)(row + xs);
    const uint32_t pair = color | (uint32_t)color << 16;
    for (int n = (xe - xs) >> 1; n > 0; n--) {
        *p++ = pair;
    }
    if ((xe - xs) & 1) {
        row[xe - 1] = color;
    }
}

/*
 * The scrim (a translucent rect over the whole band) is the same affine map for every pixel
 * under it, so it is not blended per pixel at draw time: it maps colours. The map is kept as
 * per-channel tables with 8-bit alpha and 4 fractional bits (out * 16): solid colours (fills,
 * text) are rounded, pictures (wallpaper, glass, app snapshots) get an ordered dither on the
 * fraction, so a darkening fades smoothly in time and leaves no bands on gradients.
 */
/*
 * Tables per dither phase (16 = 4x4 positions): each entry is the output channel already in its
 * place in a panel-order pixel, so a tinted pixel is three field lookups ORed together. Built
 * once per frame per core (only when the tint changes), ~2000 entries.
 */
#define TINT_ROUND 1                /* the phase whose threshold is 8: plain rounding */
typedef struct {
    bool valid;
    uint16_t color;
    uint8_t opacity;
    uint16_t r[16][32], g[16][64], b[16][32];
} tint_lut_t;

typedef struct {
    const os_node_t *skip_until;    /* covered by an opaque node: draw nothing before it */
    const os_node_t *tint;          /* the scrim, while nodes under it are being drawn */
    const tint_lut_t *lut;
    uint32_t fade;                  /* opacity of the enclosing groups, 0..32 */
} render_ctx_t;

/* 4x4 ordered dither thresholds 0..15; phase = (y & 3) * 4 + (x & 3) */
static const uint8_t BAYER4[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };

static tint_lut_t s_tint[2];        /* one per core: the two halves of a band render at once */

static inline uint16_t swap16(uint32_t v)
{
    return (uint16_t)(((v >> 8) & 0xFF) | ((v & 0xFF) << 8));
}

static const tint_lut_t *tint_get(uint16_t color, uint8_t opacity)
{
    tint_lut_t *t = &s_tint[esp_cpu_get_core_id() & 1];
    if (t->valid && t->color == color && t->opacity == opacity) {
        return t;
    }
    const uint32_t c = swap16(color), a = opacity, ia = 255 - opacity;
    const uint32_t tr = c >> 11, tg = (c >> 5) & 0x3F, tb = c & 0x1F;
    for (uint32_t v = 0; v < 64; v++) {
        /* Output in 1/16 steps, then + threshold and floor per phase */
        const uint32_t g16 = (v * ia * 16 + tg * a * 16 + 127) / 255;
        const uint32_t r16 = (v * ia * 16 + tr * a * 16 + 127) / 255;
        const uint32_t b16 = (v * ia * 16 + tb * a * 16 + 127) / 255;
        for (int ph = 0; ph < 16; ph++) {
            const uint32_t d = BAYER4[ph];
            t->g[ph][v] = swap16(((g16 + d) >> 4) << 5);
            if (v < 32) {
                t->r[ph][v] = swap16(((r16 + d) >> 4) << 11);
                t->b[ph][v] = swap16((b16 + d) >> 4);
            }
        }
    }
    t->color = color;
    t->opacity = opacity;
    t->valid = true;
    return t;
}

/* Panel-order pixel p = (r5 g3hi | g3lo b5) bytes swapped: fields read straight from p */
static inline uint16_t tint_lut(const tint_lut_t *t, uint32_t p, uint32_t ph)
{
    return t->r[ph][(p >> 3) & 0x1F] | t->g[ph][((p & 7) << 3) | ((p >> 13) & 7)] | t->b[ph][(p >> 8) & 0x1F];
}

static uint16_t tinted(const render_ctx_t *ctx, uint16_t color)
{
    return ctx->tint ? tint_lut(ctx->lut, color, TINT_ROUND) : color;
}

/* A picture pixel at screen (x, y) under the tint */
static inline uint16_t tinted_at(const render_ctx_t *ctx, uint16_t p, int x, int y)
{
    return ctx->tint ? tint_lut(ctx->lut, p, (uint32_t)((y & 3) << 2 | (x & 3))) : p;
}

/*
 * Horizontal extent of row py of a rounded rectangle: solid [*xs, *xe) and the coverage (0..32)
 * of the one anti-aliased pixel on each side (at *xs - 1 and *xe)
 */
static void round_row(const os_node_t *n, int py, int *xs, int *xe, uint32_t *edge_a)
{
    const int x = n->ax, y = n->ay, w = n->w, h = n->h;
    const int r = n->radius * 2 > w ? w / 2 : n->radius * 2 > h ? h / 2 : n->radius;
    float inset = 0;
    if (r > 0) {
        const float cy = py + 0.5f;
        const float dy = cy < y + r ? y + r - cy : cy > y + h - r ? cy - (y + h - r) : 0;
        if (dy > 0) {
            inset = r - sqrtf((float)(r * r) - dy * dy);
        }
    }
    const int solid = (int)ceilf(inset);
    *xs = x + solid;
    *xe = x + w - solid;
    *edge_a = (uint32_t)((solid - inset) * 32.0f + 0.5f);
}

/* Visit the rows of n inside the band, with clipped spans; fn draws [xs, xe) of one row */
#define FOR_ROWS(b, n, py, row)                                                                        \
    for (int py = (n)->ay < (b)->y0 ? (b)->y0 : (n)->ay,                                                 \
             py##_end = (n)->ay + (n)->h > (b)->y0 + (b)->rows ? (b)->y0 + (b)->rows : (n)->ay + (n)->h; \
         py < py##_end; py++)                                                                           \
        for (uint16_t *row = (b)->buf + (size_t)(py - (b)->y0) * W; row; row = NULL)

static void draw_rect(const band_t *b, const os_node_t *n, const render_ctx_t *ctx)
{
    const uint16_t color = tinted(ctx, n->color);
    const uint32_t a = alpha32(n->opacity) * ctx->fade / 32;
    if (!a) {
        return;
    }
    FOR_ROWS(b, n, py, row) {
        int xs, xe;
        uint32_t ea;
        round_row(n, py, &xs, &xe, &ea);
        if (ea) {
            ea = ea * a / 32;
            if (xs - 1 >= b->xs && xs - 1 < b->xe) {
                row[xs - 1] = blend(row[xs - 1], color, ea);
            }
            if (xe >= b->xs && xe < b->xe) {
                row[xe] = blend(row[xe], color, ea);
            }
        }
        xs = xs < b->xs ? b->xs : xs;
        xe = xe > b->xe ? b->xe : xe;
        if (a == 32) {
            fill_span(row, xs, xe, color);
        } else {
            for (int i = xs; i < xe; i++) {
                row[i] = blend(row[i], color, a);
            }
        }
    }
}

/*
 * Copy a scale-2 source (one source pixel per two screen pixels) for screen columns [xs, xe):
 * one read (and one tint) per source pixel, one 32-bit store per pair. sy: source row (dither).
 */
static void copy_doubled(uint16_t *row, const uint16_t *src_row, int sx0, int xs, int xe, int sy,
                         const render_ctx_t *ctx)
{
    if (xs >= xe) {
        return;     /* an empty span (e.g. a rounded edge entirely outside the band): the pair
                     * loop below would step i back and write left of xs */
    }
    const uint32_t rp = (uint32_t)(sy & 3) << 2;     /* dither phase row (source coordinates) */
    const tint_lut_t *t = ctx->lut;
    int i = xs;
    if (i < xe && (i & 1)) {
        const int sx = (i - sx0) >> 1;
        row[i] = ctx->tint ? tint_lut(t, src_row[sx], rp | (sx & 3)) : src_row[sx];
        i++;
    }
    if (!((i - sx0) & 1)) {
        /* Pairs line up with source pixels (sx0 even): whole 32-bit stores */
        const int sx_first = (i - sx0) >> 1;
        const uint16_t *s = src_row + sx_first;
        uint32_t *d = (uint32_t *)(row + i);
        const int pairs = (xe - i) >> 1;
        if (ctx->tint) {
            for (int k = 0; k < pairs; k++) {
                const uint32_t p = tint_lut(t, s[k], rp | ((sx_first + k) & 3));
                d[k] = p | p << 16;
            }
        } else {
            for (int k = 0; k < pairs; k++) {
                const uint32_t p = s[k];
                d[k] = p | p << 16;
            }
        }
        i += pairs * 2;
    }
    for (; i < xe; i++) {
        const int sx = (i - sx0) >> 1;
        row[i] = ctx->tint ? tint_lut(t, src_row[sx], rp | (sx & 3)) : src_row[sx];
    }
}

static void draw_image(const band_t *b, const os_node_t *n, const render_ctx_t *ctx)
{
    if (!n->pixels || n->w <= 0 || n->h <= 0) {
        return;
    }
    if (n->w == 2 * n->sw && n->h == 2 * n->sh && !n->radius) {
        /* Pixel doubling (wallpaper): the fast path */
        const int xs = n->ax < b->xs ? b->xs : n->ax, xe = n->ax + n->w > b->xe ? b->xe : n->ax + n->w;
        const int first = n->ay < b->y0 ? b->y0 : n->ay;
        FOR_ROWS(b, n, py, row) {
            const int sy = (py - n->ay) >> 1;
            if (((py - n->ay) & 1) && py > first) {
                /* The second screen row of a source row is the same (tint and dither included) */
                memcpy(row + xs, row - W + xs, (size_t)(xe - xs) * 2);
                continue;
            }
            copy_doubled(row, n->pixels + (size_t)sy * n->sw, n->ax, xs, xe, sy, ctx);
        }
        return;
    }
    /* Any size: nearest sampling with a 16.16 step, rounded corners with anti-aliased edges */
    const uint32_t step = ((uint32_t)n->sw << 16) / (uint32_t)n->w;
    FOR_ROWS(b, n, py, row) {
        int xs, xe;
        uint32_t ea;
        round_row(n, py, &xs, &xe, &ea);
        const uint16_t *src = n->pixels + (size_t)((py - n->ay) * n->sh / n->h) * n->sw;
#define SRC_AT(x) tinted_at(ctx, src[(((uint32_t)((x) - n->ax)) * step) >> 16], (x), py)
        if (ea) {
            if (xs - 1 >= b->xs && xs - 1 < b->xe && xs - 1 >= n->ax) {
                row[xs - 1] = blend(row[xs - 1], SRC_AT(xs - 1), ea);
            }
            if (xe >= b->xs && xe < b->xe && xe < n->ax + n->w) {
                row[xe] = blend(row[xe], SRC_AT(xe), ea);
            }
        }
        xs = xs < b->xs ? b->xs : xs;
        xe = xe > b->xe ? b->xe : xe;
        uint32_t sx = (uint32_t)(xs - n->ax) * step;
        if (!ctx->tint && ctx->fade == 32) {
            for (int i = xs; i < xe; i++, sx += step) {
                row[i] = src[sx >> 16];
            }
        } else {
            for (int i = xs; i < xe; i++) {
                row[i] = ctx->fade == 32 ? SRC_AT(i) : blend(row[i], SRC_AT(i), ctx->fade);
            }
        }
#undef SRC_AT
    }
}

static void draw_glass(const band_t *b, const os_node_t *n, const render_ctx_t *ctx)
{
    const uint16_t *glass = s_glass[n->icon ? 1 : 0];
    if (!glass) {
        return;
    }
    const uint32_t a = alpha32(n->opacity);
    FOR_ROWS(b, n, py, row) {
        int xs, xe;
        uint32_t ea;
        round_row(n, py, &xs, &xe, &ea);
        const uint16_t *src = glass + (size_t)(py >> 1) * (W / 2);
        if (ea) {
            ea = ea * a / 32;
            if (xs - 1 >= b->xs && xs - 1 < b->xe) {
                row[xs - 1] = blend(row[xs - 1], tinted_at(ctx, src[(xs - 1) >> 1], (xs - 1) >> 1, py >> 1), ea);
            }
            if (xe >= b->xs && xe < b->xe) {
                row[xe] = blend(row[xe], tinted_at(ctx, src[xe >> 1], xe >> 1, py >> 1), ea);
            }
        }
        xs = xs < b->xs ? b->xs : xs;
        xe = xe > b->xe ? b->xe : xe;
        if (n->opacity == 255) {
            /* The backdrop lines up with the screen: column x comes from source x / 2 */
            copy_doubled(row, src, 0, xs, xe, py >> 1, ctx);
        } else {
            /* Fading in or out over what is below */
            for (int i = xs; i < xe; i++) {
                row[i] = blend(row[i], tinted_at(ctx, src[i >> 1], i >> 1, py >> 1), a);
            }
        }
    }
}

/* 4-bit alpha mask (rows padded to bytes) at (x0, y0) in colour, at opacity fade (0..32) */
static void draw_mask(const band_t *b, const uint8_t *bits, int w, int h, int x0, int y0, uint16_t color,
                      uint32_t fade)
{
    const int stride = (w + 1) / 2;
    const int ys = y0 < b->y0 ? b->y0 : y0;
    const int ye = y0 + h > b->y0 + b->rows ? b->y0 + b->rows : y0 + h;
    const int cs = x0 < b->xs ? b->xs - x0 : 0;
    const int ce = x0 + w > b->xe ? b->xe - x0 : w;
    for (int py = ys; py < ye; py++) {
        const uint8_t *src = bits + (size_t)(py - y0) * stride;
        uint16_t *row = b->buf + (size_t)(py - b->y0) * W + x0;
        for (int c = cs; c < ce; c++) {
            const uint32_t a4 = c & 1 ? src[c >> 1] & 0x0F : src[c >> 1] >> 4;
            if (a4 == 15 && fade == 32) {
                row[c] = color;
            } else if (a4) {
                row[c] = blend(row[c], color, A4_TO_A32[a4] * fade / 32);
            }
        }
    }
}

static void draw_text(const band_t *b, const os_node_t *n, const render_ctx_t *ctx)
{
    const asset_font_t *f = &asset_fonts[n->font];
    const uint16_t color = tinted(ctx, n->color);
    const int baseline = n->ay + f->ascent;
    int pen = n->box.x0 + 2;
    for (const char *s = n->text; *s && pen < b->xe;) {
        const asset_glyph_t *g = glyph(f, utf8_next(&s));
        if (g->w && pen + g->x + g->w > b->xs) {
            draw_mask(b, f->bitmap + g->off, g->w, g->h, pen + g->x, baseline + g->y, color, ctx->fade);
        }
        pen += g->adv;
    }
}

static void draw_icon(const band_t *b, const os_node_t *n, const render_ctx_t *ctx)
{
    const asset_icon_t *ic = &asset_icons[n->icon];
    draw_mask(b, ic->bitmap, ic->w, ic->h, n->ax, n->ay, tinted(ctx, n->color), ctx->fade);
}

/* A node that paints every pixel of the band (rounded corners and clipping excluded) */
static bool covers_band(const os_node_t *n, const band_t *b)
{
    if (n->kind != NODE_RECT && n->kind != NODE_IMAGE && n->kind != NODE_GLASS) {
        return false;
    }
    const int r = n->radius * 2 > n->w ? n->w / 2 : n->radius * 2 > n->h ? n->h / 2 : n->radius;
    return n->ax <= b->xs && n->ax + n->w >= b->xe && n->ay + r <= b->y0 && n->ay + n->h - r >= b->y0 + b->rows &&
           n->vis.x0 <= b->xs && n->vis.x1 >= b->xe && n->vis.y0 <= b->y0 && n->vis.y1 >= b->y0 + b->rows;
}

/*
 * The last opaque node over the whole band (nothing before it is visible) and the last
 * translucent rectangle after it (the scrim; earlier translucent ones are drawn, tinted by it —
 * blending is affine, so the order of the two maps does not matter)
 */
static void find_layers(const band_t *b, const os_node_t *n, render_ctx_t *ctx, uint32_t fade)
{
    if (!n->shown) {
        return;
    }
    if (n->kind == NODE_GROUP) {
        fade = fade * alpha32(n->opacity) / 32;
    } else if (n->opacity && fade == 32 && covers_band(n, b)) {
        if (n->opacity == 255) {
            ctx->skip_until = n;
            ctx->tint = NULL;
        } else if (n->kind == NODE_RECT) {
            ctx->tint = n;
        }
    }
    for (const os_node_t *c = n->first; c && fade; c = c->next) {
        find_layers(b, c, ctx, fade);
    }
}

static void render(const band_t *b, const os_node_t *n, render_ctx_t *ctx)
{
    if (!n->shown) {
        return;
    }
    if (n == ctx->skip_until) {
        ctx->skip_until = NULL;
    }
    if (n == ctx->tint) {
        ctx->tint = NULL;   /* already applied to everything under it */
    } else if (!ctx->skip_until && n->kind != NODE_GROUP && n->opacity && n->vis.y0 < b->y0 + b->rows &&
               n->vis.y1 > b->y0 && n->vis.x0 < b->xe && n->vis.x1 > b->xs) {
        switch (n->kind) {
        case NODE_RECT:
            draw_rect(b, n, ctx);
            break;
        case NODE_TEXT:
            draw_text(b, n, ctx);
            break;
        case NODE_ICON:
            draw_icon(b, n, ctx);
            break;
        case NODE_IMAGE:
            draw_image(b, n, ctx);
            break;
        case NODE_GLASS:
            draw_glass(b, n, ctx);
            break;
        default:
            break;
        }
    }
    const uint32_t fade = ctx->fade;
    if (n->kind == NODE_GROUP && n->opacity != 255) {
        /* A fading group: everything in it is blended at the group's opacity */
        ctx->fade = fade * alpha32(n->opacity) / 32;
    }
    if (n->clips) {
        /* Children see only the part of the band inside the clip region */
        const int y0 = n->clip.y0 > b->y0 ? n->clip.y0 : b->y0;
        const int y1 = n->clip.y1 < b->y0 + b->rows ? n->clip.y1 : b->y0 + b->rows;
        const int xs = n->clip.x0 > b->xs ? n->clip.x0 : b->xs, xe = n->clip.x1 < b->xe ? n->clip.x1 : b->xe;
        if (y1 > y0 && xe > xs) {
            const band_t cb = { b->buf + (size_t)(y0 - b->y0) * W, y0, y1 - y0, xs, xe };
            for (const os_node_t *c = n->first; c && ctx->fade; c = c->next) {
                render(&cb, c, ctx);
            }
        }
    } else {
        for (const os_node_t *c = n->first; c && ctx->fade; c = c->next) {
            render(b, c, ctx);
        }
    }
    ctx->fade = fade;
}

void scene_render(const band_t *b)
{
    render_ctx_t ctx = { .fade = 32 };
    find_layers(b, &s_root, &ctx, 32);
    if (ctx.tint) {
        ctx.lut = tint_get(ctx.tint->color, ctx.tint->opacity);
    }
    if (!ctx.skip_until) {
        /* Black behind everything */
        const uint16_t bg = tinted(&ctx, 0);
        for (int r = 0; r < b->rows; r++) {
            fill_span(b->buf + (size_t)r * W, b->xs, b->xe, bg);
        }
    }
    render(b, &s_root, &ctx);
}

/* ---- input ---- */

static os_node_t *hit(os_node_t *n, int x, int y)
{
    if (!n->shown) {
        return NULL;
    }
    for (os_node_t *c = n->last; c; c = c->prev) {
        os_node_t *h = hit(c, x, y);
        if (h) {
            return h;
        }
    }
    if (n->tap && n->kind != NODE_GROUP && x >= n->vis.x0 && x < n->vis.x1 && y >= n->vis.y0 && y < n->vis.y1) {
        return n;
    }
    return NULL;
}

os_node_t *scene_hit(os_node_t *within, int x, int y)
{
    return hit(within ? within : &s_root, x, y);
}

/* Reachability of `want` at (x, y) in reverse paint order: 1 it is reached, 0 something else is
 * drawn over it, -1 neither */
static int reach(const os_node_t *n, const os_node_t *want, int x, int y)
{
    if (!n->shown) {
        return -1;
    }
    if (n == want) {
        return 1;
    }
    for (const os_node_t *c = n->last; c; c = c->prev) {
        const int r = reach(c, want, x, y);
        if (r >= 0) {
            return r;
        }
    }
    if (n->kind != NODE_GROUP && x >= n->vis.x0 && x < n->vis.x1 && y >= n->vis.y0 && y < n->vis.y1) {
        return 0;
    }
    return -1;
}

bool scene_reachable(const os_node_t *widget, int x, int y)
{
    return reach(&s_root, widget, x, y) != 0;
}

void scene_tap(os_node_t *n)
{
    if (n && n->tap) {
        n->tap(n, n->tap_ctx);
    }
}

os_icon_t os_icon_by_name(const char *name)
{
    for (int i = 0; i < OS_ICON_COUNT; i++) {
        if (!strcmp(asset_icon_names[i], name)) {
            return (os_icon_t)i;
        }
    }
    return OS_ICON_COUNT;
}
