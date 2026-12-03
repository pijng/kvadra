/*
 * Sliders, iOS style.
 *
 * Thin (Settings): a thin track filled in the accent colour up to a round white knob.
 * Fill (Control Center): a tall rounded platter of raised glass filled white from the bottom,
 * with an icon at the bottom; the fill is the platter's own shape cut by a clipping group, so
 * its top edge is straight and its bottom corners follow the platter.
 *
 * Dragging moves the value by the finger's travel (wherever the finger lands); a tap on a thin
 * track jumps there. The callback runs on every change of the integer value, on the UI task.
 */
#include <math.h>

#include "os_internal.h"

#define MAX_SLIDERS     8
#define TRACK_H         6
#define KNOB            34
#define TOUCH_H         56          /* thin: touch area height, centred on the track */

#define PX_TRACK        OS_COLOR_FILL
#define PX_FILL         OS_COLOR_ACCENT
#define PX_KNOB         OS_RGB(255, 255, 255)
#define PX_FILL_WHITE   OS_RGB(255, 255, 255)
#define PX_ICON_ON_FILL OS_RGB(142, 142, 147)

typedef struct {
    os_node_t *node, *fill, *knob, *owner;
    os_node_t *clip, *icon;         /* fill style */
    bool tall;
    int w, h, min, max, value, icon_y;
    float pos;                      /* 0..1 */
    float grab_pos;
    os_slider_cb_t cb;
    void *ctx;
} slider_t;

static slider_t s_sliders[MAX_SLIDERS];
static os_node_t *s_owner;
static slider_t *s_active;

void slider_set_owner(os_node_t *owner)
{
    s_owner = owner;
}

void slider_release_owner(os_node_t *owner)
{
    for (int i = 0; i < MAX_SLIDERS; i++) {
        if (s_sliders[i].node && s_sliders[i].owner == owner) {
            if (s_active == &s_sliders[i]) {
                s_active = NULL;
            }
            s_sliders[i] = (slider_t){ 0 };
        }
    }
}

static slider_t *find(const os_node_t *node)
{
    for (int i = 0; i < MAX_SLIDERS; i++) {
        if (s_sliders[i].node && s_sliders[i].node == node) {
            return &s_sliders[i];
        }
    }
    return NULL;
}

static slider_t *alloc(void)
{
    for (int i = 0; i < MAX_SLIDERS; i++) {
        if (!s_sliders[i].node) {
            return &s_sliders[i];
        }
    }
    return NULL;
}

static void place(slider_t *sl)
{
    if (sl->tall) {
        const int top = sl->h - (int)lroundf(sl->pos * (float)sl->h);
        os_node_set_pos(sl->clip, 0, top);
        os_node_set_size(sl->clip, sl->w, sl->h - top);
        os_node_set_pos(sl->fill, 0, -top);
        /* The icon is grey where the white fill is under it, white on the platter */
        os_node_set_color(sl->icon, top <= sl->icon_y ? PX_ICON_ON_FILL : PX_FILL_WHITE);
        return;
    }
    const int x = (int)lroundf(sl->pos * (float)(sl->w - KNOB));
    os_node_set_size(sl->fill, x + KNOB / 2, TRACK_H);
    os_node_set_pos(sl->knob, x, -KNOB / 2);
}

os_node_t *os_node_slider(os_node_t *parent, int x, int y, int w, int min, int max, int value, os_slider_cb_t cb,
                          void *ctx)
{
    slider_t *sl = alloc();
    if (!sl || max <= min || w <= KNOB) {
        return NULL;
    }
    *sl = (slider_t){ .owner = s_owner, .w = w, .min = min, .max = max, .cb = cb, .ctx = ctx };
    /* The node's origin is the left end of the track, y its centre line */
    sl->node = os_node_group(parent, x, y);
    os_node_rect(sl->node, 0, -TRACK_H / 2, w, TRACK_H, TRACK_H / 2, PX_TRACK);
    sl->fill = os_node_rect(sl->node, 0, -TRACK_H / 2, 0, TRACK_H, TRACK_H / 2, PX_FILL);
    sl->knob = os_node_rect(sl->node, 0, -KNOB / 2, KNOB, KNOB, KNOB / 2, PX_KNOB);
    os_slider_set(sl->node, value);
    return sl->node;
}

os_node_t *os_node_slider_fill(os_node_t *parent, int x, int y, int w, int h, os_icon_t icon, int min, int max,
                               int value, os_slider_cb_t cb, void *ctx)
{
    slider_t *sl = alloc();
    if (!sl || max <= min || h < w) {
        return NULL;
    }
    *sl = (slider_t){ .owner = s_owner, .tall = true, .w = w, .h = h, .min = min, .max = max, .cb = cb, .ctx = ctx };
    const int r = w * 3 / 10;
    sl->node = os_node_group(parent, x, y);
    os_node_glass_raised(sl->node, 0, 0, w, h, r);
    sl->clip = os_node_group(sl->node, 0, 0);
    scene_set_clip(sl->clip, w, h);
    sl->fill = os_node_rect(sl->clip, 0, 0, w, h, r, PX_FILL_WHITE);
    int iw, ih;
    os_icon_size(icon, &iw, &ih);
    sl->icon_y = h - w / 2;
    sl->icon = os_node_icon(sl->node, (w - iw) / 2, sl->icon_y - ih / 2, icon, PX_FILL_WHITE);
    os_slider_set(sl->node, value);
    return sl->node;
}

void os_slider_set(os_node_t *node, int value)
{
    slider_t *sl = find(node);
    if (!sl || sl == s_active) {
        return;     /* the finger wins over updates from elsewhere */
    }
    value = value < sl->min ? sl->min : value > sl->max ? sl->max : value;
    sl->value = value;
    sl->pos = (float)(value - sl->min) / (float)(sl->max - sl->min);
    place(sl);
}

static void set_pos(slider_t *sl, float pos)
{
    sl->pos = pos < 0 ? 0 : pos > 1 ? 1 : pos;
    place(sl);
    const int value = sl->min + (int)lroundf(sl->pos * (float)(sl->max - sl->min));
    if (value != sl->value) {
        sl->value = value;
        if (sl->cb) {
            sl->cb(sl->node, value, sl->ctx);
        }
    }
}

bool slider_grab(int x, int y, bool system_only)
{
    for (int i = 0; i < MAX_SLIDERS; i++) {
        slider_t *sl = &s_sliders[i];
        int ox, oy;
        if (!sl->node || !scene_shown(sl->node) || (system_only && sl->owner)) {
            continue;
        }
        scene_origin(sl->node, &ox, &oy);
        const bool in = sl->tall ? x >= ox && x < ox + sl->w && y >= oy && y < oy + sl->h
                                 : x >= ox - KNOB / 2 && x < ox + sl->w + KNOB / 2 && y >= oy - TOUCH_H / 2 &&
                                       y < oy + TOUCH_H / 2;
        if (in && scene_reachable(sl->node, x, y)) {
            s_active = sl;
            sl->grab_pos = sl->pos;
            return true;
        }
    }
    return false;
}

void slider_drag(int dx, int dy)
{
    slider_t *sl = s_active;
    if (!sl) {
        return;
    }
    if (sl->tall) {
        set_pos(sl, sl->grab_pos - (float)dy / (float)sl->h);
    } else {
        set_pos(sl, sl->grab_pos + (float)dx / (float)(sl->w - KNOB));
    }
}

void slider_release(bool tap, int x)
{
    slider_t *sl = s_active;
    if (!sl) {
        return;
    }
    if (tap && !sl->tall) {
        int ox, oy;
        scene_origin(sl->node, &ox, &oy);
        set_pos(sl, (float)(x - ox - KNOB / 2) / (float)(sl->w - KNOB));
    }
    s_active = NULL;
}

void slider_forget(const os_node_t *node)
{
    for (int i = 0; i < MAX_SLIDERS; i++) {
        if (s_sliders[i].node == node) {
            if (s_active == &s_sliders[i]) {
                s_active = NULL;
            }
            s_sliders[i] = (slider_t){ 0 };
        }
    }
}
