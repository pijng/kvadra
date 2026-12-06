/*
 * Shell: the system UI around the apps and the gestures that drive it (iOS-like).
 *
 * Layers, bottom to top: wallpaper, apps (the home app and every running app; only the front
 * one is shown), home indicator, app switcher, lock screen, Control Center, status bar, power
 * menu and the sleep cover (lock.c).
 *
 * Gestures:
 *   - pull from the top edge: quick settings shade (tap below or swipe up closes it);
 *   - swipe up from the bottom edge: a quick flick goes home, a slower pull opens the switcher;
 *   - app switcher: swipe sideways between cards, tap a card to open it, flick a card up to
 *     close the app, tap elsewhere or swipe up from the bottom to go home;
 *   - swipe from the left edge inside an app: home;
 *   - sideways on a pager (home screen pages): change page.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "co5300.h"
#include "cst9220.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "os_internal.h"
#include "os_system.h"

static const char *TAG = "os.shell";

#define W OS_SCREEN_W
#define H OS_SCREEN_H

#define MAX_APPS            16
#define MAX_RUNNING         8

/* Gestures */
#define TOUCH_SLOP          12
#define TAP_MAX_US          500000
#define EDGE_ZONE           40          /* shade pull starts this close to the top edge */
#define HOME_ZONE           40          /* home gesture starts this close to the bottom edge (the bar plus margin) */
#define BACK_EDGE           20          /* back swipe starts this close to the left edge */
#define BACK_DISTANCE       80
#define FLING_PX_S          400.0f
#define HOME_FLICK_PX_S     700.0f      /* a home swipe faster than this goes home, slower: switcher */
#define HOME_DISTANCE       60
#define CLOSE_DISTANCE      120         /* a card dragged up this far closes its app */
#define CLOSE_FLICK_PX_S    800.0f
#define VELOCITY_WINDOW_US  80000

/* Home indicator motion: it follows the finger up a little (rubber band), for responsiveness */
#define HOME_BAR_FOLLOW     0.35f       /* share of the pull the bar moves up */
#define HOME_BAR_PULL_MAX   (2.5f * HOME_BAR_H)     /* upward offset cap: 2.5 bar heights */

/* Status bar: everything centred on BAR_CY */
#define BAR_CY              26
#define BAR_MARGIN          26
#define BAR_GAP             8
#define BAT_FILL_X          3           /* level area inside OS_ICON_BATTERY (2.5 px inset) */
#define BAT_FILL_Y          3
#define BAT_FILL_W          32
#define BAT_FILL_H          12

/* Control Center (the shade): full screen glass, modules on a 96 px grid with 16 px gaps */
#define SHADE_H             H
#define CC_X0               24
#define CC_Y0               112
#define CC_BTN              96          /* round toggle */
#define CC_GAP              16
#define CC_SLIDER_W         152
#define CC_SLIDER_H         (3 * CC_BTN + 2 * CC_GAP)
#define SCRIM_MAX           150

/* App switcher */
#define CARD_W              (W / 2)
#define CARD_H              (H / 2)
#define CARD_Y              128
#define CARD_STEP           (CARD_W + 24)
#define CARD_LABEL_Y        (CARD_Y - 42)

#define PX_WHITE            OS_RGB(255, 255, 255)
#define PX_DIM              OS_COLOR_SECONDARY
#define PX_BAT_LOW          OS_COLOR_RED
#define PX_BAT_CHARGE       OS_COLOR_GREEN

typedef enum {
    STROKE_NONE, STROKE_SHADE, STROKE_BELOW_SHADE, STROKE_BACK, STROKE_HOME, STROKE_SWITCHER, STROKE_APP,
    STROKE_PAGER, STROKE_SLIDER, STROKE_WHEEL, STROKE_SCROLL, STROKE_LOCK, STROKE_MENU, STROKE_WAKE, STROKE_KEYBOARD,
    STROKE_ALARM,
} stroke_kind_t;

typedef struct {
    const os_app_t *app;
    os_node_t *root;
    uint16_t *snap;             /* switcher card, CARD_W x CARD_H; NULL until first left */
    uint32_t used;              /* last time in front (counter) */
} inst_t;

typedef struct {
    float cx, cy, w;            /* centre and side of a square on screen */
} trect_t;

typedef struct {
    os_node_t *on;              /* accent disc shown when on */
    os_node_t *icon, *icon_off; /* icon_off: shown instead of icon when off (may be NULL) */
} cc_button_t;

static struct {
    /* config */
    const os_app_t *apps[MAX_APPS];
    size_t napps;
    const os_app_t *home;

    /* apps */
    os_node_t *base;            /* everything but the splash */
    bool services_ready;        /* set by os_start once storage, wallpaper... are up */
    bool built;                 /* shell_build() done */
    os_node_t *app_layer, *home_root, *wallpaper;
    os_node_t *text_layer;      /* the text input sheet: over the apps, under the lock screen */
    inst_t run[MAX_RUNNING];
    int nrun;
    inst_t *fg;                 /* NULL: home screen */
    uint32_t use_counter;
    const os_app_t *pending_launch;
    bool pending_home;
    const os_app_t *pending_quit;   /* closes once its trip home is over */

    /* status bar */
    os_node_t *bar, *time, *wifi, *wifi2, *wifi1, *bt, *mic_off, *pct, *batt, *fill, *bolt;
    float wifi_t;               /* rssi refresh timer, seconds */

    /* home indicator: springs from the finger offset / width back to rest after a pull */
    os_node_t *home_bar;
    spring_t hb_y;              /* vertical offset from rest, negative is up */

    /* shade */
    os_node_t *scrim, *shade, *bright, *volume;
    cc_button_t wifi_btn, bt_btn, mic_btn;
    spring_t open;

    /* switcher */
    os_node_t *sw, *sw_strip, *sw_cards, *sw_empty;
    inst_t *order[MAX_RUNNING]; /* cards, most recent first */
    os_node_t *card[MAX_RUNNING];
    int ncards;
    bool sw_open;
    bool sw_shown;
    spring_t sw_p;              /* presence 0..TR_ONE: glass fades in, cards slide in */
    spring_t scroll;            /* strip offset, px */
    spring_t card_y;            /* vertical offset of card `card_drag` */
    int card_drag;
    bool sw_from_app;           /* opened by pulling an app: its own card (0) does not slide in */
    int card_closing;           /* card flying off the top before its app is closed, -1: none */
    spring_t gap;               /* cards from card_closing_gap_from on are shifted right by this, to 0 */
    int card_closing_gap_from;

    /* app transition: the app's picture flying between full screen, its icon and its card */
    uint16_t *full;             /* full-size picture of the app in transition */
    os_node_t *tr_node;
    int tr_kind;
    const os_app_t *tr_app;
    trect_t tr_from, tr_to, tr_cur;
    spring_t tr_t;              /* progress 0..TR_ONE */
    int tr_card;                /* switcher card hidden while its picture flies, -1: none */
    os_node_t *icon_node[MAX_APPS];

    /* current stroke */
    stroke_kind_t stroke;
    bool down, moved, pulling;
    bool no_tap;                /* the touch only stopped a coasting scroll */
    bool back_live;             /* the app follows the back swipe */
    bool back_tried;            /* the back gesture was offered to the app this stroke */
    const os_app_t *pull_from;  /* app the home pull started in, NULL: home screen */
    int axis;                   /* 0 undecided, 1 horizontal, 2 vertical */
    int x0, y0;
    int64_t t0;
    float open0, scroll0;
} s;

/* ---- apps ---- */

esp_err_t os_app_register(const os_app_t *app)
{
    ESP_RETURN_ON_FALSE(app && app->id && app->create, ESP_ERR_INVALID_ARG, TAG, "app");
    ESP_RETURN_ON_FALSE(!s.built, ESP_ERR_INVALID_STATE, TAG, "apps register before the home screen is built");
    ESP_RETURN_ON_FALSE(s.napps < MAX_APPS, ESP_ERR_NO_MEM, TAG, "too many apps");
    for (size_t i = 0; i < s.napps; i++) {
        ESP_RETURN_ON_FALSE(strcmp(s.apps[i]->id, app->id), ESP_ERR_INVALID_STATE, TAG, "app %s exists", app->id);
    }
    s.apps[s.napps++] = app;
    return ESP_OK;
}

size_t os_app_list(const os_app_t **out, size_t max)
{
    size_t n = s.napps < max ? s.napps : max;
    memcpy(out, s.apps, n * sizeof(*out));
    return n;
}

const os_app_t *os_app_foreground(void)
{
    return s.fg ? s.fg->app : s.home;
}

void os_app_launch(const char *id)
{
    for (size_t i = 0; i < s.napps; i++) {
        if (!strcmp(s.apps[i]->id, id)) {
            s.pending_launch = s.apps[i];
            return;
        }
    }
    ESP_LOGW(TAG, "no app %s", id);
}

void os_app_quit(const char *id)
{
    for (size_t i = 0; i < s.napps; i++) {
        if (!strcmp(s.apps[i]->id, id)) {
            s.pending_quit = s.apps[i];
            if (s.fg && s.fg->app == s.apps[i]) {
                s.pending_home = true;
            }
        }
    }
}

void os_app_home(void)
{
    s.pending_home = true;
}

static void publish_app(uint16_t id, const os_app_t *app)
{
    os_event_t e = { .id = id };
    strncpy(e.key, app->id, sizeof(e.key) - 1);
    os_publish(&e);
}

static inst_t *find_inst(const os_app_t *app)
{
    for (int i = 0; i < s.nrun; i++) {
        if (s.run[i].app == app) {
            return &s.run[i];
        }
    }
    return NULL;
}

/* Picture of an app as the scene shows it now: full size for transitions, half for its card */
static void snap_app(inst_t *in)
{
    if (!in->snap) {
        in->snap = heap_caps_malloc((size_t)CARD_W * CARD_H * 2, MALLOC_CAP_SPIRAM);
    }
    frame_snapshot(s.full, in->snap);
}

static void hide_foreground(void)
{
    if (!s.fg) {
        return;
    }
    os_node_set_visible(s.fg->root, false);
    s.fg = NULL;
    os_node_set_visible(s.home_root, true);
}

/* Hide the front app, keeping a picture of it for the switcher */
static void leave_foreground(void)
{
    if (s.fg) {
        snap_app(s.fg);
        hide_foreground();
    }
}

static void show_app(inst_t *in)
{
    if (s.fg && s.fg != in) {
        os_node_set_visible(s.fg->root, false);
    }
    in->used = ++s.use_counter;
    os_node_set_visible(in->root, true);
    os_node_set_visible(s.home_root, false);
    s.fg = in;
}

static void close_app(inst_t *in)
{
    const os_app_t *app = in->app;
    if (s.fg == in) {
        os_node_set_visible(s.home_root, true);
        s.fg = NULL;
    }
    if (app->destroy) {
        app->destroy();
    }
    pager_release_owner(in->root);
    slider_release_owner(in->root);
    wheel_release_owner(in->root);
    scroll_release_owner(in->root);
    os_node_destroy(in->root);
    free(in->snap);
    const int idx = (int)(in - s.run);
    if (s.fg > in) {
        s.fg--;     /* the array closes up */
    }
    memmove(&s.run[idx], &s.run[idx + 1], (size_t)(s.nrun - idx - 1) * sizeof(inst_t));
    s.nrun--;
    publish_app(OS_EVT_APP_STOPPED, app);
    ESP_LOGI(TAG, "app %s closed", app->id);
}

/* The app's instance, started (hidden) if it is not running */
static inst_t *ensure_running(const os_app_t *app)
{
    inst_t *in = find_inst(app);
    if (in) {
        return in;
    }
    if (s.nrun == MAX_RUNNING) {
        inst_t *lru = &s.run[0];
        for (int i = 1; i < s.nrun; i++) {
            lru = s.run[i].used < lru->used ? &s.run[i] : lru;
        }
        close_app(lru);
    }
    in = &s.run[s.nrun++];
    *in = (inst_t){ .app = app, .root = os_node_group(s.app_layer, 0, 0) };
    os_node_set_visible(in->root, false);
    pager_set_owner(in->root);
    slider_set_owner(in->root);
    wheel_set_owner(in->root);
    scroll_set_owner(in->root);
    app->create(in->root);
    pager_set_owner(NULL);
    slider_set_owner(NULL);
    scroll_set_owner(NULL);
    publish_app(OS_EVT_APP_STARTED, app);
    ESP_LOGI(TAG, "app %s started", app->id);
    return in;
}

static void switcher_close(void);
static void switcher_show(void);
static void switcher_hide_now(void);

/* ---- app transitions ---- */

#define TR_ONE      1000.0f
#define CARD_R      26

enum { TR_NONE, TR_LIVE, TR_HOME, TR_SWITCHER, TR_CANCEL, TR_OPEN };

static const trect_t FULL = { W / 2, H / 2, W };

static void tr_place(trect_t r)
{
    const int w = r.w < 2 ? 2 : (int)lroundf(r.w);
    const inst_t *in = find_inst(s.tr_app);
    /* Big: the full picture; card size and below: the smoothed half-size one */
    if (w > CARD_W + CARD_W / 8 || !in || !in->snap) {
        scene_image_set(s.tr_node, s.full, W, H);
    } else {
        scene_image_set(s.tr_node, in->snap, CARD_W, CARD_H);
    }
    os_node_set_pos(s.tr_node, (int)lroundf(r.cx) - w / 2, (int)lroundf(r.cy) - w / 2);
    os_node_set_size(s.tr_node, w, w);
    const float k = 1.0f - r.w / W;     /* 0 full screen .. 0.5 card */
    const int radius = (int)lroundf(k * 2 * CARD_R);
    scene_set_radius(s.tr_node, radius < 0 ? 0 : radius > CARD_R ? CARD_R : radius);
    os_node_set_visible(s.tr_node, true);
    s.tr_cur = r;
}

static void tr_finish(void)
{
    if (s.tr_kind == TR_NONE) {
        return;
    }
    if (s.tr_kind == TR_CANCEL || s.tr_kind == TR_OPEN) {
        inst_t *in = find_inst(s.tr_app);
        if (in) {
            show_app(in);
        }
        switcher_hide_now();
    }
    if (s.tr_card >= 0 && s.tr_card < s.ncards) {
        os_node_set_visible(s.card[s.tr_card], true);
    }
    s.tr_card = -1;
    os_node_set_visible(s.tr_node, false);
    s.tr_kind = TR_NONE;
}

/* Fly the picture from where it is now to `to` */
static void tr_animate(int kind, trect_t to)
{
    s.tr_kind = kind;
    s.tr_from = s.tr_cur;
    s.tr_to = to;
    s.tr_t = (spring_t){ .target = TR_ONE };
}

static trect_t card_rect(int i);

static void tr_step(float dt)
{
    if (s.tr_kind == TR_NONE || s.tr_kind == TR_LIVE) {
        return;
    }
    if (s.tr_kind == TR_SWITCHER && s.tr_card >= 0) {
        /* The card may still be sliding in: land exactly where it is drawn */
        s.tr_to = card_rect(s.tr_card);
    }
    /* Stiffer than the UI spring (~0.2 s), and the last 3% is skipped: in the slow tail the
     * picture changes size by a pixel per frame, and nearest sampling makes it shimmer */
    spring_step_omega(&s.tr_t, dt, 26.0f);
    if (s.tr_t.x >= TR_ONE * 0.97f) {
        s.tr_t.x = TR_ONE;
    }
    const float f = s.tr_t.x / TR_ONE;
    tr_place((trect_t){ s.tr_from.cx + (s.tr_to.cx - s.tr_from.cx) * f, s.tr_from.cy + (s.tr_to.cy - s.tr_from.cy) * f,
                        s.tr_from.w + (s.tr_to.w - s.tr_from.w) * f });
    if (s.tr_t.x >= TR_ONE) {
        tr_finish();
    }
}

/* Where the app's icon is on the home screen (the centre, zero size, if it is not visible) */
static trect_t icon_rect(const os_app_t *app)
{
    for (size_t i = 0; i < s.napps; i++) {
        os_node_t *n = s.apps[i] == app ? s.icon_node[i] : NULL;
        if (n && scene_shown(n)) {
            int x, y, w, h;
            scene_box(n, &x, &y, &w, &h);
            if (x + w > 0 && x < W) {
                return (trect_t){ x + w / 2.0f, y + h / 2.0f, (float)w };
            }
        }
    }
    return (trect_t){ W / 2, H / 2, 0 };
}

/* How far the cards are still shifted right while the switcher slides in (0 when open) */
static float sw_slide(void)
{
    const float f = fmaxf(0.0f, fminf(1.0f, s.sw_p.x / TR_ONE));
    /* Fully off screen for the last 10% of the way out (no sliver in the spring's slow tail) */
    const float out = fminf(1.0f, (1.0f - f) / 0.9f);
    return roundf(out * (W - (W - CARD_W) / 2 + s.scroll.x));
}

/*
 * Horizontal offset of card i within the strip: the slide-in and the gap left by a closed card.
 * The pulled app's own card (0) stays put while the switcher comes in (the picture in the finger
 * lands on it), but goes out to the side with the others when it closes.
 */
static int card_dx(int i)
{
    const bool pinned = s.sw_from_app && i == 0 && (s.sw_open || s.pulling);
    const int slide = pinned ? 0 : (int)sw_slide();
    return slide + (i >= s.card_closing_gap_from ? (int)lroundf(s.gap.x) : 0);
}

/* Where card i is drawn now */
static trect_t card_rect(int i)
{
    return (trect_t){ W / 2 + i * CARD_STEP - roundf(s.scroll.x) + card_dx(i), CARD_Y + CARD_H / 2, CARD_W };
}

void os_app_set_icon_node(const os_app_t *app, os_node_t *node)
{
    for (size_t i = 0; i < s.napps; i++) {
        if (s.apps[i] == app) {
            s.icon_node[i] = node;
        }
    }
}

/* Front app -> home screen: it shrinks into its icon */
static void go_home(void)
{
    tr_finish();
    if (!s.fg) {
        return;
    }
    s.tr_app = s.fg->app;
    snap_app(s.fg);
    hide_foreground();
    scene_prepare_keep();       /* the home screen's icon positions */
    tr_place(FULL);
    tr_animate(TR_HOME, icon_rect(s.tr_app));
}

/* Open an app growing out of `from` (its icon or card); card: switcher card to hide, or -1 */
static void open_app(const os_app_t *app, trect_t from, int card)
{
    tr_finish();
    diag_stage(app->id);
    if (s.fg) {
        if (s.fg->app == app) {
            return;
        }
        leave_foreground();
    }
    inst_t *in = ensure_running(app);
    /* Its picture, without the switcher over it */
    const bool sw = scene_shown(s.sw);
    os_node_set_visible(s.sw, false);
    os_node_set_visible(in->root, true);
    scene_prepare_keep();
    snap_app(in);
    os_node_set_visible(in->root, false);
    os_node_set_visible(s.sw, sw);
    s.tr_app = app;
    s.tr_card = card;
    if (card >= 0 && card < s.ncards) {
        os_node_set_visible(s.card[card], false);
    }
    tr_place(from);
    tr_animate(TR_OPEN, FULL);
}

/* Launches and home requests made by callbacks take effect here, outside the callbacks */
static void apply_app_requests(void)
{
    if (s.pending_home) {
        s.pending_home = false;
        go_home();
    }
    /* Quit: after the shrink home (its picture is a snapshot), the instance goes */
    if (s.pending_quit && s.tr_kind == TR_NONE) {
        inst_t *in = find_inst(s.pending_quit);
        if (in && s.fg != in) {
            close_app(in);
        }
        if (!in || s.fg != in) {
            s.pending_quit = NULL;
        }
    }
    if (s.pending_launch) {
        const os_app_t *app = s.pending_launch;
        s.pending_launch = NULL;
        if (app == s.home) {
            go_home();
        } else {
            open_app(app, icon_rect(app), -1);
        }
    }
}

/* ---- status bar ---- */

static void bar_time(void)
{
    char buf[8];
    const time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    snprintf(buf, sizeof(buf), "%02u:%02u", (unsigned)tm.tm_hour, (unsigned)tm.tm_min);   /* iOS 24-hour: 00:39 */
    os_node_set_text(s.time, buf);
}

/* Right-aligned cluster: [mic off] [Wi-Fi] [Bluetooth] [bolt] percent [battery] */
static void bar_place(os_node_t *n, int x, int h)
{
    os_node_set_pos(n, x, BAR_CY - h / 2);
}

static void bar_layout(void)
{
    int percent;
    bool charging;
    power_get(&percent, &charging);
    const bool bt = os_setting_get(OS_SETTING_BT, 0);
    const bool mic_off = !os_setting_get(OS_SETTING_MIC, 1);
    os_wifi_status_t ws;
    os_wifi_get_status(&ws);
    const bool wifi_on = ws.state == OS_WIFI_CONNECTED;
    const int bars = wifi_on ? os_wifi_bars(ws.rssi) : 0;
    int iw, ih;

    os_icon_size(OS_ICON_BATTERY, &iw, &ih);
    int x = W - BAR_MARGIN - iw;
    bar_place(s.batt, x, ih);
    const int level = percent < 0 ? 0 : (BAT_FILL_W * percent + 50) / 100;
    os_node_set_pos(s.fill, x + BAT_FILL_X, BAR_CY - ih / 2 + BAT_FILL_Y);
    os_node_set_size(s.fill, level, BAT_FILL_H);
    /* iOS colours: green while charging, red at <= 20%, white otherwise */
    os_node_set_color(s.fill, charging ? PX_BAT_CHARGE : percent >= 0 && percent <= 20 ? PX_BAT_LOW : PX_WHITE);
    os_node_set_visible(s.fill, level > 0);
    x -= 6;
    char buf[8];
    snprintf(buf, sizeof(buf), percent < 0 ? "" : "%d%%", percent);
    os_node_set_text(s.pct, buf);
    os_node_set_pos(s.pct, x, BAR_CY - os_font_height(OS_FONT_STATUS) / 2);
    x -= os_text_width(OS_FONT_STATUS, buf);
    os_node_set_visible(s.bolt, charging);
    if (charging) {
        os_icon_size(OS_ICON_BOLT, &iw, &ih);
        x -= iw + 2;
        bar_place(s.bolt, x, ih);
    }
    const struct {
        os_node_t *node;
        os_icon_t icon;
        bool show;
    } items[] = { { s.bt, OS_ICON_STATUS_BT, bt },
                  { s.wifi, OS_ICON_STATUS_WIFI, wifi_on && bars >= 3 },
                  { s.wifi2, OS_ICON_WIFI_2, wifi_on && bars == 2 },
                  { s.wifi1, OS_ICON_WIFI_1, wifi_on && bars <= 1 },
                  { s.mic_off, OS_ICON_STATUS_MIC_OFF, mic_off } };
    for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
        os_node_set_visible(items[i].node, items[i].show);
        if (items[i].show) {
            os_icon_size(items[i].icon, &iw, &ih);
            x -= iw + BAR_GAP;
            bar_place(items[i].node, x, ih);
        }
    }
}

static void bar_create(os_node_t *parent)
{
    s.bar = os_node_group(parent, 0, 0);
    s.time = os_node_text(s.bar, BAR_MARGIN, BAR_CY - os_font_height(OS_FONT_STATUS) / 2, OS_FONT_STATUS,
                          OS_ALIGN_LEFT, PX_WHITE, "");
    s.wifi = os_node_icon(s.bar, 0, 0, OS_ICON_STATUS_WIFI, PX_WHITE);
    s.wifi2 = os_node_icon(s.bar, 0, 0, OS_ICON_WIFI_2, PX_WHITE);
    s.wifi1 = os_node_icon(s.bar, 0, 0, OS_ICON_WIFI_1, PX_WHITE);
    s.bt = os_node_icon(s.bar, 0, 0, OS_ICON_STATUS_BT, PX_WHITE);
    s.mic_off = os_node_icon(s.bar, 0, 0, OS_ICON_STATUS_MIC_OFF, OS_COLOR_ORANGE);
    s.bolt = os_node_icon(s.bar, 0, 0, OS_ICON_BOLT, PX_WHITE);
    s.pct = os_node_text(s.bar, 0, 0, OS_FONT_STATUS, OS_ALIGN_RIGHT, PX_WHITE, "");
    s.batt = os_node_icon(s.bar, 0, 0, OS_ICON_BATTERY, PX_WHITE);
    s.fill = os_node_rect(s.bar, 0, 0, 0, BAT_FILL_H, 3, PX_WHITE);
    bar_time();
    bar_layout();
}

/* ---- Control Center (the shade) ----
 *
 * iOS 18 style: full-screen glass; round toggles that are just an icon on a disc (raised glass
 * when off, the accent when on); tall fill sliders with the icon at the bottom.
 */

static void cc_button_update(cc_button_t *b, bool on)
{
    os_node_set_visible(b->on, on);
    if (b->icon_off) {
        os_node_set_visible(b->icon, on);
        os_node_set_visible(b->icon_off, !on);
    }
}

static void cc_button_tap(os_node_t *node, void *ctx)
{
    (void)node;
    const char *key = ctx;
    const int32_t def = !strcmp(key, OS_SETTING_MIC);
    os_setting_set(key, !os_setting_get(key, def));
}

static void cc_icon(os_node_t *parent, int x, int y, os_icon_t icon, os_node_t **out)
{
    int iw, ih;
    os_icon_size(icon, &iw, &ih);
    *out = os_node_icon(parent, x + (CC_BTN - iw) / 2, y + (CC_BTN - ih) / 2, icon, PX_WHITE);
}

static void cc_button(cc_button_t *b, int x, int y, os_icon_t icon, os_icon_t icon_off, const char *key, bool on)
{
    os_node_t *disc = os_node_glass_raised(s.shade, x, y, CC_BTN, CC_BTN, CC_BTN / 2);
    os_node_on_tap(disc, cc_button_tap, (void *)key);
    b->on = os_node_rect(s.shade, x, y, CC_BTN, CC_BTN, CC_BTN / 2, OS_COLOR_ACCENT);
    cc_icon(s.shade, x, y, icon, &b->icon);
    b->icon_off = NULL;
    if (icon_off != icon) {
        cc_icon(s.shade, x, y, icon_off, &b->icon_off);
    }
    cc_button_update(b, on);
}

static void cc_setting_changed(os_node_t *slider, int value, void *ctx)
{
    (void)slider;
    os_setting_set((const char *)ctx, value);
}

static void shade_create(os_node_t *parent)
{
    s.scrim = os_node_rect(parent, 0, 0, W, H, 0, OS_RGB(0, 0, 0));
    os_node_set_visible(s.scrim, false);
    s.shade = os_node_group(parent, 0, -SHADE_H);
    os_node_glass(s.shade, 0, 0, W, SHADE_H, 0);

    /* Toggles in a column on the left, brightness and volume next to them */
    const int step = CC_BTN + CC_GAP;
    cc_button(&s.wifi_btn, CC_X0, CC_Y0, OS_ICON_WIFI, OS_ICON_WIFI, OS_SETTING_WIFI, os_setting_get(OS_SETTING_WIFI, 0));
    cc_button(&s.bt_btn, CC_X0, CC_Y0 + step, OS_ICON_BLUETOOTH, OS_ICON_BLUETOOTH, OS_SETTING_BT,
              os_setting_get(OS_SETTING_BT, 0));
    cc_button(&s.mic_btn, CC_X0, CC_Y0 + 2 * step, OS_ICON_MIC, OS_ICON_MIC_OFF, OS_SETTING_MIC,
              os_setting_get(OS_SETTING_MIC, 1));
    const int sx = CC_X0 + step;
    s.bright = os_node_slider_fill(s.shade, sx, CC_Y0, CC_SLIDER_W, CC_SLIDER_H, OS_ICON_SUN, 10, 255,
                                   os_setting_get(OS_SETTING_BRIGHTNESS, OS_BRIGHTNESS_DEFAULT), cc_setting_changed,
                                   (void *)OS_SETTING_BRIGHTNESS);
    s.volume = os_node_slider_fill(s.shade, sx + CC_SLIDER_W + CC_GAP, CC_Y0, CC_SLIDER_W, CC_SLIDER_H,
                                   OS_ICON_SPEAKER, 0, 100, os_setting_get(OS_SETTING_VOLUME, OS_VOLUME_DEFAULT),
                                   cc_setting_changed, (void *)OS_SETTING_VOLUME);
    os_node_set_visible(s.shade, false);
}

static void shade_place(void)
{
    const int open = (int)lroundf(s.open.x);
    os_node_set_pos(s.shade, 0, open - SHADE_H);
    os_node_set_visible(s.shade, open > 0);
    os_node_set_visible(s.scrim, open > 0);
    os_node_set_opacity(s.scrim, (uint8_t)(SCRIM_MAX * open / SHADE_H));
}

/* ---- app switcher ---- */

static void switcher_build(void)
{
    if (s.sw_cards) {
        os_node_destroy(s.sw_cards);
    }
    s.sw_cards = os_node_group(s.sw_strip, 0, 0);
    /* Most recently used first */
    s.ncards = 0;
    for (int i = 0; i < s.nrun; i++) {
        int k = s.ncards++;
        while (k > 0 && s.order[k - 1]->used < s.run[i].used) {
            s.order[k] = s.order[k - 1];
            k--;
        }
        s.order[k] = &s.run[i];
    }
    for (int i = 0; i < s.ncards; i++) {
        const inst_t *in = s.order[i];
        os_node_t *card = os_node_group(s.sw_cards, (W - CARD_W) / 2 + i * CARD_STEP, 0);
        os_node_text(card, CARD_W / 2, CARD_LABEL_Y, OS_FONT_HEADLINE, OS_ALIGN_CENTER, PX_WHITE, in->app->name);
        if (in->snap) {
            os_node_t *img = scene_image(card, 0, CARD_Y, CARD_W, CARD_H, CARD_W, CARD_H, in->snap);
            scene_set_radius(img, CARD_R);
        } else {
            os_node_rect(card, 0, CARD_Y, CARD_W, CARD_H, CARD_R, in->app->color);
        }
        s.card[i] = card;
    }
    os_node_set_visible(s.sw_empty, s.ncards == 0);
    const float max = s.ncards ? (float)(s.ncards - 1) * CARD_STEP : 0;
    s.scroll.target = s.scroll.target > max ? max : s.scroll.target;
    s.card_drag = -1;
}

/* Build the cards and show the switcher (still invisible at presence 0) */
static void switcher_show(void)
{
    if (!s.sw_shown) {
        s.scroll = (spring_t){ 0 };
        s.sw_p = (spring_t){ 0 };
        switcher_build();
    }
    os_node_set_visible(s.sw, true);
    s.sw_shown = true;
}

static void switcher_open(void)
{
    switcher_show();
    s.sw_open = true;
    s.sw_p.target = TR_ONE;
}

/* Animated: the cards slide away and the glass fades out */
static void switcher_close(void)
{
    s.sw_open = false;
    s.pulling = false;
    s.sw_p.target = 0;
}

static void card_close_finish(void);

void shell_on_lock(void)
{
    tr_finish();
    keyboard_cancel_now();
    s.open = (spring_t){ 0 };
    if (s.sw_shown) {
        switcher_hide_now();
    }
    if (s.back_live && s.fg) {
        s.fg->app->back_gesture(OS_BACK_CANCEL, 0);
    }
    s.back_live = false;
    s.stroke = STROKE_NONE;
    s.down = false;
}

static void switcher_hide_now(void)
{
    card_close_finish();
    s.sw_open = false;
    s.sw_shown = false;
    s.sw_from_app = false;
    s.sw_p = (spring_t){ 0 };
    os_node_set_visible(s.sw, false);
    scene_image_set(s.wallpaper, wallpaper_level(0), WALLPAPER_W, WALLPAPER_H);
    os_node_set_opacity(s.home_root, 255);
}

/*
 * Presence f: the wallpaper blurs (precomputed steps towards the glass picture), the home
 * screen fades out (gone by 60%, so its blending ends early) and the cards slide in. At f = 1
 * the background is exactly the glass.
 */
static void switcher_place(void)
{
    const float f = fmaxf(0.0f, fminf(1.0f, s.sw_p.x / TR_ONE));
    scene_image_set(s.wallpaper, wallpaper_level((int)lroundf(f * WALLPAPER_LEVELS)), WALLPAPER_W, WALLPAPER_H);
    os_node_set_opacity(s.home_root, (uint8_t)lroundf(255.0f * fmaxf(0.0f, 1.0f - f / 0.6f)));
    os_node_set_pos(s.sw_strip, -(int)lroundf(s.scroll.x), 0);
    os_node_set_pos(s.sw_empty, W / 2 + (int)sw_slide(), H / 2 - 12);
    for (int i = 0; i < s.ncards; i++) {
        const int y = i == s.card_drag || i == s.card_closing ? (int)lroundf(s.card_y.x) : 0;
        os_node_set_pos(s.card[i], (W - CARD_W) / 2 + i * CARD_STEP + card_dx(i), y);
    }
}

/* The card has flown off the top: close its app, the cards to the right close the gap */
static void card_close_finish(void)
{
    const int c = s.card_closing;
    if (c < 0) {
        return;
    }
    s.card_closing = -1;
    close_app(s.order[c]);
    switcher_build();
    s.card_closing_gap_from = c;
    s.gap = (spring_t){ CARD_STEP, 0, 0 };
    s.card_y = (spring_t){ 0 };
    if (s.ncards == 0 && s.sw_open) {
        /* The last app is gone: nothing to switch to, the switcher closes to the home screen */
        os_node_set_visible(s.sw_empty, false);
        switcher_close();
    }
}

static void switcher_step(float dt)
{
    if (!s.sw_shown) {
        return;
    }
    if (!s.pulling) {
        spring_step(&s.sw_p, dt);
    }
    if (!(s.stroke == STROKE_SWITCHER && s.axis == 1)) {
        spring_step(&s.scroll, dt);
    }
    if (s.card_closing >= 0) {
        /* Keeps the flick's speed, never slower than ~1500 px/s */
        s.card_y.v = fminf(s.card_y.v, -1500.0f);
        s.card_y.x += s.card_y.v * dt;
        if (s.card_y.x < -(CARD_Y + CARD_H + 40)) {
            card_close_finish();
        }
    } else if (!(s.down && s.stroke == STROKE_SWITCHER && s.axis == 2)) {
        spring_step(&s.card_y, dt);
    }
    spring_step(&s.gap, dt);
    switcher_place();
    /* The last 4% of the fade-out is invisible (cards are gone, the blur is one step): end it */
    if (!s.sw_open && !s.pulling && s.sw_p.x <= TR_ONE * 0.04f) {
        switcher_hide_now();
    }
}

/* Card under the point, -1 if none */
static int card_at(int x, int y)
{
    for (int i = 0; i < s.ncards; i++) {
        const int cx = (W - CARD_W) / 2 + i * CARD_STEP - (int)lroundf(s.scroll.x) + card_dx(i);
        if (x >= cx && x < cx + CARD_W && y >= CARD_Y && y < CARD_Y + CARD_H) {
            return i;
        }
    }
    return -1;
}

static void sw_create(os_node_t *parent)
{
    s.sw = os_node_group(parent, 0, 0);
    /* The background is the wallpaper itself, blurred by switcher_place */
    s.sw_strip = os_node_group(s.sw, 0, 0);
    s.sw_empty = os_node_text(s.sw, W / 2, H / 2 - 12, OS_FONT_BODY, OS_ALIGN_CENTER, PX_DIM, "Нет открытых приложений");
    os_node_set_visible(s.sw, false);
    s.card_drag = -1;
    s.card_closing = -1;
    s.card_closing_gap_from = MAX_RUNNING;
}

/* ---- home indicator ---- */

/* The bar follows the pull: up to HOME_BAR_PULL_MAX px up */
static void home_bar_pull(int up)
{
    s.hb_y.x = s.hb_y.target = -fminf((float)up * HOME_BAR_FOLLOW, HOME_BAR_PULL_MAX);
}

/* Spring the bar back to rest after any release and place it */
static void home_bar_step(float dt)
{
    spring_step(&s.hb_y, dt);
    os_node_set_pos(s.home_bar, HOME_BAR_X(HOME_BAR_W), HOME_BAR_Y + (int)lroundf(s.hb_y.x));
    os_node_set_visible(s.home_bar, !keyboard_open());     /* the sheet covers it */
}

/* ---- touch ---- */

/* Finger velocity (px/s) over the last VELOCITY_WINDOW_US of the stroke ending at hist[last] */
static void stroke_velocity(const cst9220_sample_t *hist, int last, float *vx, float *vy)
{
    *vx = *vy = 0;
    while (last >= 0 && !(hist[last].down && hist[last].t_us >= s.t0)) {
        last--;
    }
    if (last < 0) {
        return;
    }
    int first = last;
    while (first > 0 && hist[first - 1].down && hist[first - 1].t_us >= s.t0 &&
           hist[last].t_us - hist[first - 1].t_us <= VELOCITY_WINDOW_US) {
        first--;
    }
    const int64_t dt = hist[last].t_us - hist[first].t_us;
    if (dt > 0) {
        *vx = (float)(hist[last].x - hist[first].x) * 1e6f / (float)dt;
        *vy = (float)(hist[last].y - hist[first].y) * 1e6f / (float)dt;
    }
}

static void app_tap(int x, int y)
{
    scene_tap(scene_hit(s.app_layer, x, y));
}

static void stroke_start(const cst9220_sample_t *p)
{
    tr_finish();    /* a new touch ends a running transition at once */
    s.down = true;
    s.moved = false;
    s.no_tap = false;
    s.pulling = false;
    s.axis = 0;
    s.back_live = false;
    s.back_tried = false;
    s.x0 = p->x;
    s.y0 = p->y;
    s.t0 = p->t_us;
    s.open0 = s.open.x;
    s.scroll0 = s.scroll.x;
    if (alarm_ui_covers()) {
        s.stroke = STROKE_ALARM;    /* the ring screen takes every touch */
    } else if (lock_sleeping()) {
        s.stroke = STROKE_WAKE;     /* a tap wakes the screen; nothing else gets the touch */
    } else if (lock_menu_open()) {
        s.stroke = STROKE_MENU;
        lock_menu_touch(p->x, p->y);
    } else if (keyboard_open()) {
        s.stroke = STROKE_KEYBOARD;     /* the sheet takes every touch: no edges, no home bar */
        keyboard_down(p->x, p->y);
    } else if (s.open.x >= 1.0f) {
        /* Open Control Center: its sliders follow the finger at once, anything else on it drags
         * the shade (a tap on empty glass closes it, see stroke_end) */
        s.stroke = p->y >= (int)s.open.x ? STROKE_BELOW_SHADE
                   : s.open.x >= SHADE_H - 1 && slider_grab(p->x, p->y, true) ? STROKE_SLIDER : STROKE_SHADE;
    } else if (s.sw_open) {
        s.stroke = p->y >= H - HOME_ZONE ? STROKE_HOME : STROKE_SWITCHER;
    } else if (p->y < EDGE_ZONE) {
        s.stroke = STROKE_SHADE;
    } else if (lock_covers()) {
        s.stroke = STROKE_LOCK;     /* swipe up anywhere unlocks */
    } else if (p->y >= H - HOME_ZONE) {
        s.stroke = STROKE_HOME;
    } else if (p->x < BACK_EDGE && s.fg) {
        s.stroke = STROKE_BACK;
    } else if (wheel_grab(p->x, p->y)) {
        s.stroke = STROKE_WHEEL;    /* value wheel: follows the finger from the first pixel */
    } else if (slider_grab(p->x, p->y, false)) {
        s.stroke = STROKE_SLIDER;   /* follows the finger from the first pixel, no slop */
    } else {
        s.stroke = STROKE_APP;
        s.no_tap = scroll_touch(p->x, p->y);
    }
}

static void stroke_move(const cst9220_sample_t *p)
{
    const int dx = p->x - s.x0, dy = p->y - s.y0;
    if (s.stroke == STROKE_WHEEL) {
        wheel_drag(dy);
    } else if (s.stroke == STROKE_SLIDER) {
        slider_drag(dx, dy);
    }
    if (s.stroke == STROKE_MENU) {
        lock_menu_drag(dx);     /* the knob follows from the first pixel */
    }
    if (s.stroke == STROKE_KEYBOARD) {
        keyboard_move(p->x, p->y);   /* highlights follow the finger from the first pixel */
    }
    if (!s.moved) {
        if (abs(dx) <= TOUCH_SLOP && abs(dy) <= TOUCH_SLOP) {
            return;
        }
        s.moved = true;
        s.axis = abs(dx) > abs(dy) ? 1 : 2;
        if (s.stroke == STROKE_APP && s.axis == 1 && pager_grab(s.x0, s.y0)) {
            s.stroke = STROKE_PAGER;
        }
        if (s.stroke == STROKE_APP && s.axis == 2 && scroll_grab(s.x0, s.y0)) {
            s.stroke = STROKE_SCROLL;
        }
        if (s.stroke == STROKE_SWITCHER && s.axis == 2) {
            card_close_finish();    /* a card still flying away goes now */
            s.card_drag = card_at(s.x0, s.y0);
            s.card_y = (spring_t){ 0 };
        }
        if (s.stroke == STROKE_HOME && !s.sw_open && dy < 0) {
            /* Pull up: the app's picture follows the finger over the home screen, the
             * switcher fades in behind it */
            s.pulling = true;
            s.pull_from = s.fg ? s.fg->app : NULL;
            if (s.fg) {
                s.tr_app = s.pull_from;
                snap_app(s.fg);
                hide_foreground();
                s.tr_kind = TR_LIVE;
                tr_place(FULL);
            }
            switcher_show();
            if (s.pull_from && s.ncards) {
                s.tr_card = 0;      /* the app's own card is the picture in the finger */
                s.sw_from_app = true;
                os_node_set_visible(s.card[0], false);
            }
        }
    }
    switch (s.stroke) {
    case STROKE_SHADE: {
        const float o = s.open0 + (float)dy;
        s.open.x = o < 0 ? 0 : o > SHADE_H ? SHADE_H : o;
        s.open.v = 0;
        break;
    }
    case STROKE_PAGER:
        pager_drag(dx);
        break;
    case STROKE_BACK:
        if (!s.back_tried) {
            s.back_tried = true;
            s.back_live = s.fg && s.fg->app->back_gesture && s.fg->app->back_gesture(OS_BACK_BEGIN, 0);
        }
        if (s.back_live && s.fg) {
            s.fg->app->back_gesture(OS_BACK_MOVE, dx < 0 ? 0 : dx);
        }
        break;
    case STROKE_LOCK:
        lock_drag(dy);
        break;
    case STROKE_SCROLL:
        /* Counted from where the slop ended, so the content does not jump */
        scroll_drag(dy > 0 ? dy - TOUCH_SLOP : dy + TOUCH_SLOP);
        break;
    case STROKE_HOME: {
        const float up = dy < 0 ? (float)-dy : 0;
        if (s.pulling || s.tr_kind == TR_LIVE) {
            home_bar_pull((int)up);     /* follows the finger with the app picture */
        }
        if (s.pulling) {
            s.sw_p.x = TR_ONE * fminf(1.0f, up / 260.0f);
            s.sw_p.v = 0;
        }
        if (s.tr_kind == TR_LIVE) {
            /* Shrinks as it goes up (to ~40%), stays under the finger */
            const float w = W * (1.0f - 0.6f * fminf(1.0f, up / 320.0f));
            const float cy = fminf(H / 2.0f, (float)p->y - w * 0.42f);
            tr_place((trect_t){ W / 2.0f + dx * 0.7f, cy, w });
        }
        break;
    }
    case STROKE_SWITCHER:
        if (s.axis == 1) {
            const float max = s.ncards ? (float)(s.ncards - 1) * CARD_STEP : 0;
            float x = s.scroll0 - (float)dx;
            x = x < 0 ? x * 0.35f : x > max ? max + (x - max) * 0.35f : x;
            s.scroll.x = x;
            s.scroll.v = 0;
        } else if (s.card_drag >= 0) {
            s.card_y.x = dy < 0 ? (float)dy : (float)dy * 0.2f;
        }
        break;
    default:
        break;
    }
}

static void stroke_end(const cst9220_sample_t *hist, int i)
{
    const cst9220_sample_t *p = &hist[i];
    const bool tap = !s.moved && p->t_us - s.t0 < TAP_MAX_US;
    const int dx = p->x - s.x0, up = s.y0 - p->y;
    float vx, vy;
    stroke_velocity(hist, i, &vx, &vy);

    switch (s.stroke) {
    case STROKE_ALARM:
        if (tap) {
            alarm_ui_tap(p->x, p->y);
        }
        break;
    case STROKE_WAKE:
        if (tap) {
            lock_tap_wake();
        }
        break;
    case STROKE_KEYBOARD:
        keyboard_up(p->x, p->y);
        break;
    case STROKE_MENU:
        lock_menu_release(tap, s.x0, s.y0);
        break;
    case STROKE_LOCK:
        if (s.moved) {
            lock_release(p->y - s.y0, vy);
        }
        break;
    case STROKE_SHADE:
        if (s.moved) {
            s.open.target = vy > FLING_PX_S ? SHADE_H : vy < -FLING_PX_S ? 0 : s.open.x > SHADE_H / 2 ? SHADE_H : 0;
            s.open.v = vy;
        } else if (tap && s.open0 >= 1.0f && s.open.target > 0) {
            /* Open or still opening: a tap on a control works, a tap on empty glass closes it */
            os_node_t *hit = scene_hit(s.shade, s.x0, s.y0);
            if (hit) {
                scene_tap(hit);
            } else {
                s.open.target = 0;      /* tap on empty glass closes it */
            }
        } else if (tap && s.open0 < 1.0f) {
            /* A tap in the top edge zone is not a pull: it belongs to the app (header buttons) */
            app_tap(s.x0, s.y0);
        }
        break;
    case STROKE_BELOW_SHADE:
        if (tap) {
            s.open.target = 0;
        }
        break;
    case STROKE_BACK:
        if (s.back_live) {
            if (s.fg) {
                const bool commit = dx > W / 3 || (vx > FLING_PX_S && dx > 0);
                s.fg->app->back_gesture(commit ? OS_BACK_COMMIT : OS_BACK_CANCEL, dx < 0 ? 0 : dx);
            }
            s.back_live = false;
        } else if (dx > BACK_DISTANCE) {
            os_app_home();      /* at the app's first screen: home */
        }
        break;
    case STROKE_APP:
        if (tap && !s.no_tap) {
            app_tap(s.x0, s.y0);
        }
        break;
    case STROKE_SCROLL:
        scroll_release(vy);
        break;
    case STROKE_PAGER:
        pager_release(vx);
        break;
    case STROKE_SLIDER:
        slider_release(!s.moved, s.x0);
        break;
    case STROKE_WHEEL:
        wheel_release(!s.moved, p->y, vy);
        break;
    case STROKE_HOME:
        s.hb_y.target = 0;              /* any outcome: the bar springs back to rest */
        if (s.sw_open) {
            if (up > HOME_DISTANCE / 2) {
                switcher_close();
            }
        } else if (s.pulling) {
            s.pulling = false;
            const bool far = up > HOME_DISTANCE;
            if (s.tr_kind == TR_LIVE) {
                if (far && vy < -HOME_FLICK_PX_S) {
                    switcher_close();
                    tr_animate(TR_HOME, icon_rect(s.tr_app));        /* flick: into its icon */
                } else if (far) {
                    switcher_open();                                /* slow pull: into its card */
                    tr_animate(TR_SWITCHER, card_rect(0));
                } else {
                    switcher_close();
                    tr_animate(TR_CANCEL, FULL);                    /* not far enough: back */
                }
            } else if (far) {
                switcher_open();                                    /* from the home screen */
            } else {
                switcher_close();
            }
        }
        break;
    case STROKE_SWITCHER:
        if (tap) {
            const int c = card_at(s.x0, s.y0);
            if (c >= 0) {
                open_app(s.order[c]->app, card_rect(c), c);
            } else {
                switcher_close();
            }
        } else if (s.axis == 1) {
            int c = (int)lroundf(s.scroll.x / CARD_STEP);
            c += vx < -FLING_PX_S ? 1 : vx > FLING_PX_S ? -1 : 0;
            c = c < 0 ? 0 : c >= s.ncards ? (s.ncards ? s.ncards - 1 : 0) : c;
            s.scroll.target = (float)c * CARD_STEP;
            s.scroll.v = -vx;
        } else if (s.card_drag >= 0) {
            if (-s.card_y.x > CLOSE_DISTANCE || vy < -CLOSE_FLICK_PX_S) {
                /* Off the top, then the app closes (switcher_step) */
                s.card_closing = s.card_drag;
                s.card_y.v = vy < 0 ? vy : 0;
            } else {
                s.card_y.target = 0;
            }
        }
        break;
    default:
        break;
    }
    s.down = false;
    s.stroke = STROKE_NONE;
}

/* Every report since the last frame, in order: a lift and the next touch within one frame
 * are still two strokes */
static bool splash_active(void);

static void input_update(void)
{
    static int64_t last_t = -1;
    cst9220_sample_t hist[CST9220_HISTORY_LEN];
    const int n = (int)cst9220_get_history(hist, CST9220_HISTORY_LEN);
    for (int i = 0; i < n; i++) {
        if (hist[i].t_us <= last_t) {
            continue;
        }
        last_t = hist[i].t_us;
        if (splash_active()) {
            continue;   /* no touches during the boot splash */
        }
        lock_activity();
        if (hist[i].down) {
            if (!s.down) {
                stroke_start(&hist[i]);
            }
            stroke_move(&hist[i]);
        } else if (s.down) {
            stroke_end(hist, i);
        }
    }
}

/* ---- events ---- */

static void events_update(void)
{
    os_event_t e;
    while (bus_receive(&e)) {
        if (e.id == OS_EVT_SETTING_CHANGED) {
            if (!strcmp(e.key, OS_SETTING_WIFI)) {
                wifi_set_enabled(e.value != 0);
                cc_button_update(&s.wifi_btn, e.value);
                bar_layout();
            } else if (!strcmp(e.key, OS_SETTING_BT)) {
                bt_set_enabled(e.value != 0);
                cc_button_update(&s.bt_btn, e.value);
                bar_layout();
            } else if (!strcmp(e.key, OS_SETTING_MIC) || !strcmp(e.key, OS_SETTING_ASSISTANT)) {
                /* The wake word listens only while both the microphone and the assistant are on */
                voice_set_enabled(os_setting_get(OS_SETTING_MIC, 1) && os_setting_get(OS_SETTING_ASSISTANT, 1));
                if (!strcmp(e.key, OS_SETTING_ASSISTANT) && !e.value) {
                    assistant_stop();               /* returns at once; the call tears down */
                    os_app_quit("andromeda");
                }
            }
            if (!strcmp(e.key, OS_SETTING_MIC)) {
                cc_button_update(&s.mic_btn, e.value);
                bar_layout();
            } else if (!strcmp(e.key, OS_SETTING_BRIGHTNESS)) {
                os_slider_set(s.bright, e.value);     /* the panel follows in lock_frame */
            } else if (!strcmp(e.key, OS_SETTING_TZ)) {
                clock_apply_tz();
                bar_time();
            } else if (!strcmp(e.key, OS_SETTING_VOLUME)) {
                os_slider_set(s.volume, e.value);
            }
        } else if (e.id == OS_EVT_ALARM) {
            alarm_ui_event(&e);
        } else if (e.id == OS_EVT_BATTERY) {
            bar_layout();
        } else if (e.id == OS_EVT_WIFI) {
            bar_layout();
        } else if (e.id == OS_EVT_WAKE_WORD && os_alarm_ringing() < 0 &&
                   os_setting_get(OS_SETTING_ASSISTANT, 1)) {
            lock_wake_open();
            lock_activity();
            os_app_launch("andromeda");
        } else if (e.id == OS_EVT_TIME_TICK) {
            bar_time();
        }
        lock_event(&e);
        if (s.home->event) {
            s.home->event(&e);
        }
        for (int i = 0; i < s.nrun; i++) {
            if (s.run[i].app->event) {
                s.run[i].app->event(&e);
            }
        }
    }
}

/* ---- boot splash ----
 *
 * Black screen, the name fades in, holds, then the screen fades out to the home screen. The
 * fade-out is a translucent black rect over the whole screen: the renderer applies it as a tint
 * (no per-pixel blending), the name is small. Touches are ignored meanwhile.
 */

#define SPLASH_IN_START     0.20f
#define SPLASH_IN_END       0.90f
#define SPLASH_OUT_START    1.50f
#define SPLASH_OUT_END      2.00f

static struct {
    os_node_t *black, *name;
    float t;
    float out_t0;               /* when the fade-out began (it waits for the shell) */
} splash = { .out_t0 = -1 };

static float smooth(float a, float b, float t)
{
    const float k = fmaxf(0.0f, fminf(1.0f, (t - a) / (b - a)));
    return k * k * (3.0f - 2.0f * k);
}

static void splash_create(os_node_t *root)
{
    splash.black = os_node_rect(root, 0, 0, W, H, 0, OS_RGB(0, 0, 0));
    splash.name = os_node_group(root, W / 2, (H - 58) / 2);
    os_node_text(splash.name, 0, 0, OS_FONT_LARGE, OS_ALIGN_CENTER, PX_WHITE, OS_NAME);
    os_node_set_opacity(splash.name, 0);
}

static bool splash_active(void)
{
    return splash.black != NULL;
}

static void splash_step(float dt)
{
    if (!splash_active()) {
        return;
    }
    splash.t += dt;
    if (splash.out_t0 < 0 && s.built && splash.t >= SPLASH_OUT_START) {
        splash.out_t0 = splash.t;
    }
    const float in = smooth(SPLASH_IN_START, SPLASH_IN_END, splash.t);
    const float out = splash.out_t0 < 0 ? 0.0f
                      : smooth(splash.out_t0, splash.out_t0 + SPLASH_OUT_END - SPLASH_OUT_START, splash.t);
    os_node_set_opacity(splash.name, (uint8_t)lroundf(255.0f * in * (1.0f - out)));
    os_node_set_opacity(splash.black, (uint8_t)lroundf(255.0f * (1.0f - out)));
    if (out >= 1.0f) {
        os_node_destroy(splash.black);
        os_node_destroy(splash.name);
        splash.black = splash.name = NULL;
    }
}

/* ---- frame ---- */

static void shell_build(void);

void shell_frame(float dt)
{
    if (!s.built && __atomic_load_n(&s.services_ready, __ATOMIC_ACQUIRE)) {
        shell_build();
    }
    splash_step(dt);
    if (!s.built) {
        return;
    }
    lock_key(power_take_key());
    input_update();
    events_update();
    apply_app_requests();
    if (!(s.stroke == STROKE_SHADE && s.moved)) {
        spring_step(&s.open, dt);
        s.open.x = s.open.x < 0 ? 0 : s.open.x > SHADE_H ? SHADE_H : s.open.x;
    }
    shade_place();
    pager_step(dt);
    wheel_step(dt);
    anim_step(dt);
    scroll_step(dt);
    tr_step(dt);
    switcher_step(dt);
    keyboard_frame(dt);
    home_bar_step(dt);
    /* The status bar follows the signal strength; OS_EVT_WIFI covers state changes */
    s.wifi_t += dt;
    if (s.wifi_t >= 5.0f) {
        s.wifi_t = 0;
        bar_layout();
    }
    lock_frame(dt);
    /* The lock screen has its own big clock: the status bar time gives way to it */
    os_node_set_opacity(s.time, (uint8_t)lroundf(255.0f * (1.0f - lock_cover_amount())));
}

void shell_stats(char *buf, size_t len)
{
    int percent;
    bool charging;
    power_get(&percent, &charging);
    snprintf(buf, len, "splash=%d shade=%d wifi=%ld bt=%ld mic=%ld volume=%ld app=%s running=%d switcher=%d cards=%d page=%d battery=%d charging=%d drain=%.1f bright=%ld",
             splash_active() ? 1 : 0, (int)lroundf(s.open.x), (long)os_setting_get(OS_SETTING_WIFI, 0), (long)os_setting_get(OS_SETTING_BT, 0),
             (long)os_setting_get(OS_SETTING_MIC, 1), (long)os_setting_get(OS_SETTING_VOLUME, OS_VOLUME_DEFAULT),
             os_app_foreground()->id, s.nrun, s.sw_open ? 1 : 0, s.ncards, pager_first_page(), percent, charging ? 1 : 0,
             (double)(isnan(power_drain(30)) ? -1.0f : power_drain(30)),
             (long)os_setting_get(OS_SETTING_BRIGHTNESS, OS_BRIGHTNESS_DEFAULT));
    const size_t n = strlen(buf);
    if (n + 1 < len) {
        buf[n] = ' ';
        lock_stats(buf + n + 1, len - n - 1);
    }
}

/* ---- status ---- */

void os_get_status(os_status_t *out)
{
    out->fps = frame_fps();
    out->frames_drawn = frame_drawn();
    out->free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    out->total_internal = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
    out->total_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    out->free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    storage_usage(&out->storage_total, &out->storage_free);
    out->firmware_version = esp_app_get_description()->version;
    const esp_partition_t *p = esp_ota_get_running_partition();
    out->firmware_slot = p ? p->label : "?";
    power_get(&out->battery_percent, &out->charging);
    out->running_apps = s.nrun;
}

/* ---- start ---- */

/* The shell's scene, built on the UI task once the services are up (the splash runs meanwhile) */
static void shell_build(void)
{
    co5300_set_brightness((uint8_t)os_setting_get(OS_SETTING_BRIGHTNESS, OS_BRIGHTNESS_DEFAULT));
    scene_set_glass(wallpaper_level(WALLPAPER_LEVELS), wallpaper_raised());
    os_node_t *base = s.base;
    s.wallpaper = scene_image(base, 0, 0, W, H, WALLPAPER_W, WALLPAPER_H, wallpaper_level(0));
    s.app_layer = os_node_group(base, 0, 0);
    s.home_root = os_node_group(s.app_layer, 0, 0);
    pager_set_owner(s.home_root);
    slider_set_owner(s.home_root);
    scroll_set_owner(s.home_root);
    s.home->create(s.home_root);
    pager_set_owner(NULL);
    slider_set_owner(NULL);
    scroll_set_owner(NULL);
    s.home_bar = os_node_rect(base, HOME_BAR_X(HOME_BAR_W), HOME_BAR_Y, HOME_BAR_W, HOME_BAR_H, HOME_BAR_R, PX_WHITE);
    s.hb_y = (spring_t){ 0 };
    sw_create(base);
    s.tr_node = scene_image(base, 0, 0, W, H, W, H, s.full);
    os_node_set_visible(s.tr_node, false);
    s.tr_card = -1;
    /* The text input sheet sits over the apps and the switcher, under the lock screen */
    s.text_layer = os_node_group(base, 0, 0);
    lock_create_screen(base);
    shade_create(base);
    bar_create(base);   /* the status bar stays visible on the lock screen and Control Center */
    lock_create_top(base);
    s.built = true;
    ESP_LOGI(TAG, OS_NAME " %s started: %u apps, home %s, API v%d", esp_app_get_description()->version,
             (unsigned)s.napps, s.home->id, OS_API_VERSION);
}

os_node_t *shell_text_layer(void)
{
    return s.text_layer;
}

esp_err_t os_start(const os_config_t *config)
{
    ESP_RETURN_ON_FALSE(config && config->napps && config->napps <= MAX_APPS, ESP_ERR_INVALID_ARG, TAG, "apps");
    memcpy(s.apps, config->apps, config->napps * sizeof(*s.apps));
    s.napps = config->napps;
    for (size_t i = 0; i < s.napps && !s.home; i++) {
        s.home = !strcmp(s.apps[i]->id, config->home) ? s.apps[i] : NULL;
    }
    ESP_RETURN_ON_FALSE(s.home, ESP_ERR_NOT_FOUND, TAG, "home app %s", config->home);
    ESP_ERROR_CHECK(bus_init());
    if (settings_init() != ESP_OK) {
        ESP_LOGW(TAG, "running without persistent settings");
    }
    co5300_set_brightness((uint8_t)os_setting_get(OS_SETTING_BRIGHTNESS, OS_BRIGHTNESS_DEFAULT));

    /* Frames start now with the splash; the shell goes under it (base) once built */
    os_node_t *root = scene_root();
    s.base = os_node_group(root, 0, 0);
    splash_create(root);
    ESP_RETURN_ON_ERROR(frame_start(), TAG, "frame loop");

    /* The slow part (first boot formats the storage, the wallpaper takes a moment) */
    if (storage_init() != ESP_OK) {
        ESP_LOGW(TAG, "running without app storage");
    }
    if (config->storage_ready) {
        config->storage_ready();    /* installed apps register here (os_app_register) */
    }
    clock_init();
    console_start();
    ESP_RETURN_ON_ERROR(wallpaper_init(), TAG, "wallpaper");
    power_start();
    wifi_start();
    bt_start();
    net_start();
    assist_cfg_init();
    alarm_start();
    weather_start();
    ota_start();
    voice_start();
    s.full = heap_caps_malloc((size_t)W * H * 2, MALLOC_CAP_SPIRAM);
    ESP_RETURN_ON_FALSE(s.full, ESP_ERR_NO_MEM, TAG, "transition picture");
    __atomic_store_n(&s.services_ready, true, __ATOMIC_RELEASE);
    return ESP_OK;
}

void os_log(const char *text)
{
    ESP_LOGI("app", "%s", text);
}
