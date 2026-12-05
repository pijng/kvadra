/*
 * Value wheel (picker), iOS style: a w x h viewport where the selected value sits on a light
 * rounded band; the finger drags the column 1:1, the neighbours dim with distance, a release
 * snaps to a row with momentum and the ends rubber-band. Tapping a visible row springs to it.
 * Values are plain ints; digits 2 zero-pads ("09"), 0 prints naturally.
 *
 * Positions are kept as a float index `off` (0 = min at the centre). Every text node is
 * recycled: only the rows in the viewport plus one above and below exist, so a 0..59 wheel
 * costs the same as a 0..23 one.
 */
#include <math.h>
#include <stdio.h>

#include "os_internal.h"

#define MAX_WHEELS      8
#define ROW_H           44          /* row height (kit) */
#define MAX_ROWS        9           /* viewport rows + 2 spare, h <= 7 * ROW_H */
#define RUBBER          0.55f
#define MOMENTUM        7.0f        /* index velocity lost per second: a throw of v px/s travels v / (ROW_H * MOMENTUM) rows */
#define OMEGA           24.0f       /* springs settle: ~0.15 s for a tap, ~0.4 s after a hard flick */

#define PX_BAND         OS_COLOR_FILL
#define PX_TEXT         OS_COLOR_TEXT
#define PX_TEXT_DIM     OS_COLOR_SECONDARY

typedef void (*wheel_cb_t)(os_node_t *wheel, int value, void *ctx);

os_node_t *os_node_wheel(os_node_t *parent, int x, int y, int w, int h, int min, int max, int value, int digits,
                         wheel_cb_t cb, void *ctx);

typedef struct {
    os_node_t *node, *owner;
    os_node_t *rows[MAX_ROWS];      /* group per row: its opacity dims the text */
    os_node_t *texts[MAX_ROWS];
    int slots;                      /* text nodes created: min(viewport rows + 2, count) */
    int w, h, min, max, count, digits, value, fh;
    float off;                      /* selected index as a float */
    spring_t pos;                   /* the same in pixels (index * ROW_H): the spring snaps at 0.5 px */
    float grab_off;
    bool dragging, program, settled;
    wheel_cb_t cb;
    void *ctx;
} wheel_t;

static wheel_t s_wheels[MAX_WHEELS];
static os_node_t *s_owner;
static wheel_t *s_active;

void wheel_set_owner(os_node_t *owner)
{
    s_owner = owner;
}

void wheel_release_owner(os_node_t *owner)
{
    for (int i = 0; i < MAX_WHEELS; i++) {
        if (s_wheels[i].node && s_wheels[i].owner == owner) {
            if (s_active == &s_wheels[i]) {
                s_active = NULL;
            }
            s_wheels[i] = (wheel_t){ 0 };
        }
    }
}

static wheel_t *find(const os_node_t *node)
{
    for (int i = 0; i < MAX_WHEELS; i++) {
        if (s_wheels[i].node && s_wheels[i].node == node) {
            return &s_wheels[i];
        }
    }
    return NULL;
}

static wheel_t *alloc(void)
{
    for (int i = 0; i < MAX_WHEELS; i++) {
        if (!s_wheels[i].node) {
            return &s_wheels[i];
        }
    }
    return NULL;
}

static void clamp_index(wheel_t *wl)
{
    wl->off = wl->off < 0 ? 0 : wl->off > (float)(wl->count - 1) ? (float)(wl->count - 1) : wl->off;
}

/* iOS rubber band: past an end by x, the wheel shows f(x) < x, approaching h */
static float rubber(float x, float h)
{
    return (1.0f - 1.0f / (x * RUBBER / h + 1.0f)) * h;
}

static void format_value(char *buf, size_t cap, int value, int digits)
{
    if (digits > 0) {
        snprintf(buf, cap, "%0*d", digits, value);
    } else {
        snprintf(buf, cap, "%d", value);
    }
}

/* Selected integer follows the centre of the viewport; user-driven changes only */
static void update_value(wheel_t *wl)
{
    int idx = (int)lroundf(wl->off);
    idx = idx < 0 ? 0 : idx >= wl->count ? wl->count - 1 : idx;
    const int value = wl->min + idx;
    if (value != wl->value) {
        wl->value = value;
        if (wl->cb) {
            wl->cb(wl->node, value, wl->ctx);
        }
    }
}

static void place_rows(wheel_t *wl)
{
    /* The window of rows: centred on the selected index, slid inwards at the ends so no
     * visible row is left out (matters for even value counts, e.g. hours 0..23) */
    int base = (int)floorf(wl->off) - wl->slots / 2;
    base = base < 0 ? 0 : base > wl->count - wl->slots ? wl->count - wl->slots : base;
    const int centre = wl->h / 2;
    for (int k = 0; k < wl->slots; k++) {
        os_node_t *row = wl->rows[k];
        os_node_t *text = wl->texts[k];
        const int idx = base + k;
        if (idx < 0 || idx >= wl->count) {
            os_node_set_visible(row, false);
            continue;
        }
        char buf[16];
        format_value(buf, sizeof buf, wl->min + idx, wl->digits);
        const float d = fabsf((float)idx - wl->off);
        float a = 1.0f - 0.32f * d;     /* centre full, each row further away dimmer */
        a = a < 0 ? 0 : a > 1 ? 1 : a;
        os_node_set_text(text, buf);
        os_node_set_pos(row, 0, (int)lroundf((float)centre + ((float)idx - wl->off) * ROW_H) - wl->fh / 2);
        os_node_set_color(text, d < 0.5f ? PX_TEXT : PX_TEXT_DIM);
        /* Text nodes ignore their own opacity: the wrapping group carries the fade */
        os_node_set_opacity(row, (uint8_t)lroundf(255.0f * a));
        os_node_set_visible(row, true);
    }
}

os_node_t *os_node_wheel(os_node_t *parent, int x, int y, int w, int h, int min, int max, int value, int digits,
                         wheel_cb_t cb, void *ctx)
{
    if (max <= min || w <= 0 || h < ROW_H || h > (MAX_ROWS - 2) * ROW_H) {
        return NULL;
    }
    wheel_t *wl = alloc();
    if (!wl) {
        return NULL;
    }
    const int count = max - min + 1;
    const int slots = h / ROW_H + 2 < count ? h / ROW_H + 2 : count;
    *wl = (wheel_t){
        .owner = s_owner,
        .w = w,
        .h = h,
        .min = min,
        .max = max,
        .count = count,
        .digits = digits < 0 ? 0 : digits > 6 ? 6 : digits,
        .fh = os_font_height(OS_FONT_HEADLINE),
        .slots = slots,
        .cb = cb,
        .ctx = ctx,
    };
    value = value < min ? min : value > max ? max : value;
    wl->value = value;
    wl->off = (float)(value - min);
    wl->pos = (spring_t){ wl->off * ROW_H, 0, wl->off * ROW_H };
    wl->settled = true;

    wl->node = os_node_group(parent, x, y);
    scene_set_clip(wl->node, w, h);
    os_node_rect(wl->node, 0, (h - ROW_H) / 2, w, ROW_H, OS_RADIUS_M, PX_BAND);
    for (int k = 0; k < slots; k++) {
        wl->rows[k] = os_node_group(wl->node, 0, 0);
        wl->texts[k] = os_node_text(wl->rows[k], w / 2, 0, OS_FONT_HEADLINE, OS_ALIGN_CENTER, PX_TEXT_DIM, "");
    }
    place_rows(wl);
    return wl->node;
}

void os_wheel_set(os_node_t *node, int value, bool animated)
{
    wheel_t *wl = find(node);
    if (!wl || wl->dragging) {
        return;     /* the finger wins over updates from elsewhere */
    }
    value = value < wl->min ? wl->min : value > wl->max ? wl->max : value;
    const float idx = (float)(value - wl->min);
    wl->value = value;
    if (animated && idx * ROW_H != wl->pos.x) {
        /* The rows spring there; the value is already the new one, so no callbacks on the way */
        wl->pos.target = idx * ROW_H;
        wl->pos.v = 0;
        wl->program = true;
        wl->settled = false;
    } else {
        wl->off = idx;
        wl->pos = (spring_t){ idx * ROW_H, 0, idx * ROW_H };
        wl->program = false;
        wl->settled = true;
        place_rows(wl);
    }
}

int os_wheel_value(os_node_t *node)
{
    wheel_t *wl = find(node);
    return wl ? wl->value : 0;
}

bool wheel_grab(int x, int y)
{
    /* The innermost (last created) wheel under the finger */
    for (int i = MAX_WHEELS - 1; i >= 0; i--) {
        wheel_t *wl = &s_wheels[i];
        if (!wl->node || !scene_shown(wl->node) || !scene_contains_clip(wl->node, x, y) ||
            !scene_reachable(wl->node, x, y)) {
            continue;
        }
        s_active = wl;
        wl->dragging = true;
        wl->settled = false;
        wl->program = false;
        wl->grab_off = wl->off;
        wl->pos.v = 0;
        return true;
    }
    return false;
}

void wheel_drag(int dy)
{
    wheel_t *wl = s_active;
    if (!wl) {
        return;
    }
    const float max = (float)(wl->count - 1);
    const float raw = wl->grab_off - (float)dy / ROW_H;
    if (raw < 0) {
        wl->off = -rubber(-raw * ROW_H, (float)wl->h * 0.7f) / ROW_H;
    } else if (raw > max) {
        wl->off = max + rubber((raw - max) * ROW_H, (float)wl->h * 0.7f) / ROW_H;
    } else {
        wl->off = raw;
    }
    wl->pos = (spring_t){ wl->off * ROW_H, 0, wl->off * ROW_H };
    place_rows(wl);
    update_value(wl);
}

void wheel_release(bool tap, int y, float vy)
{
    wheel_t *wl = s_active;
    if (!wl) {
        return;
    }
    s_active = NULL;
    wl->dragging = false;
    wl->program = false;
    const float max = (float)(wl->count - 1);

    if (tap) {
        /* A tap picks the row under the finger (the wheel springs to it) */
        int ox, oy;
        scene_origin(wl->node, &ox, &oy);
        (void)ox;
        const float idx = wl->off + ((float)y - (float)oy - (float)wl->h / 2.0f) / (float)ROW_H;
        int target = (int)lroundf(idx);
        target = target < 0 ? 0 : target > wl->count - 1 ? wl->count - 1 : target;
        wl->pos = (spring_t){ wl->off * ROW_H, 0, (float)target * ROW_H };
        wl->settled = false;
    } else {
        float v = -vy;      /* pixels/s: finger down => index falls */
        if ((wl->off < 0 && v < 0) || (wl->off > max && v > 0)) {
            v = 0;          /* released past an end: only the way back */
        }
        const float projected = wl->off + v / (MOMENTUM * ROW_H);
        int target = (int)lroundf(projected);
        target = target < 0 ? 0 : target > wl->count - 1 ? wl->count - 1 : target;
        wl->pos = (spring_t){ wl->off * ROW_H, v, (float)target * ROW_H };
        wl->settled = false;
    }
}

void wheel_step(float dt)
{
    for (int i = 0; i < MAX_WHEELS; i++) {
        wheel_t *wl = &s_wheels[i];
        if (!wl->node || !scene_shown(wl->node) || wl->dragging || wl->settled) {
            continue;
        }
        spring_step_omega(&wl->pos, dt, OMEGA);
        wl->off = wl->pos.x / (float)ROW_H;
        place_rows(wl);
        if (!wl->program) {
            update_value(wl);
        }
        if (wl->pos.x == wl->pos.target && wl->pos.v == 0) {
            wl->off = wl->pos.target / (float)ROW_H;
            clamp_index(wl);
            wl->pos.x = wl->off * ROW_H;
            wl->program = false;
            wl->settled = true;
            place_rows(wl);
            update_value(wl);
        }
    }
}

void wheel_forget(const os_node_t *node)
{
    for (int i = 0; i < MAX_WHEELS; i++) {
        if (s_wheels[i].node == node) {
            if (s_active == &s_wheels[i]) {
                s_active = NULL;
            }
            s_wheels[i] = (wheel_t){ 0 };
        }
    }
}
