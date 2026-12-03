/* Internal interfaces between the OS services (not part of the app API). */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "os.h"

/* ---- bus ---- */

/* Next queued event for the UI task; false when none */
bool bus_receive(os_event_t *out);
esp_err_t bus_init(void);

/* ---- settings / storage / clock / power ---- */

esp_err_t settings_init(void);
/* Write changed settings to flash once they have been quiet for a moment */
void settings_flush(void);
esp_err_t storage_init(void);
void storage_usage(uint64_t *total, uint64_t *free);
/* Set the system clock from the RTC (PCF85063); logs and keeps going on failure */
void clock_init(void);
/* Battery monitor task (AXP2101): publishes OS_EVT_BATTERY on changes */
void power_start(void);
/* Last known state; percent -1 when unknown */
void power_get(int *percent, bool *charging);

/* ---- wallpaper ---- */

#define WALLPAPER_W (OS_SCREEN_W / 2)   /* stored at half resolution, drawn doubled */
#define WALLPAPER_H (OS_SCREEN_H / 2)

/* Steps from the sharp wallpaper (0) to the glass backdrop (WALLPAPER_LEVELS) */
#define WALLPAPER_LEVELS 16

/* Build the wallpaper, its blurred and darkened copy (the glass backdrop) and the steps in
 * between, in PSRAM */
esp_err_t wallpaper_init(void);
/* WALLPAPER_W x WALLPAPER_H pixels: 0 sharp .. WALLPAPER_LEVELS glass */
const uint16_t *wallpaper_level(int k);
/* The glass lightened: platters (modules, buttons) on the glass */
const uint16_t *wallpaper_raised(void);

/* ---- scene ---- */

/* Rows [y0, y1) to redraw (full width) */
typedef struct {
    int y0, y1;
} damage_t;

void damage_add(damage_t *dmg, int y0, int y1);

/* A band of the screen being drawn: rows [y0, y0 + rows), columns [xs, xe), row stride OS_SCREEN_W */
typedef struct {
    uint16_t *buf;
    int y0, rows;
    int xs, xe;
} band_t;

os_node_t *scene_root(void);
/* Image node: sw x sh pixels (panel byte order) drawn scaled to w x h; 2x is the fast path */
os_node_t *scene_image(os_node_t *parent, int x, int y, int w, int h, int sw, int sh, const uint16_t *pixels);
void scene_image_set(os_node_t *node, const uint16_t *pixels, int sw, int sh);
/* Rounded corners of rectangles, images and glass */
void scene_set_radius(os_node_t *node, int radius);
/* Screen box from the last scene_prepare */
void scene_box(const os_node_t *node, int *x, int *y, int *w, int *h);
/* Source of glass nodes: WALLPAPER_W x WALLPAPER_H */
void scene_set_glass(const uint16_t *backdrop, const uint16_t *raised);
/* Compute absolute geometry, collect the damage of everything that changed since the last frame */
void scene_prepare(damage_t *dmg);
/* Bring the geometry up to date now (e.g. to snapshot a just-created app); the damage is kept
 * for the next scene_prepare */
void scene_prepare_keep(void);
/* Draw the tree into a band (read-only: may run on two cores at once) */
void scene_render(const band_t *band);
/* Topmost node with a tap handler under (x, y) inside `within` (NULL: whole tree) */
os_node_t *scene_hit(os_node_t *within, int x, int y);
void scene_tap(os_node_t *node);
/* State from the last scene_prepare */
bool scene_shown(const os_node_t *node);
bool scene_contains(const os_node_t *node, int x, int y);
void scene_origin(const os_node_t *node, int *x, int *y);
/* (x, y) inside the region the node's children are clipped to (clipping groups) */
bool scene_contains_clip(const os_node_t *node, int x, int y);
/* Make a group cut its children to (0, 0, w, h) relative to it */
void scene_set_clip(os_node_t *node, int w, int h);
/* Lowest screen row drawn by the subtree (INT16_MIN when empty), last frame's geometry */
int scene_content_bottom(const os_node_t *node);

/* ---- animation ---- */

typedef struct {
    float x, v, target;
} spring_t;

/* Critically damped spring towards target (semi-implicit Euler) with angular frequency omega
 * (settles in ~5 / omega s); snaps when settled */
static inline void spring_step_omega(spring_t *s, float dt, float omega)
{
    const float a = -omega * omega * (s->x - s->target) - 2.0f * omega * s->v;
    s->v += a * dt;
    s->x += s->v * dt;
    if ((s->x - s->target) * (s->x - s->target) < 0.25f && s->v * s->v < 25.0f) {
        s->x = s->target;
        s->v = 0;
    }
}

/* The usual UI spring: settles in ~0.3 s */
static inline void spring_step(spring_t *s, float dt)
{
    spring_step_omega(s, dt, 18.0f);
}

/* ---- pager (os_node_pager) ---- */

/* Pagers created from now on belong to this app root (released with it) */
void pager_set_owner(os_node_t *owner);
void pager_release_owner(os_node_t *owner);
/* Touch at (x, y) starts dragging the pager there; false when there is none */
bool pager_grab(int x, int y);
void pager_drag(int dx);
void pager_release(float vx);
void pager_step(float dt);
/* Current page of the first pager (the home screen), -1 when there is none */
int pager_first_page(void);

/* ---- slider (os_node_slider) ---- */

void slider_set_owner(os_node_t *owner);
void slider_release_owner(os_node_t *owner);
/* Touch at (x, y) takes hold of the slider there; false when there is none. system_only: only
 * sliders of the system UI (the shade over an app must not reach the app's sliders) */
bool slider_grab(int x, int y, bool system_only);
void slider_drag(int dx, int dy);
/* tap: the finger did not move, jump to x */
void slider_release(bool tap, int x);

/* ---- scroll view (os_node_scroll) ---- */

void scroll_set_owner(os_node_t *owner);
void scroll_release_owner(os_node_t *owner);
/* A touch starts at (x, y): stops a coasting scroll there; true if that touch only stopped it */
bool scroll_touch(int x, int y);
/* A vertical drag from (x, y) takes the scroll there; false when none can move */
bool scroll_grab(int x, int y);
void scroll_drag(int dy);
void scroll_release(float vy);
void scroll_step(float dt);

/* ---- frame loop and shell ---- */

esp_err_t frame_start(void);
/* Render the current scene: full resolution into full (OS_SCREEN_W x OS_SCREEN_H) and/or half
 * resolution into half (WALLPAPER_W x WALLPAPER_H); either may be NULL */
void frame_snapshot(uint16_t *full, uint16_t *half);
float frame_fps(void);
uint32_t frame_drawn(void);
/* Once per frame on the UI task: input, events, apps, animations */
void shell_frame(float dt);
/* Shell state for the STATS line: "key=value ..." */
void shell_stats(char *buf, size_t len);
