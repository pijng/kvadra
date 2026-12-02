/*
 * Slider, iOS style: a thin track with the filled part in the accent colour and a round white
 * knob. Dragging moves the value by the finger's travel (wherever the finger lands on the
 * slider); a tap on the track jumps there. The callback runs on every change of the integer
 * value, on the UI task.
 */
#include <math.h>

#include "os_internal.h"

#define MAX_SLIDERS     8
#define TRACK_H         4
#define KNOB            28
#define TOUCH_H         44          /* touch area height, centred on the track */

#define PX_TRACK        OS_RGB(72, 72, 74)
#define PX_FILL         OS_RGB(10, 132, 255)
#define PX_KNOB         OS_RGB(255, 255, 255)

typedef struct {
    os_node_t *node, *fill, *knob, *owner;
    int w, min, max, value;
    float pos;                      /* knob position 0..1 */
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

static void place(slider_t *sl)
{
    const int x = (int)lroundf(sl->pos * (float)(sl->w - KNOB));
    os_node_set_size(sl->fill, x + KNOB / 2, TRACK_H);
    os_node_set_pos(sl->knob, x, -KNOB / 2);
}

os_node_t *os_node_slider(os_node_t *parent, int x, int y, int w, int min, int max, int value, os_slider_cb_t cb,
                          void *ctx)
{
    slider_t *sl = NULL;
    for (int i = 0; i < MAX_SLIDERS && !sl; i++) {
        sl = s_sliders[i].node ? NULL : &s_sliders[i];
    }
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
        if (x >= ox - KNOB / 2 && x < ox + sl->w + KNOB / 2 && y >= oy - TOUCH_H / 2 && y < oy + TOUCH_H / 2) {
            s_active = sl;
            sl->grab_pos = sl->pos;
            return true;
        }
    }
    return false;
}

void slider_drag(int dx)
{
    if (s_active) {
        set_pos(s_active, s_active->grab_pos + (float)dx / (float)(s_active->w - KNOB));
    }
}

void slider_release(bool tap, int x)
{
    slider_t *sl = s_active;
    if (!sl) {
        return;
    }
    if (tap) {
        int ox, oy;
        scene_origin(sl->node, &ox, &oy);
        set_pos(sl, (float)(x - ox - KNOB / 2) / (float)(sl->w - KNOB));
    }
    s_active = NULL;
}
