/*
 * Pager: horizontal full-width pages with dots, iOS home screen style. The finger drags the
 * strip of pages; on release it springs to a page (a flick goes to the next one).
 */
#include <math.h>

#include "os_internal.h"

#define W OS_SCREEN_W
#define MAX_PAGERS      8
#define MAX_PAGES       8
#define DOT             8
#define DOT_ACTIVE_W    22
#define DOT_GAP         8
#define FLICK_PX_S      300.0f
#define EDGE_RESIST     0.35f       /* past the first/last page the strip follows a third of the finger */

#define DOT_ON          OS_RGB(255, 255, 255)
#define DOT_OFF         OS_RGB(150, 150, 165)

typedef struct {
    os_node_t *node, *strip, *pages[MAX_PAGES], *dots[MAX_PAGES];
    os_node_t *owner;               /* app root it belongs to */
    int count, h, dots_y, page;
    spring_t pos;                   /* strip offset, px */
    float grab_pos;
    bool dragging;
} pager_t;

static pager_t s_pagers[MAX_PAGERS];
static os_node_t *s_owner;
static pager_t *s_active;           /* being dragged */

void pager_set_owner(os_node_t *owner)
{
    s_owner = owner;
}

void pager_release_owner(os_node_t *owner)
{
    for (int i = 0; i < MAX_PAGERS; i++) {
        if (s_pagers[i].node && s_pagers[i].owner == owner) {
            if (s_active == &s_pagers[i]) {
                s_active = NULL;
            }
            s_pagers[i] = (pager_t){ 0 };
        }
    }
}

static void place_dots(pager_t *p)
{
    const int total = (p->count - 1) * (DOT + DOT_GAP) + DOT_ACTIVE_W;
    int x = (W - total) / 2;
    for (int i = 0; i < p->count; i++) {
        const bool on = i == p->page;
        os_node_set_pos(p->dots[i], x, p->dots_y);
        os_node_set_size(p->dots[i], on ? DOT_ACTIVE_W : DOT, DOT);
        os_node_set_color(p->dots[i], on ? DOT_ON : DOT_OFF);
        x += (on ? DOT_ACTIVE_W : DOT) + DOT_GAP;
    }
}

os_node_t *os_node_pager(os_node_t *parent, int y, int h, int pages, int dots_y)
{
    pager_t *p = NULL;
    for (int i = 0; i < MAX_PAGERS && !p; i++) {
        p = s_pagers[i].node ? NULL : &s_pagers[i];
    }
    if (!p) {
        return NULL;
    }
    pages = pages < 1 ? 1 : pages > MAX_PAGES ? MAX_PAGES : pages;
    *p = (pager_t){ .owner = s_owner, .count = pages, .h = h, .dots_y = dots_y };
    p->node = os_node_group(parent, 0, y);
    p->strip = os_node_group(p->node, 0, 0);
    for (int i = 0; i < pages; i++) {
        p->pages[i] = os_node_group(p->strip, i * W, 0);
        p->dots[i] = os_node_rect(p->node, 0, dots_y, DOT, DOT, DOT / 2, DOT_OFF);
    }
    place_dots(p);
    return p->node;
}

os_node_t *os_pager_page(os_node_t *node, int i)
{
    for (int k = 0; k < MAX_PAGERS; k++) {
        if (s_pagers[k].node == node) {
            return i >= 0 && i < s_pagers[k].count ? s_pagers[k].pages[i] : NULL;
        }
    }
    return NULL;
}

bool pager_grab(int x, int y)
{
    for (int i = 0; i < MAX_PAGERS; i++) {
        pager_t *p = &s_pagers[i];
        int ox, oy;
        if (!p->node || !scene_shown(p->node)) {
            continue;
        }
        scene_origin(p->node, &ox, &oy);
        if (y >= oy && y < oy + p->h && x >= 0 && x < W && scene_reachable(p->node, x, y)) {
            s_active = p;
            p->dragging = true;
            p->grab_pos = p->pos.x;
            return true;
        }
    }
    return false;
}

void pager_drag(int dx)
{
    pager_t *p = s_active;
    if (!p) {
        return;
    }
    float x = p->grab_pos - (float)dx;
    const float max = (float)(p->count - 1) * W;
    x = x < 0 ? x * EDGE_RESIST : x > max ? max + (x - max) * EDGE_RESIST : x;
    p->pos.x = x;
    p->pos.v = 0;
}

void pager_release(float vx)
{
    pager_t *p = s_active;
    if (!p) {
        return;
    }
    int page = (int)lroundf(p->pos.x / W);
    if (vx < -FLICK_PX_S) {
        page = (int)floorf(p->grab_pos / W + 0.5f) + 1;
    } else if (vx > FLICK_PX_S) {
        page = (int)floorf(p->grab_pos / W + 0.5f) - 1;
    }
    page = page < 0 ? 0 : page >= p->count ? p->count - 1 : page;
    p->pos.target = (float)page * W;
    p->pos.v = -vx;
    p->page = page;
    p->dragging = false;
    s_active = NULL;
    place_dots(p);
}

void pager_step(float dt)
{
    for (int i = 0; i < MAX_PAGERS; i++) {
        pager_t *p = &s_pagers[i];
        if (!p->node) {
            continue;
        }
        if (!p->dragging) {
            spring_step(&p->pos, dt);
        }
        os_node_set_pos(p->strip, -(int)lroundf(p->pos.x), 0);
    }
}

int pager_first_page(void)
{
    for (int i = 0; i < MAX_PAGERS; i++) {
        if (s_pagers[i].node) {
            return s_pagers[i].page;
        }
    }
    return -1;
}

void pager_forget(const os_node_t *node)
{
    for (int i = 0; i < MAX_PAGERS; i++) {
        if (s_pagers[i].node == node) {
            if (s_active == &s_pagers[i]) {
                s_active = NULL;
            }
            s_pagers[i] = (pager_t){ 0 };
        }
    }
}
