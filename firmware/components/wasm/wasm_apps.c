/*
 * WASM app host: installed apps are WebAssembly modules run by WAMR (fast interpreter).
 *
 * Package: /storage/apps/<id>/app.wasm and app.json ({"name": "...", "color": [r, g, b],
 * "icon": "chip", "permissions": ["net"]}). Every valid package becomes an os_app_t (a slot with
 * trampolines) before the home screen is built; the module is loaded when the app starts and
 * freed when it closes. "net" in permissions is the only grant today: it lets the module call
 * kvadra_net_* (sdk/include/kvadra_net.h); without it those calls fail with OS_NET_ERR_PERM.
 *
 * The app is built with the SDK (sdk/): the same os.h and ui_kit.h as the built-in apps, compiled
 * to wasm32. Its calls into the system are "env" imports implemented here; its exports
 * (kvadra_create, kvadra_destroy, kvadra_event, kvadra_back) come from the SDK glue.
 *
 * Safety: the app never sees system pointers. Nodes are handles (index + generation) into a
 * per-app table, checked on every call; strings and buffers are validated by WAMR. A trap
 * (exception) stops the app: it is sent home and ignores further callbacks until reopened.
 * Callbacks (tap, slider, animation done) are wasm function table indices, called back with
 * wasm_runtime_call_indirect.
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "os.h"
#include "os_system.h"
#include "wasm_apps.h"
#include "wasm_export.h"

static const char *TAG = "wasm";

#define APPS_DIR        "/storage/apps"
#define MAX_WASM_APPS   8
#define MAX_NODES       1024        /* handles per app */
#define MAX_CBS         512         /* live callbacks per app */
#define STACK_SIZE      (16 * 1024) /* wasm operand/call stack */
#define HOST_HEAP       0           /* the app has its own malloc (wasi-libc) */
#define MAX_MODULE      (512 * 1024)
#define NET_TRACK       8           /* request ids an app may own at once (4 live system-wide) */

typedef enum { CB_NONE, CB_TAP, CB_SLIDER, CB_ANIM, CB_TEXT } cb_kind_t;

typedef struct {
    struct slot *app;
    cb_kind_t kind;
    uint32_t fn;                    /* wasm table index */
    uint32_t ctx;                   /* app pointer, passed back as is */
} cb_t;

typedef struct {
    os_node_t *node;
    uint16_t gen;
    int16_t cb;                     /* callback bound to the node (tap / slider), -1: none */
} handle_t;

typedef struct slot {
    os_app_t app;
    char id[32], name[32];
    char path[300];     /* d_name is up to 255 */
    /* running */
    uint8_t *bytes;
    wasm_module_t module;
    wasm_module_inst_t inst;
    wasm_exec_env_t env;
    bool dead;                      /* trapped: no more calls until restarted */
    bool net;                       /* app.json permissions include "net" */
    uint16_t net_ids[NET_TRACK];    /* system request ids this app owns, 0 = free */
    uint32_t key_buf;               /* app address of a OS_KEY_MAX buffer */
    handle_t h[MAX_NODES];
    int nh;                         /* handles used so far (high-water mark) */
    cb_t cb[MAX_CBS];
} slot_t;

static slot_t *s_slots[MAX_WASM_APPS];
static int s_nslots;
static bool s_runtime;

/* ---- handles ---- */

static uint32_t handle_new(slot_t *a, os_node_t *n)
{
    if (!n) {
        return 0;
    }
    int i = 0;
    while (i < a->nh && a->h[i].node) {
        i++;
    }
    if (i == MAX_NODES) {
        ESP_LOGE(TAG, "%s: more than %d nodes", a->id, MAX_NODES);
        os_node_destroy(n);
        return 0;
    }
    if (i == a->nh) {
        a->nh++;
    }
    a->h[i].node = n;
    a->h[i].gen++;
    a->h[i].cb = -1;
    os_node_watch(n);
    return (uint32_t)a->h[i].gen << 16 | (uint32_t)(i + 1);
}

static os_node_t *node_of(slot_t *a, uint32_t h)
{
    const uint32_t i = (h & 0xFFFF) - 1;
    if (h == 0 || i >= (uint32_t)a->nh || a->h[i].gen != h >> 16) {
        return NULL;
    }
    return a->h[i].node;
}

static uint32_t handle_of(slot_t *a, const os_node_t *n)
{
    for (int i = 0; i < a->nh; i++) {
        if (a->h[i].node == n) {
            return (uint32_t)a->h[i].gen << 16 | (uint32_t)(i + 1);
        }
    }
    return 0;
}

static void cb_free(slot_t *a, int c)
{
    if (c >= 0) {
        a->cb[c].kind = CB_NONE;
    }
}

static int cb_new(slot_t *a, cb_kind_t kind, uint32_t fn, uint32_t ctx)
{
    for (int c = 0; c < MAX_CBS; c++) {
        if (a->cb[c].kind == CB_NONE) {
            a->cb[c] = (cb_t){ a, kind, fn, ctx };
            return c;
        }
    }
    ESP_LOGE(TAG, "%s: more than %d callbacks", a->id, MAX_CBS);
    return -1;
}

/* A watched node is being freed: its handle (and callback) go */
static void node_freed(os_node_t *n)
{
    for (int k = 0; k < s_nslots; k++) {
        slot_t *a = s_slots[k];
        if (!a->inst) {
            continue;
        }
        for (int i = 0; i < a->nh; i++) {
            if (a->h[i].node == n) {
                a->h[i].node = NULL;
                cb_free(a, a->h[i].cb);
                a->h[i].cb = -1;
                return;
            }
        }
    }
}

/* ---- network request ownership ----
 *
 * Request ids are system-wide, so an app may only see and release the ones it created: without
 * this table one app could read or cancel another app's traffic. The table is per slot and is
 * emptied when the module unloads.
 */

static bool net_owned(const slot_t *a, int id)
{
    if (id <= 0) {
        return false;
    }
    for (int i = 0; i < NET_TRACK; i++) {
        if ((int)a->net_ids[i] == id) {
            return true;
        }
    }
    return false;
}

static bool net_track(slot_t *a, int id)
{
    for (int i = 0; i < NET_TRACK; i++) {
        if (!a->net_ids[i]) {
            a->net_ids[i] = (uint16_t)id;
            return true;
        }
    }
    return false;
}

static void net_release_all(slot_t *a)
{
    for (int i = 0; i < NET_TRACK; i++) {
        if (a->net_ids[i]) {
            os_net_free(a->net_ids[i]);
            a->net_ids[i] = 0;
        }
    }
}

/* ---- calls into the app ---- */

static void trapped(slot_t *a, const char *what)
{
    ESP_LOGE(TAG, "%s: %s: %s", a->id, what, wasm_runtime_get_exception(a->inst));
    a->dead = true;
    os_app_home();
}

static bool call_export(slot_t *a, const char *name, uint32_t argc, uint32_t *argv)
{
    if (a->dead) {
        return false;
    }
    wasm_function_inst_t f = wasm_runtime_lookup_function(a->inst, name);
    if (!f) {
        return false;
    }
    if (!wasm_runtime_call_wasm(a->env, f, argc, argv)) {
        trapped(a, name);
        return false;
    }
    return true;
}

static void call_cb(cb_t *c, uint32_t argc, uint32_t *argv)
{
    slot_t *a = c->app;
    if (a->dead || !a->inst) {
        return;
    }
    if (!wasm_runtime_call_indirect(a->env, c->fn, argc, argv)) {
        trapped(a, "callback");
    }
}

static void tap_tramp(os_node_t *node, void *ctx)
{
    cb_t *c = ctx;
    uint32_t argv[2] = { handle_of(c->app, node), c->ctx };
    call_cb(c, 2, argv);
}

static void slider_tramp(os_node_t *node, int value, void *ctx)
{
    cb_t *c = ctx;
    uint32_t argv[3] = { handle_of(c->app, node), (uint32_t)value, c->ctx };
    call_cb(c, 3, argv);
}

static void anim_tramp(os_node_t *node, void *ctx)
{
    cb_t *c = ctx;
    uint32_t argv[2] = { handle_of(c->app, node), c->ctx };
    c->kind = CB_NONE;      /* one shot; freed before the call, which may start another */
    call_cb(c, 2, argv);
}

/*
 * os_text_input: the text is copied into the app's own heap for the call and freed after it —
 * the app never sees a system pointer. text == NULL means cancel. The app may be closed while
 * the sheet is up: then the table entry is gone (the slot was reloaded) and nothing is called.
 */
static void text_tramp(const char *text, void *ctx)
{
    cb_t *c = ctx;
    if (!c->app || c->kind != CB_TEXT) {
        return;
    }
    slot_t *a = c->app;
    const uint32_t fn = c->fn;
    const uint32_t app_ctx = c->ctx;
    c->kind = CB_NONE;      /* one shot; freed before the call, which may open another sheet */
    if (a->dead || !a->inst) {
        return;
    }
    wasm_module_inst_t inst = a->inst;
    uint32_t addr = 0;
    if (text) {
        addr = (uint32_t)wasm_runtime_module_dup_data(inst, text, (uint64_t)strlen(text) + 1);
        if (!addr) {
            return;         /* out of app memory: the app gets no callback */
        }
    }
    uint32_t argv[2] = { addr, app_ctx };
    if (!wasm_runtime_call_indirect(a->env, fn, 2, argv)) {
        trapped(a, "text callback");
    }
    if (addr && a->inst == inst) {
        /* The callback may have closed the app: the instance and the buffer are gone then */
        wasm_runtime_module_free(inst, addr);
    }
}

/* ---- natives ("env" imports) ---- */

#define APP() ((slot_t *)wasm_runtime_get_custom_data(wasm_runtime_get_module_inst(env)))
#define NODE(h) node_of(APP(), (h))

static uint32_t n_group(wasm_exec_env_t env, uint32_t p, int32_t x, int32_t y)
{
    os_node_t *parent = NODE(p);
    return parent ? handle_new(APP(), os_node_group(parent, x, y)) : 0;
}

static uint32_t n_rect(wasm_exec_env_t env, uint32_t p, int32_t x, int32_t y, int32_t w, int32_t h, int32_t r,
                       int32_t color)
{
    os_node_t *parent = NODE(p);
    return parent ? handle_new(APP(), os_node_rect(parent, x, y, w, h, r, (os_color_t)color)) : 0;
}

static uint32_t n_text(wasm_exec_env_t env, uint32_t p, int32_t x, int32_t y, int32_t font, int32_t align,
                       int32_t color, const char *text)
{
    os_node_t *parent = NODE(p);
    if (!parent || font < 0 || font >= OS_FONT_COUNT) {
        return 0;
    }
    return handle_new(APP(), os_node_text(parent, x, y, (os_font_t)font, (os_align_t)align, (os_color_t)color, text));
}

static uint32_t n_icon(wasm_exec_env_t env, uint32_t p, int32_t x, int32_t y, int32_t icon, int32_t color)
{
    os_node_t *parent = NODE(p);
    if (!parent || icon < 0 || icon >= OS_ICON_COUNT) {
        return 0;
    }
    return handle_new(APP(), os_node_icon(parent, x, y, (os_icon_t)icon, (os_color_t)color));
}

static uint32_t n_glass(wasm_exec_env_t env, uint32_t p, int32_t x, int32_t y, int32_t w, int32_t h, int32_t r)
{
    os_node_t *parent = NODE(p);
    return parent ? handle_new(APP(), os_node_glass(parent, x, y, w, h, r)) : 0;
}

static uint32_t n_glass_raised(wasm_exec_env_t env, uint32_t p, int32_t x, int32_t y, int32_t w, int32_t h,
                               int32_t r)
{
    os_node_t *parent = NODE(p);
    return parent ? handle_new(APP(), os_node_glass_raised(parent, x, y, w, h, r)) : 0;
}

static uint32_t n_pager(wasm_exec_env_t env, uint32_t p, int32_t y, int32_t h, int32_t pages, int32_t dots_y)
{
    os_node_t *parent = NODE(p);
    return parent && pages > 0 && pages <= 16 ? handle_new(APP(), os_node_pager(parent, y, h, pages, dots_y)) : 0;
}

static uint32_t n_pager_page(wasm_exec_env_t env, uint32_t p, int32_t i)
{
    slot_t *a = APP();
    os_node_t *pager = node_of(a, p);
    os_node_t *page = pager ? os_pager_page(pager, i) : NULL;
    if (!page) {
        return 0;
    }
    const uint32_t h = handle_of(a, page);
    return h ? h : handle_new(a, page);
}

static uint32_t n_slider(wasm_exec_env_t env, uint32_t p, int32_t x, int32_t y, int32_t w, int32_t min, int32_t max,
                         int32_t value, uint32_t fn, uint32_t ctx)
{
    slot_t *a = APP();
    os_node_t *parent = node_of(a, p);
    if (!parent) {
        return 0;
    }
    const int c = fn ? cb_new(a, CB_SLIDER, fn, ctx) : -1;
    os_node_t *n = os_node_slider(parent, x, y, w, min, max, value, c >= 0 ? slider_tramp : NULL,
                                  c >= 0 ? &a->cb[c] : NULL);
    const uint32_t h = handle_new(a, n);
    if (h) {
        a->h[(h & 0xFFFF) - 1].cb = (int16_t)c;
    } else {
        cb_free(a, c);
    }
    return h;
}

static uint32_t n_slider_fill(wasm_exec_env_t env, uint32_t p, int32_t x, int32_t y, int32_t w, int32_t h,
                              int32_t icon, int32_t min, int32_t max, int32_t value, uint32_t fn, uint32_t ctx)
{
    slot_t *a = APP();
    os_node_t *parent = node_of(a, p);
    if (!parent || icon < 0 || icon >= OS_ICON_COUNT) {
        return 0;
    }
    const int c = fn ? cb_new(a, CB_SLIDER, fn, ctx) : -1;
    os_node_t *n = os_node_slider_fill(parent, x, y, w, h, (os_icon_t)icon, min, max, value,
                                       c >= 0 ? slider_tramp : NULL, c >= 0 ? &a->cb[c] : NULL);
    const uint32_t hd = handle_new(a, n);
    if (hd) {
        a->h[(hd & 0xFFFF) - 1].cb = (int16_t)c;
    } else {
        cb_free(a, c);
    }
    return hd;
}

static void n_slider_set(wasm_exec_env_t env, uint32_t h, int32_t value)
{
    os_node_t *n = NODE(h);
    if (n) {
        os_slider_set(n, value);
    }
}

static uint32_t n_chart(wasm_exec_env_t env, uint32_t p, int32_t x, int32_t y, int32_t w, int32_t h, int32_t points,
                        int32_t min, int32_t max, int32_t color)
{
    os_node_t *parent = NODE(p);
    return parent ? handle_new(APP(), os_node_chart(parent, x, y, w, h, points, min, max, (os_color_t)color)) : 0;
}

static void n_chart_push(wasm_exec_env_t env, uint32_t h, int32_t value)
{
    os_node_t *n = NODE(h);
    if (n) {
        os_chart_push(n, value);
    }
}

static uint32_t n_scroll(wasm_exec_env_t env, uint32_t p, int32_t x, int32_t y, int32_t w, int32_t h)
{
    os_node_t *parent = NODE(p);
    return parent ? handle_new(APP(), os_node_scroll(parent, x, y, w, h)) : 0;
}

static uint32_t n_scroll_content(wasm_exec_env_t env, uint32_t h)
{
    slot_t *a = APP();
    os_node_t *sc = node_of(a, h);
    os_node_t *c = sc ? os_scroll_content(sc) : NULL;
    if (!c) {
        return 0;
    }
    const uint32_t ch = handle_of(a, c);
    return ch ? ch : handle_new(a, c);
}

static int32_t n_scroll_offset(wasm_exec_env_t env, uint32_t h)
{
    os_node_t *n = NODE(h);
    return n ? os_scroll_offset(n) : 0;
}

static void n_scroll_link_opacity(wasm_exec_env_t env, uint32_t h, uint32_t node, int32_t from, int32_t to)
{
    os_node_t *sc = NODE(h), *n = NODE(node);
    if (sc && n) {
        os_scroll_link_opacity(sc, n, from, to);
    }
}

static void n_set_pos(wasm_exec_env_t env, uint32_t h, int32_t x, int32_t y)
{
    os_node_t *n = NODE(h);
    if (n) {
        os_node_set_pos(n, x, y);
    }
}

static void n_animate_pos(wasm_exec_env_t env, uint32_t h, int32_t x, int32_t y, uint32_t fn, uint32_t ctx)
{
    slot_t *a = APP();
    os_node_t *n = node_of(a, h);
    if (!n) {
        return;
    }
    const int c = fn ? cb_new(a, CB_ANIM, fn, ctx) : -1;
    os_node_animate_pos(n, x, y, c >= 0 ? anim_tramp : NULL, c >= 0 ? &a->cb[c] : NULL);
}

static void n_set_size(wasm_exec_env_t env, uint32_t h, int32_t w, int32_t hh)
{
    os_node_t *n = NODE(h);
    if (n) {
        os_node_set_size(n, w, hh);
    }
}

static void n_set_color(wasm_exec_env_t env, uint32_t h, int32_t color)
{
    os_node_t *n = NODE(h);
    if (n) {
        os_node_set_color(n, (os_color_t)color);
    }
}

static void n_set_text(wasm_exec_env_t env, uint32_t h, const char *text)
{
    os_node_t *n = NODE(h);
    if (n) {
        os_node_set_text(n, text);
    }
}

static void n_set_visible(wasm_exec_env_t env, uint32_t h, int32_t v)
{
    os_node_t *n = NODE(h);
    if (n) {
        os_node_set_visible(n, v != 0);
    }
}

static void n_set_opacity(wasm_exec_env_t env, uint32_t h, int32_t o)
{
    os_node_t *n = NODE(h);
    if (n) {
        os_node_set_opacity(n, (uint8_t)(o < 0 ? 0 : o > 255 ? 255 : o));
    }
}

static int32_t n_text_width(wasm_exec_env_t env, int32_t font, const char *text)
{
    (void)env;
    return font >= 0 && font < OS_FONT_COUNT ? os_text_width((os_font_t)font, text) : 0;
}

static int32_t n_font_height(wasm_exec_env_t env, int32_t font)
{
    (void)env;
    return font >= 0 && font < OS_FONT_COUNT ? os_font_height((os_font_t)font) : 0;
}

static void n_icon_size(wasm_exec_env_t env, int32_t icon, uint32_t pw, uint32_t ph)
{
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(env);
    int w = 0, h = 0;
    if (icon >= 0 && icon < OS_ICON_COUNT) {
        os_icon_size((os_icon_t)icon, &w, &h);
    }
    if (pw && wasm_runtime_validate_app_addr(inst, pw, 4)) {
        *(int32_t *)wasm_runtime_addr_app_to_native(inst, pw) = w;
    }
    if (ph && wasm_runtime_validate_app_addr(inst, ph, 4)) {
        *(int32_t *)wasm_runtime_addr_app_to_native(inst, ph) = h;
    }
}

static void n_on_tap(wasm_exec_env_t env, uint32_t h, uint32_t fn, uint32_t ctx)
{
    slot_t *a = APP();
    os_node_t *n = node_of(a, h);
    if (!n) {
        return;
    }
    handle_t *e = &a->h[(h & 0xFFFF) - 1];
    cb_free(a, e->cb);
    e->cb = (int16_t)(fn ? cb_new(a, CB_TAP, fn, ctx) : -1);
    os_node_on_tap(n, e->cb >= 0 ? tap_tramp : NULL, e->cb >= 0 ? &a->cb[e->cb] : NULL);
}

static void n_destroy(wasm_exec_env_t env, uint32_t h)
{
    os_node_t *n = NODE(h);
    if (n) {
        os_node_destroy(n);
    }
}

static int32_t n_setting_get(wasm_exec_env_t env, const char *key, int32_t def)
{
    (void)env;
    return os_setting_get(key, def);
}

static int32_t n_setting_set(wasm_exec_env_t env, const char *key, int32_t value)
{
    (void)env;
    return os_setting_set(key, value);
}

static void n_app_launch(wasm_exec_env_t env, const char *id)
{
    (void)env;
    os_app_launch(id);
}

static void n_app_home(wasm_exec_env_t env)
{
    (void)env;
    os_app_home();
}

static void n_log(wasm_exec_env_t env, const char *text)
{
    ESP_LOGI(TAG, "%s: %s", APP()->id, text);
}

static void n_text_input(wasm_exec_env_t env, const char *title, const char *initial, int32_t secret,
                         const char *done_label, uint32_t fn, uint32_t ctx)
{
    slot_t *a = APP();
    if (!a || !fn) {
        return;
    }
    const int c = cb_new(a, CB_TEXT, fn, ctx);
    if (c < 0) {
        return;
    }
    os_text_input(title, initial, secret != 0, done_label, text_tramp, &a->cb[c]);
}

/* ---- network (sdk/include/kvadra_net.h) ----
 *
 * The system keeps the response in PSRAM, out of the app's reach, so kvadra_net_result copies
 * it into a buffer the app owns. Ids are system-wide: every call is checked against the slot's
 * own table, and an app without the "net" permission never reaches the net service.
 */

/* Mirrors kvadra_net_result_t: four 32-bit fields, no padding on either side */
typedef struct {
    int32_t status;
    int32_t len;
    int32_t truncated;
    uint32_t elapsed_ms;
} net_result_wasm_t;
_Static_assert(sizeof(net_result_wasm_t) == 16, "kvadra_net_result_t layout");
_Static_assert(sizeof(os_net_window_t) == 12, "os_net_window_t layout");

/* An optional string as an app offset: 0 is C NULL, anything else must be a valid string. NULL
 * is possible only this way — the "$" signature would resolve 0 to the base of linear memory. */
static const char *app_opt_str(wasm_module_inst_t inst, uint32_t addr, bool *ok)
{
    if (!addr) {
        return NULL;
    }
    if (!wasm_runtime_validate_app_str_addr(inst, addr)) {
        *ok = false;
        return NULL;
    }
    return wasm_runtime_addr_app_to_native(inst, addr);
}

static int32_t n_net_request(wasm_exec_env_t env, uint32_t method, uint32_t url, uint32_t headers,
                             uint32_t body, int32_t body_len)
{
    slot_t *a = APP();
    if (!a || !a->net) {
        return OS_NET_ERR_PERM;
    }
    if (body_len < 0 || body_len > OS_NET_MAX_BODY) {
        return OS_NET_ERR_ARG;
    }
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(env);
    bool ok = true;
    const char *m = app_opt_str(inst, method, &ok);
    const char *u = ok ? app_opt_str(inst, url, &ok) : NULL;
    const char *h = ok ? app_opt_str(inst, headers, &ok) : NULL;
    if (!ok || !u) {
        return OS_NET_ERR_ARG;
    }
    const void *p = NULL;
    if (body_len) {
        if (!body || !wasm_runtime_validate_app_addr(inst, body, (uint64_t)body_len)) {
            return OS_NET_ERR_ARG;
        }
        p = wasm_runtime_addr_app_to_native(inst, body);
    }
    const int id = os_net_request(m, u, h, p, (size_t)body_len);
    if (id <= 0) {
        return id;
    }
    if (!net_track(a, id)) {
        os_net_free(id);        /* not remembered: do not leave it holding a system slot */
        return OS_NET_ERR_BUSY;
    }
    return id;
}

static int32_t n_net_result(wasm_exec_env_t env, int32_t id, uint32_t out, uint32_t buf, int32_t cap)
{
    slot_t *a = APP();
    if (!a || !a->net || !net_owned(a, id) || cap < 0) {
        return 0;
    }
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(env);
    if (!out || !wasm_runtime_validate_app_addr(inst, out, sizeof(net_result_wasm_t)) ||
        (cap > 0 && (!buf || !wasm_runtime_validate_app_addr(inst, buf, (uint64_t)cap)))) {
        return 0;
    }
    os_net_result_t r;
    if (!os_net_result(id, &r)) {
        return 0;
    }
    int32_t n = 0;
    if (r.body && r.len && cap > 0) {
        const size_t m = r.len < (size_t)cap ? r.len : (size_t)cap;
        memcpy(wasm_runtime_addr_app_to_native(inst, buf), r.body, m);
        n = (int32_t)m;
    }
    net_result_wasm_t *o = wasm_runtime_addr_app_to_native(inst, out);
    o->status = r.status;
    o->len = n;
    o->truncated = (r.truncated || (size_t)n < r.len) ? 1 : 0;
    o->elapsed_ms = r.elapsed_ms;
    return 1;
}

static void n_net_cancel(wasm_exec_env_t env, int32_t id)
{
    (void)env;
    slot_t *a = APP();
    if (a && a->net && net_owned(a, id)) {
        os_net_cancel(id);
    }
}

static void n_net_free(wasm_exec_env_t env, int32_t id)
{
    (void)env;
    slot_t *a = APP();
    if (!a || !a->net || id <= 0) {
        return;
    }
    for (int i = 0; i < NET_TRACK; i++) {
        if ((int)a->net_ids[i] == id) {
            os_net_free(id);
            a->net_ids[i] = 0;
            return;
        }
    }
}

static void n_net_window(wasm_exec_env_t env, uint32_t out)
{
    wasm_module_inst_t inst = wasm_runtime_get_module_inst(env);
    if (!out || !wasm_runtime_validate_app_addr(inst, out, sizeof(os_net_window_t))) {
        return;
    }
    os_net_window_t w;
    os_net_window(&w);
    *(os_net_window_t *)wasm_runtime_addr_app_to_native(inst, out) = w;
}

#define NAT(name, fn, sig) { name, (void *)(fn), sig, NULL }

static NativeSymbol s_natives[] = {
    NAT("os_node_group", n_group, "(iii)i"),
    NAT("os_node_rect", n_rect, "(iiiiiii)i"),
    NAT("os_node_text", n_text, "(iiiiii$)i"),
    NAT("os_node_icon", n_icon, "(iiiii)i"),
    NAT("os_node_glass", n_glass, "(iiiiii)i"),
    NAT("os_node_glass_raised", n_glass_raised, "(iiiiii)i"),
    NAT("os_node_pager", n_pager, "(iiiii)i"),
    NAT("os_pager_page", n_pager_page, "(ii)i"),
    NAT("os_node_slider", n_slider, "(iiiiiiiii)i"),
    NAT("os_node_slider_fill", n_slider_fill, "(iiiiiiiiiii)i"),
    NAT("os_slider_set", n_slider_set, "(ii)"),
    NAT("os_node_chart", n_chart, "(iiiiiiiii)i"),
    NAT("os_chart_push", n_chart_push, "(ii)"),
    NAT("os_node_scroll", n_scroll, "(iiiii)i"),
    NAT("os_scroll_content", n_scroll_content, "(i)i"),
    NAT("os_scroll_offset", n_scroll_offset, "(i)i"),
    NAT("os_scroll_link_opacity", n_scroll_link_opacity, "(iiii)"),
    NAT("os_node_set_pos", n_set_pos, "(iii)"),
    NAT("os_node_animate_pos", n_animate_pos, "(iiiii)"),
    NAT("os_node_set_size", n_set_size, "(iii)"),
    NAT("os_node_set_color", n_set_color, "(ii)"),
    NAT("os_node_set_text", n_set_text, "(i$)"),
    NAT("os_node_set_visible", n_set_visible, "(ii)"),
    NAT("os_node_set_opacity", n_set_opacity, "(ii)"),
    NAT("os_text_width", n_text_width, "(i$)i"),
    NAT("os_font_height", n_font_height, "(i)i"),
    NAT("os_icon_size", n_icon_size, "(iii)"),
    NAT("os_node_on_tap", n_on_tap, "(iii)"),
    NAT("os_node_destroy", n_destroy, "(i)"),
    NAT("os_setting_get", n_setting_get, "($i)i"),
    NAT("os_setting_set", n_setting_set, "($i)i"),
    NAT("os_app_launch", n_app_launch, "($)"),
    NAT("os_app_home", n_app_home, "()"),
    NAT("os_log", n_log, "($)"),
    NAT("os_text_input", n_text_input, "($$i$ii)"),
    NAT("kvadra_net_request", n_net_request, "(iiiii)i"),
    NAT("kvadra_net_result", n_net_result, "(iiii)i"),
    NAT("kvadra_net_cancel", n_net_cancel, "(i)"),
    NAT("kvadra_net_free", n_net_free, "(i)"),
    NAT("kvadra_net_window", n_net_window, "(i)"),
};

/* ---- lifecycle (per-slot trampolines: os_app_t callbacks carry no context) ---- */

static void *ps_malloc(unsigned int size)
{
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
}

static void *ps_realloc(void *p, unsigned int size)
{
    return heap_caps_realloc(p, size, MALLOC_CAP_SPIRAM);
}

static bool runtime_init(void)
{
    if (s_runtime) {
        return true;
    }
    RuntimeInitArgs args = { 0 };
    args.mem_alloc_type = Alloc_With_Allocator;
    args.mem_alloc_option.allocator.malloc_func = (void *)ps_malloc;
    args.mem_alloc_option.allocator.realloc_func = (void *)ps_realloc;
    args.mem_alloc_option.allocator.free_func = (void *)free;
    args.native_module_name = "env";
    args.native_symbols = s_natives;
    args.n_native_symbols = sizeof(s_natives) / sizeof(s_natives[0]);
    s_runtime = wasm_runtime_full_init(&args);
    if (!s_runtime) {
        ESP_LOGE(TAG, "runtime init failed");
    }
    return s_runtime;
}

static void unload(slot_t *a)
{
    if (a->env) {
        wasm_runtime_destroy_exec_env(a->env);
    }
    if (a->inst) {
        wasm_runtime_deinstantiate(a->inst);
    }
    if (a->module) {
        wasm_runtime_unload(a->module);
    }
    free(a->bytes);
    a->env = NULL;
    a->inst = NULL;
    a->module = NULL;
    a->bytes = NULL;
}

static bool load(slot_t *a)
{
    char err[128];
    FILE *f = fopen(a->path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "%s: cannot open %s", a->id, a->path);
        return false;
    }
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    a->bytes = size > 0 && size <= MAX_MODULE ? heap_caps_malloc((size_t)size, MALLOC_CAP_SPIRAM) : NULL;
    const bool read = a->bytes && fread(a->bytes, 1, (size_t)size, f) == (size_t)size;
    fclose(f);
    if (!read) {
        ESP_LOGE(TAG, "%s: cannot read the module (%ld bytes)", a->id, size);
        unload(a);
        return false;
    }
    a->module = wasm_runtime_load(a->bytes, (uint32_t)size, err, sizeof(err));
    a->inst = a->module ? wasm_runtime_instantiate(a->module, STACK_SIZE, HOST_HEAP, err, sizeof(err)) : NULL;
    a->env = a->inst ? wasm_runtime_create_exec_env(a->inst, STACK_SIZE) : NULL;
    if (!a->env) {
        ESP_LOGE(TAG, "%s: %s", a->id, a->module ? err : "load failed");
        unload(a);
        return false;
    }
    wasm_runtime_set_custom_data(a->inst, a);
    a->dead = false;
    a->nh = 0;
    memset(a->cb, 0, sizeof(a->cb));
    memset(a->net_ids, 0, sizeof(a->net_ids));
    /* WASI reactor: runs the C runtime's constructors */
    call_export(a, "_initialize", 0, NULL);
    /* Where event keys are copied for kvadra_event (a static buffer in the SDK glue) */
    uint32_t argv[1] = { 0 };
    a->key_buf = call_export(a, "kvadra_key_buffer", 0, argv) &&
                         wasm_runtime_validate_app_addr(a->inst, argv[0], OS_KEY_MAX) ? argv[0] : 0;
    return !a->dead;
}

static void app_create(slot_t *a, os_node_t *root)
{
    if (!runtime_init() || !load(a)) {
        os_node_text(root, OS_SCREEN_W / 2, OS_SCREEN_H / 2 - 16, OS_FONT_BODY, OS_ALIGN_CENTER, OS_COLOR_SECONDARY,
                     "Не удалось запустить");
        return;
    }
    uint32_t argv[1] = { handle_new(a, root) };
    call_export(a, "kvadra_create", 1, argv);
}

static void app_destroy(slot_t *a)
{
    if (a->inst) {
        call_export(a, "kvadra_destroy", 0, NULL);
        net_release_all(a);     /* requests must not outlive the module (or keep an app's slot) */
        unload(a);      /* the nodes are freed after this: their handles are gone with the table */
    }
}

static void app_event(slot_t *a, const os_event_t *e)
{
    if (!a->inst || a->dead || !a->key_buf) {
        return;
    }
    /* Request ids are system-wide: only the app that issued one hears its completion, and
     * WebSockets are not part of the app API yet */
    if ((e->id == OS_EVT_NET_DONE && (!a->net || !net_owned(a, e->value))) || e->id == OS_EVT_NET_WS) {
        return;
    }
    char *key = wasm_runtime_addr_app_to_native(a->inst, a->key_buf);
    memcpy(key, e->key, OS_KEY_MAX);
    uint32_t argv[3] = { e->id, (uint32_t)e->value, a->key_buf };
    call_export(a, "kvadra_event", 3, argv);
}

static bool app_back(slot_t *a, os_back_phase_t phase, int dx)
{
    uint32_t argv[2] = { (uint32_t)phase, (uint32_t)dx };
    return a->inst && call_export(a, "kvadra_back", 2, argv) && argv[0];
}

#define TRAMPOLINES(k)                                                                                              \
    static void create_##k(os_node_t *root) { app_create(s_slots[k], root); }                                       \
    static void destroy_##k(void) { app_destroy(s_slots[k]); }                                                      \
    static void event_##k(const os_event_t *e) { app_event(s_slots[k], e); }                                        \
    static bool back_##k(os_back_phase_t p, int dx) { return app_back(s_slots[k], p, dx); }
TRAMPOLINES(0)
TRAMPOLINES(1)
TRAMPOLINES(2)
TRAMPOLINES(3)
TRAMPOLINES(4)
TRAMPOLINES(5)
TRAMPOLINES(6)
TRAMPOLINES(7)

#define TRAMPOLINE_SET(k) { create_##k, destroy_##k, event_##k, back_##k }
static const struct {
    void (*create)(os_node_t *root);
    void (*destroy)(void);
    void (*event)(const os_event_t *e);
    bool (*back)(os_back_phase_t p, int dx);
} TRAMPOLINE[MAX_WASM_APPS] = {
    TRAMPOLINE_SET(0), TRAMPOLINE_SET(1), TRAMPOLINE_SET(2), TRAMPOLINE_SET(3),
    TRAMPOLINE_SET(4), TRAMPOLINE_SET(5), TRAMPOLINE_SET(6), TRAMPOLINE_SET(7),
};

/* ---- discovery ---- */

static char *read_text(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    const long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = size > 0 && size < 4096 ? malloc((size_t)size + 1) : NULL;
    if (buf && fread(buf, 1, (size_t)size, f) == (size_t)size) {
        buf[size] = 0;
    } else {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    return buf;
}

static bool grants_net(const cJSON *permissions)
{
    for (const cJSON *p = permissions ? permissions->child : NULL; p; p = p->next) {
        if (cJSON_IsString(p) && !strcmp(p->valuestring, "net")) {
            return true;        /* unknown permissions are ignored: the array may grow */
        }
    }
    return false;
}

static void add_app(const char *id)
{
    if (strlen(id) >= sizeof(((slot_t *)0)->id)) {
        ESP_LOGW(TAG, "%s: app id too long", id);
        return;
    }
    char path[96];
    snprintf(path, sizeof(path), APPS_DIR "/%s/app.json", id);
    char *text = read_text(path);
    cJSON *json = text ? cJSON_Parse(text) : NULL;
    free(text);
    const cJSON *name = cJSON_GetObjectItem(json, "name"), *icon = cJSON_GetObjectItem(json, "icon"),
                *color = cJSON_GetObjectItem(json, "color"),
                *permissions = cJSON_GetObjectItem(json, "permissions");
    const os_icon_t ic = cJSON_IsString(icon) ? os_icon_by_name(icon->valuestring) : OS_ICON_COUNT;
    if (!cJSON_IsString(name) || ic == OS_ICON_COUNT || !cJSON_IsArray(color) || cJSON_GetArraySize(color) != 3) {
        ESP_LOGW(TAG, "%s: bad app.json (name, icon, color [r, g, b] needed)", id);
        cJSON_Delete(json);
        return;
    }
    slot_t *a = heap_caps_calloc(1, sizeof(slot_t), MALLOC_CAP_SPIRAM);
    if (!a) {
        cJSON_Delete(json);
        return;
    }
    const int k = s_nslots;
    strlcpy(a->id, id, sizeof(a->id));
    strlcpy(a->name, name->valuestring, sizeof(a->name));
    snprintf(a->path, sizeof(a->path), APPS_DIR "/%.31s/app.wasm", a->id);
    const int r = cJSON_GetArrayItem(color, 0)->valueint, g = cJSON_GetArrayItem(color, 1)->valueint,
              b = cJSON_GetArrayItem(color, 2)->valueint;
    a->net = grants_net(permissions);
    cJSON_Delete(json);
    a->app = (os_app_t){
        .id = a->id,
        .name = a->name,
        .color = OS_RGB(r, g, b),
        .icon = ic,
        .create = TRAMPOLINE[k].create,
        .destroy = TRAMPOLINE[k].destroy,
        .event = TRAMPOLINE[k].event,
        .back_gesture = TRAMPOLINE[k].back,
    };
    struct stat st;
    if (stat(a->path, &st) != 0 || os_app_register(&a->app) != ESP_OK) {
        ESP_LOGW(TAG, "%s: not installed (app.wasm missing or app id taken)", id);
        free(a);
        return;
    }
    s_slots[s_nslots++] = a;
    ESP_LOGI(TAG, "installed app %s (%s)%s", id, a->name, a->net ? " [net]" : "");
}

void wasm_apps_load(void)
{
    os_set_node_freed_cb(node_freed);
    DIR *dir = opendir(APPS_DIR);
    if (!dir) {
        return;
    }
    for (struct dirent *e; (e = readdir(dir)) && s_nslots < MAX_WASM_APPS;) {
        if (e->d_name[0] != '.') {
            add_app(e->d_name);
        }
    }
    closedir(dir);
}
