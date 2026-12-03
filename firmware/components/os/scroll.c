/*
 * Vertical scroll view, iOS style. The content is cut to the viewport; the finger drags it
 * (past the ends it follows with growing resistance), on release it keeps the finger's speed and
 * slows down by friction, and springs back if it ends up past an end. A touch while it moves
 * stops it (that touch is not a tap). A thin indicator shows while it moves and then fades.
 *
 * The content height is measured from what is in it, so apps just add nodes.
 */
#include <math.h>

#include "os_internal.h"

#define MAX_SCROLLS     8
#define FRICTION        0.998f      /* velocity kept per ms (iOS "normal" deceleration) */
#define STOP_PX_S       12.0f
#define BOUNCE_PX_S     1500.0f     /* slower coasts land softly on an end, faster ones bounce */
#define CATCH_PX_S      60.0f       /* a touch while moving faster than this only stops it */
#define RUBBER          0.55f
#define END_PAD         16          /* free space after the last item */
#define BAR_W           3
#define BAR_MIN         28
#define BAR_INSET       4
#define BAR_HIDE_S      0.6f        /* indicator stays this long after the content stops */

#define PX_BAR          OS_RGB(150, 150, 158)

typedef enum { MODE_IDLE, MODE_DRAG, MODE_COAST, MODE_SPRING } scroll_mode_t;

typedef struct {
    os_node_t *node, *content, *bar, *owner;
    int w, h;
    float off;                      /* content offset, 0 = top */
    float vel;                      /* px/s, positive = content moves up (offset grows) */
    float max_off;
    float grab_off;                 /* offset under the finger at grab, without rubber */
    spring_t spring;
    scroll_mode_t mode;
    float bar_t;                    /* seconds since the last movement */
    os_node_t *linked;              /* fades in between offsets link_from..link_to */
    int link_from, link_to;
} scroll_t;

static scroll_t s_scrolls[MAX_SCROLLS];
static os_node_t *s_owner;
static scroll_t *s_active;

void scroll_set_owner(os_node_t *owner)
{
    s_owner = owner;
}

void scroll_release_owner(os_node_t *owner)
{
    for (int i = 0; i < MAX_SCROLLS; i++) {
        if (s_scrolls[i].node && s_scrolls[i].owner == owner) {
            if (s_active == &s_scrolls[i]) {
                s_active = NULL;
            }
            s_scrolls[i] = (scroll_t){ 0 };
        }
    }
}

os_node_t *os_node_scroll(os_node_t *parent, int x, int y, int w, int h)
{
    scroll_t *sc = NULL;
    for (int i = 0; i < MAX_SCROLLS && !sc; i++) {
        sc = s_scrolls[i].node ? NULL : &s_scrolls[i];
    }
    if (!sc) {
        return NULL;
    }
    *sc = (scroll_t){ .owner = s_owner, .w = w, .h = h, .bar_t = BAR_HIDE_S };
    sc->node = os_node_group(parent, x, y);
    scene_set_clip(sc->node, w, h);
    sc->content = os_node_group(sc->node, 0, 0);
    sc->bar = os_node_rect(sc->node, w - BAR_INSET - BAR_W, 0, BAR_W, BAR_MIN, BAR_W / 2, PX_BAR);
    os_node_set_opacity(sc->bar, 0);
    return sc->node;
}

static scroll_t *find(const os_node_t *node)
{
    for (int i = 0; i < MAX_SCROLLS; i++) {
        if (s_scrolls[i].node && s_scrolls[i].node == node) {
            return &s_scrolls[i];
        }
    }
    return NULL;
}

os_node_t *os_scroll_content(os_node_t *scroll)
{
    scroll_t *sc = find(scroll);
    return sc ? sc->content : NULL;
}

void os_scroll_link_opacity(os_node_t *scroll, os_node_t *node, int from, int to)
{
    scroll_t *sc = find(scroll);
    if (sc && to > from) {
        sc->linked = node;
        sc->link_from = from;
        sc->link_to = to;
        os_node_set_opacity(node, 0);
    }
}

int os_scroll_offset(os_node_t *scroll)
{
    scroll_t *sc = find(scroll);
    return sc ? (int)lroundf(sc->off) : 0;
}

/* iOS rubber band: past an end by x, the content shows f(x) < x, approaching h */
static float rubber(float x, float h)
{
    return (1.0f - 1.0f / (x * RUBBER / h + 1.0f)) * h;
}

static float clamp_off(const scroll_t *sc, float off)
{
    return off < 0 ? 0 : off > sc->max_off ? sc->max_off : off;
}

bool scroll_touch(int x, int y)
{
    bool caught = false;
    for (int i = 0; i < MAX_SCROLLS; i++) {
        scroll_t *sc = &s_scrolls[i];
        if (sc->node && scene_contains_clip(sc->node, x, y) && sc->mode == MODE_COAST &&
            scene_reachable(sc->node, x, y)) {
            caught = fabsf(sc->vel) > CATCH_PX_S;
            sc->mode = MODE_IDLE;
            sc->vel = 0;
        }
    }
    return caught;
}

bool scroll_grab(int x, int y)
{
    /* The innermost (last created) scroll under the finger that can move */
    for (int i = MAX_SCROLLS - 1; i >= 0; i--) {
        scroll_t *sc = &s_scrolls[i];
        if (sc->node && scene_shown(sc->node) && scene_contains_clip(sc->node, x, y) && sc->max_off > 0 &&
            scene_reachable(sc->node, x, y)) {
            s_active = sc;
            sc->mode = MODE_DRAG;
            sc->vel = 0;
            sc->grab_off = sc->off;
            return true;
        }
    }
    return false;
}

void scroll_drag(int dy)
{
    scroll_t *sc = s_active;
    if (!sc) {
        return;
    }
    const float raw = sc->grab_off - (float)dy;
    sc->off = raw < 0 ? -rubber(-raw, sc->h) : raw > sc->max_off ? sc->max_off + rubber(raw - sc->max_off, sc->h) : raw;
    sc->bar_t = 0;
}

void scroll_release(float vy)
{
    scroll_t *sc = s_active;
    if (!sc) {
        return;
    }
    s_active = NULL;
    sc->vel = -vy;
    if (sc->off < 0 || sc->off > sc->max_off) {
        /* Released past an end: back to it; a push further out only shortens the way back */
        if ((sc->off < 0 && sc->vel < 0) || (sc->off > sc->max_off && sc->vel > 0)) {
            sc->vel = 0;
        }
        sc->mode = MODE_SPRING;
        sc->spring = (spring_t){ sc->off, sc->vel, clamp_off(sc, sc->off) };
    } else {
        sc->mode = MODE_COAST;
    }
}

void scroll_step(float dt)
{
    for (int i = 0; i < MAX_SCROLLS; i++) {
        scroll_t *sc = &s_scrolls[i];
        if (!sc->node || !scene_shown(sc->node)) {
            continue;   /* hidden (app in the background): its content is not measured, keep the offset */
        }
        /* Content height from what is in it (geometry of the last frame) */
        int cx, cy, vx, vy;
        scene_origin(sc->content, &cx, &cy);
        scene_origin(sc->node, &vx, &vy);
        const int bottom = scene_content_bottom(sc->content);
        const int bottom_gap = vy + sc->h > OS_SAFE_BOTTOM ? vy + sc->h - OS_SAFE_BOTTOM : 0;
        const float content_h = bottom > INT16_MIN ? (float)(bottom - cy) + END_PAD + bottom_gap : 0;
        sc->max_off = content_h > sc->h ? content_h - sc->h : 0;

        switch (sc->mode) {
        case MODE_COAST: {
            /*
             * Friction alone would carry it `|vel| / decay` px further. If that is past the end
             * and the throw is not a hard one, brake harder so it comes to rest exactly at the end
             * (no bounce on a slow scroll; iOS does the same)
             */
            const float decay = -logf(FRICTION) * 1000.0f;    /* per second */
            const float room = sc->vel > 0 ? sc->max_off - sc->off : sc->off;
            float k = decay;
            if (fabsf(sc->vel) < BOUNCE_PX_S && fabsf(sc->vel) > decay * room) {
                k = fabsf(sc->vel) / fmaxf(room, 0.5f);
            }
            const float v0 = sc->vel;
            sc->vel *= expf(-k * dt);
            sc->off += (v0 - sc->vel) / k;      /* exact distance of the exponential slowdown */
            if (k > decay && fabsf(sc->vel) < STOP_PX_S) {
                sc->off = sc->vel > 0 ? sc->max_off : 0;
                sc->vel = 0;
                sc->mode = MODE_IDLE;
                sc->bar_t = 0;
                break;
            }
            if (sc->off < 0 || sc->off > sc->max_off) {
                /* Hit an end while coasting: bounce back with the remaining speed */
                sc->mode = MODE_SPRING;
                sc->spring = (spring_t){ sc->off, sc->vel, clamp_off(sc, sc->off) };
            } else if (fabsf(sc->vel) < STOP_PX_S) {
                sc->mode = MODE_IDLE;
            }
            sc->bar_t = 0;
            break;
        }
        case MODE_SPRING:
            spring_step_omega(&sc->spring, dt, 16.0f);
            sc->off = sc->spring.x;
            if (sc->spring.x == sc->spring.target && sc->spring.v == 0) {
                sc->mode = MODE_IDLE;
            }
            sc->bar_t = 0;
            break;
        case MODE_IDLE:
            if (sc->off > sc->max_off) {
                sc->off = sc->max_off;      /* content got shorter */
            }
            sc->bar_t += dt;
            break;
        case MODE_DRAG:
            break;
        }
        os_node_set_pos(sc->content, 0, -(int)lroundf(sc->off));
        if (sc->linked) {
            const float k = (sc->off - sc->link_from) / (float)(sc->link_to - sc->link_from);
            os_node_set_opacity(sc->linked, (uint8_t)lroundf(255.0f * fmaxf(0.0f, fminf(1.0f, k))));
        }

        /* Indicator: length = visible share, squeezed when past an end; fades after stopping */
        if (sc->max_off > 0) {
            const float total = sc->max_off + sc->h;
            float len = sc->h * sc->h / total, top = sc->off / total * sc->h;
            if (sc->off < 0) {
                len += sc->off;
                top = 0;
            } else if (sc->off > sc->max_off) {
                len -= sc->off - sc->max_off;
                top = sc->h - len;
            }
            len = len < BAR_MIN / 2 ? BAR_MIN / 2 : len < BAR_MIN && sc->off >= 0 && sc->off <= sc->max_off ? BAR_MIN : len;
            top = top > sc->h - len - 2 ? sc->h - len - 2 : top < 2 ? 2 : top;
            os_node_set_pos(sc->bar, sc->w - BAR_INSET - BAR_W, (int)lroundf(top));
            os_node_set_size(sc->bar, BAR_W, (int)lroundf(len));
        }
        const float fade = sc->bar_t < BAR_HIDE_S ? 1.0f : fmaxf(0.0f, 1.0f - (sc->bar_t - BAR_HIDE_S) / 0.25f);
        os_node_set_opacity(sc->bar, sc->max_off > 0 ? (uint8_t)lroundf(200.0f * fade) : 0);
    }
}

void scroll_forget(const os_node_t *node)
{
    for (int i = 0; i < MAX_SCROLLS; i++) {
        if (s_scrolls[i].node == node) {
            if (s_active == &s_scrolls[i]) {
                s_active = NULL;
            }
            s_scrolls[i] = (scroll_t){ 0 };
        }
    }
}
