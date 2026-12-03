/*
 * Animated node positions: a node springs to a target position (transition spring, ~0.2 s) and
 * an optional callback runs when it arrives. Used for in-app navigation (screens sliding in and
 * out) and available to apps.
 */
#include <math.h>

#include "os_internal.h"

#define MAX_ANIMS   16
#define OMEGA       26.0f

typedef struct {
    os_node_t *node;
    spring_t x, y;
    os_anim_done_t done;
    void *ctx;
} anim_t;

static anim_t s_anims[MAX_ANIMS];

void anim_forget(const os_node_t *node)
{
    for (int i = 0; i < MAX_ANIMS; i++) {
        if (s_anims[i].node == node) {
            s_anims[i] = (anim_t){ 0 };
        }
    }
}

void os_node_animate_pos(os_node_t *node, int x, int y, os_anim_done_t done, void *ctx)
{
    anim_t *a = NULL;
    for (int i = 0; i < MAX_ANIMS && !a; i++) {
        a = s_anims[i].node == node ? &s_anims[i] : NULL;      /* retarget a running one */
    }
    for (int i = 0; i < MAX_ANIMS && !a; i++) {
        a = s_anims[i].node ? NULL : &s_anims[i];
    }
    int cx, cy;
    scene_pos(node, &cx, &cy);
    if (!a) {
        os_node_set_pos(node, x, y);
        if (done) {
            done(node, ctx);
        }
        return;
    }
    const spring_t sx = a->node == node ? a->x : (spring_t){ (float)cx, 0, 0 };
    const spring_t sy = a->node == node ? a->y : (spring_t){ (float)cy, 0, 0 };
    *a = (anim_t){ .node = node, .x = sx, .y = sy, .done = done, .ctx = ctx };
    a->x.target = (float)x;
    a->y.target = (float)y;
}

void anim_step(float dt)
{
    for (int i = 0; i < MAX_ANIMS; i++) {
        anim_t *a = &s_anims[i];
        if (!a->node) {
            continue;
        }
        spring_step_omega(&a->x, dt, OMEGA);
        spring_step_omega(&a->y, dt, OMEGA);
        /* End crisply: the last pixel or so is skipped (no slow tail) */
        if (fabsf(a->x.x - a->x.target) < 1.5f && fabsf(a->y.x - a->y.target) < 1.5f) {
            a->x.x = a->x.target;
            a->y.x = a->y.target;
        }
        os_node_t *n = a->node;
        scene_set_pos_raw(n, (int)lroundf(a->x.x), (int)lroundf(a->y.x));
        if (a->x.x == a->x.target && a->y.x == a->y.target) {
            const os_anim_done_t done = a->done;
            void *ctx = a->ctx;
            *a = (anim_t){ 0 };
            if (done) {
                done(n, ctx);   /* may destroy n */
            }
        }
    }
}
