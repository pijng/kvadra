/*
 * Lock screen, sleep (always-on display or a dark panel) and the power menu.
 *
 *   - Lock screen: the wallpaper darkened, the date and a large clock. Swipe up to unlock: it
 *     follows the finger and flies off the top (or springs back).
 *   - Sleep (PWR, auto-lock timeout, or idle on the lock screen): the panel brightness ramps
 *     down; at zero the picture is swapped for the always-on display (the clock in grey, moved by
 *     a few pixels every minute against AMOLED burn-in) and ramps up to a low level, or the panel
 *     is switched off. A tap or PWR wakes it: the lock screen ramps up from zero. Fades by panel
 *     brightness cost no drawing at all (a command per frame).
 *   - Power menu (long PWR), iOS style: the screen dims, two "slide to" capsules drop in from the
 *     top — power off and restart — and a cancel button rises from the bottom (no fades of the
 *     controls themselves: blending them would cost a frame). The knob follows the finger; released at the
 *     end it does the action, earlier it springs back.
 *
 * The shell routes touches here (lock_* stroke functions) and calls lock_frame() every frame.
 */
#include <math.h>
#include <stdio.h>
#include <time.h>

#include "co5300.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "os_internal.h"

#define W OS_SCREEN_W
#define H OS_SCREEN_H

static const char *TAG = "os.lock";

#define UNLOCK_DISTANCE     (H / 4)
#define UNLOCK_FLICK_PX_S   500.0f
#define LOCK_IDLE_US        8000000     /* the lock screen goes to sleep after this */
#define AOD_PERCENT         50          /* AOD panel brightness, % of the user's: bright enough to read,
                                         * dim enough for the battery (measured: 56 mA at 80 %, ~35 mA at 50 %) */
#define AOD_MIN_BRIGHTNESS  60
#define ALARM_MIN_BRIGHTNESS 90         /* the ring wakes the panel at least this bright */
#define ALARM_RAMP_OMEGA    5.0f        /* ~1 s ramp up to the ring brightness */
#define AOD_COLOR           OS_RGB(232, 232, 232)   /* near white (exact in RGB565) */
#define AOD_SKY             0           /* starry sky on the AOD: off for now (battery), the code stays; 1 = on */

/* Lock screen layout */
#define DATE_Y              72
#define CLOCK_Y             92
/* The weather line sits under the clock; it is static text, so the AOD power rules are kept
 * (only OS_EVT_WEATHER / OS_EVT_TIME_TICK change it) */
#define WEATHER_Y           262
#define WEATHER_ICON_GAP    6
#define WEATHER_STALE_S     (2 * 60 * 60)   /* older data shows «—» instead of the temperature */

/* Power menu layout: capsules with a knob that slides to the right end */
#define PILL_X              40
#define PILL_W              400
#define PILL_H              88
#define PILL_Y0             112
#define PILL_STEP           112
#define KNOB                72
#define KNOB_PAD            ((PILL_H - KNOB) / 2)
#define KNOB_TRAVEL         (PILL_W - 2 * KNOB_PAD - KNOB)
#define CANCEL              84
#define CANCEL_Y            316
#define MENU_SCRIM          200
#define MENU_TOP_OFF        (PILL_Y0 + PILL_STEP + PILL_H)     /* capsules start above the screen */
#define MENU_BOTTOM_OFF     (H - CANCEL_Y)                     /* cancel starts below it */

typedef enum { DISP_ON, DISP_AOD, DISP_OFF } disp_t;
typedef enum { ACT_NONE, ACT_POWER_OFF, ACT_RESTART } action_t;

/* One weather line: an icon of the condition and «+2° Ясно» / «−5° Снег»; hidden without data.
 * The AOD layout is two rows instead: the icon with «+2°» over the condition («Ясно») */
#define WEATHER_ICONS       9           /* OS_ICON_W_SUN .. OS_ICON_W_DRIZZLE, in that order */
_Static_assert(OS_ICON_W_DRIZZLE - OS_ICON_W_SUN == WEATHER_ICONS - 1, "weather icons are contiguous");
_Static_assert(OS_ICON_W_DRIZZLE_LARGE - OS_ICON_W_SUN_LARGE == WEATHER_ICONS - 1,
               "large weather icons are contiguous and in the same order");

typedef struct {
    os_node_t *group, *text, *text2, *icon[WEATHER_ICONS];
    int iw, ih;                 /* icon size of the set in use (26 or 36 px) */
    os_icon_t base;             /* first icon of the set: OS_ICON_W_SUN or OS_ICON_W_SUN_LARGE */
    bool aod;                   /* AOD layout: «+2°» beside the icon, the condition centred below */
} weather_line_t;

static const int8_t SHIFT[][2] = { { 0, 0 }, { 4, -3 }, { -3, 4 }, { 5, 5 }, { -4, -4 }, { 2, -5 }, { -5, 2 }, { 3, 3 } };

static struct {
    /* lock screen */
    os_node_t *layer, *date, *clock;
    weather_line_t wx;
    bool locked;
    spring_t slide;             /* layer y: 0 covering .. -H gone */
    bool dragging;
    /* sleep: black cover over everything, AOD clock on it */
    os_node_t *cover, *aod, *aod_date, *aod_clock;
    weather_line_t aod_wx;
    spring_t level;             /* panel brightness factor 0..1 (of the user's or the AOD level) */
    int brightness;             /* last value sent to the panel, -1: unknown */
    disp_t disp;                /* AOD or off, chosen when going to sleep */
    bool sleeping;              /* going to sleep or asleep */
    bool asleep;                /* the sleep picture is in (cover, AOD) */
    action_t action;            /* power off / restart once the panel is dark */
    int64_t last_input_us;
    int minute;
    int shift;
    /* alarm ring: the panel is up at the alarm brightness, no auto-lock */
    bool alarm;
    bool alarm_was_asleep;      /* the panel was asleep before the ring: go back to sleep after */
    int alarm_full;             /* brightness target while ringing */
    spring_t alarm_level;       /* 0..1 ramp to alarm_full */
    /* power menu */
    os_node_t *menu, *scrim, *top, *bottom, *pill[2], *knob[2], *label[2];
    bool menu_open;
    spring_t menu_p;            /* 0 hidden .. 1 shown */
    spring_t knob_x[2];
    int drag_knob;              /* -1: none */
    float knob0;
} L = { .drag_knob = -1, .minute = -1, .level = { 1, 0, 1 }, .brightness = -1,
        .alarm_full = ALARM_MIN_BRIGHTNESS };

static const char *const WEEKDAYS[] = { "Воскресенье", "Понедельник", "Вторник", "Среда", "Четверг", "Пятница",
                                        "Суббота" };
static const char *const MONTHS[] = { "января", "февраля", "марта",    "апреля",  "мая",    "июня",
                                      "июля",   "августа", "сентября", "октября", "ноября", "декабря" };

static void update_time(bool force)
{
    const time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    const int minute = tm.tm_yday * 1440 + tm.tm_hour * 60 + tm.tm_min;
    if (minute == L.minute && !force) {
        return;
    }
    L.minute = minute;
    char clock[8], date[48];
    snprintf(clock, sizeof(clock), "%02d:%02d", tm.tm_hour, tm.tm_min);
    snprintf(date, sizeof(date), "%s, %d %s", WEEKDAYS[tm.tm_wday], tm.tm_mday, MONTHS[tm.tm_mon]);
    os_node_set_text(L.clock, clock);
    os_node_set_text(L.date, date);
    os_node_set_text(L.aod_clock, clock);
    os_node_set_text(L.aod_date, date);
    if (L.asleep && L.disp == DISP_AOD) {
        /* Burn-in protection: the AOD picture moves a little every minute */
        L.shift = (L.shift + 1) % (int)(sizeof(SHIFT) / sizeof(SHIFT[0]));
        os_node_set_pos(L.aod, SHIFT[L.shift][0], SHIFT[L.shift][1]);
    }
}

static void clock_nodes(os_node_t *parent, os_color_t date_color, os_color_t clock_color, os_node_t **date,
                        os_node_t **clock)
{
    *date = os_node_text(parent, W / 2, DATE_Y, OS_FONT_HEADLINE, OS_ALIGN_CENTER, date_color, "");
    *clock = os_node_text(parent, W / 2, CLOCK_Y, OS_FONT_CLOCK, OS_ALIGN_CENTER, clock_color, "");
}

/* WMO weather code -> OS_ICON_W_* index; a clear night uses the moon */
static int weather_icon_index(uint8_t code)
{
    if (code <= 1) {
        const time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        return tm.tm_hour < 7 || tm.tm_hour >= 20 ? 1 : 0;
    }
    if (code == 2) {
        return 2;
    }
    if (code == 3) {
        return 3;
    }
    if (code == 45 || code == 48) {
        return 4;
    }
    if (code >= 51 && code <= 57) {
        return 8;
    }
    if (code >= 61 && code <= 67) {
        return 5;
    }
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) {
        return 6;
    }
    if (code >= 80 && code <= 82) {
        return 5;
    }
    if (code >= 95) {
        return 7;
    }
    return 3;
}

static void weather_line_create(os_node_t *parent, weather_line_t *l, bool aod)
{
    const os_font_t font = aod ? OS_FONT_SUBTITLE : OS_FONT_BODY;
    l->base = aod ? OS_ICON_W_SUN_LARGE : OS_ICON_W_SUN;
    const os_color_t color = aod ? AOD_COLOR : OS_COLOR_SECONDARY;
    l->aod = aod;
    l->group = os_node_group(parent, W / 2, WEATHER_Y);
    l->text = os_node_text(l->group, 0, 0, font, OS_ALIGN_LEFT, color, "");
    if (aod) {
        /* The condition under the icon + temperature row, in the AOD date style: the reading is
         * SUBTITLE, the condition stays HEADLINE like the date above it */
        l->text2 = os_node_text(l->group, 0, os_font_height(font), OS_FONT_HEADLINE, OS_ALIGN_CENTER, color, "");
    }
    os_icon_size(l->base, &l->iw, &l->ih);
    const int top = (os_font_height(font) - l->ih) / 2;
    for (int i = 0; i < WEATHER_ICONS; i++) {
        l->icon[i] = os_node_icon(l->group, 0, top, (os_icon_t)(l->base + i), color);
        os_node_set_visible(l->icon[i], false);
    }
    os_node_set_visible(l->group, false);
}

/* Lock line: «+2° Ясно», «−5° Снег», the temperature replaced by «—» when older than 2 h.
 * AOD: «+2°» beside the icon and «Ясно» centred under it; the icon and text are vertically
 * centred against each other in one HEADLINE row */
static void weather_line_show(weather_line_t *l, const os_weather_t *w)
{
    if (!l->group) {
        return;     /* not built yet (the AOD line appears with lock_create_top) */
    }
    if (!w || !w->valid) {
        os_node_set_visible(l->group, false);
        return;
    }
    const char *condition = os_weather_text(w->code);
    const bool stale = w->updated_s >= WEATHER_STALE_S;
    const int t = w->temp_c;
    const char *sign = t > 0 ? "+" : t < 0 ? "−" : "";
    const int abs_t = t < 0 ? -t : t;
    const int icon = weather_icon_index(w->code);
    for (int i = 0; i < WEATHER_ICONS; i++) {
        os_node_set_visible(l->icon[i], i == icon);
    }
    if (l->aod) {
        const os_font_t font = OS_FONT_SUBTITLE;
        char temp[24];
        if (stale) {
            snprintf(temp, sizeof(temp), "—");
        } else {
            snprintf(temp, sizeof(temp), "%s%d°", sign, abs_t);
        }
        os_node_set_text(l->text, temp);
        os_node_set_text(l->text2, condition);
        /* The icon + temperature pair is centred as a block; the condition sits exactly on W / 2 */
        const int total = l->iw + WEATHER_ICON_GAP + os_text_width(font, temp);
        os_node_set_pos(l->group, W / 2 - total / 2, WEATHER_Y);
        os_node_set_pos(l->text, l->iw + WEATHER_ICON_GAP, 0);
        os_node_set_pos(l->text2, total / 2, os_font_height(OS_FONT_SUBTITLE));
    } else {
        char buf[80];
        if (stale) {
            snprintf(buf, sizeof(buf), "— %s", condition);
        } else {
            snprintf(buf, sizeof(buf), "%s%d° %s", sign, abs_t, condition);
        }
        os_node_set_text(l->text, buf);
        const int total = l->iw + WEATHER_ICON_GAP + os_text_width(OS_FONT_BODY, buf);
        os_node_set_pos(l->group, (W - total) / 2, WEATHER_Y);
        os_node_set_pos(l->text, l->iw + WEATHER_ICON_GAP, 0);
    }
    os_node_set_visible(l->group, true);
}

/* Both lines follow the store: OS_EVT_WEATHER (a new reading) and OS_EVT_TIME_TICK (staleness) */
static void weather_update(void)
{
    os_weather_t w;
    const bool ok = os_weather_get(&w);
    weather_line_show(&L.wx, ok ? &w : NULL);
    weather_line_show(&L.aod_wx, ok ? &w : NULL);
}

/* ---- creation ---- */

void lock_create_screen(os_node_t *parent)
{
    L.layer = os_node_group(parent, 0, 0);
    scene_image(L.layer, 0, 0, W, H, WALLPAPER_W, WALLPAPER_H, wallpaper_dimmed());
    clock_nodes(L.layer, OS_COLOR_TEXT, OS_COLOR_TEXT, &L.date, &L.clock);
    weather_line_create(L.layer, &L.wx, false);
    os_node_rect(L.layer, HOME_BAR_X(HOME_BAR_W), HOME_BAR_Y, HOME_BAR_W, HOME_BAR_H, HOME_BAR_R, OS_COLOR_TEXT);
    os_node_set_visible(L.layer, false);
    L.slide = (spring_t){ .x = -H, .target = -H };
}

static void menu_create(os_node_t *parent)
{
    static const struct {
        os_icon_t icon;
        os_color_t knob_icon;
        const char *label;
    } PILLS[2] = { { OS_ICON_POWER, OS_COLOR_RED, "Выключить" }, { OS_ICON_RESTART, OS_RGB(0, 0, 0), "Перезагрузить" } };

    L.menu = os_node_group(parent, 0, 0);
    L.scrim = os_node_rect(L.menu, 0, 0, W, H, 0, OS_RGB(0, 0, 0));
    L.top = os_node_group(L.menu, 0, 0);
    L.bottom = os_node_group(L.menu, 0, 0);
    for (int i = 0; i < 2; i++) {
        const int y = PILL_Y0 + i * PILL_STEP;
        L.pill[i] = os_node_rect(L.top, PILL_X, y, PILL_W, PILL_H, PILL_H / 2, OS_COLOR_FILL);
        const int lx = PILL_X + KNOB_PAD + KNOB + (PILL_W - KNOB_PAD - KNOB) / 2;
        L.label[i] = os_node_group(L.top, lx, y + (PILL_H - os_font_height(OS_FONT_HEADLINE)) / 2);
        os_node_text(L.label[i], 0, 0, OS_FONT_HEADLINE, OS_ALIGN_CENTER, OS_COLOR_TEXT, PILLS[i].label);
        L.knob[i] = os_node_group(L.top, PILL_X + KNOB_PAD, y + KNOB_PAD);
        os_node_rect(L.knob[i], 0, 0, KNOB, KNOB, KNOB / 2, OS_COLOR_TEXT);
        int iw, ih;
        os_icon_size(PILLS[i].icon, &iw, &ih);
        os_node_icon(L.knob[i], (KNOB - iw) / 2, (KNOB - ih) / 2, PILLS[i].icon, PILLS[i].knob_icon);
    }
    os_node_rect(L.bottom, (W - CANCEL) / 2, CANCEL_Y, CANCEL, CANCEL, CANCEL / 2, OS_COLOR_FILL);
    int iw, ih;
    os_icon_size(OS_ICON_CLOSE, &iw, &ih);
    os_node_icon(L.bottom, (W - iw) / 2, CANCEL_Y + (CANCEL - ih) / 2, OS_ICON_CLOSE, OS_COLOR_TEXT);
    os_node_text(L.bottom, W / 2, CANCEL_Y + CANCEL + OS_SPACE_S, OS_FONT_CAPTION, OS_ALIGN_CENTER, OS_COLOR_TEXT,
                 "Отменить");
    os_node_set_visible(L.menu, false);
}

/* ---- AOD sky: softly twinkling stars and an occasional falling star ---- */

#define SKY_STARS           36
#define SKY_TAIL            32          /* segments of a falling star's tail */
#define SKY_TWINKLE_HZ      15          /* star updates per second: whole-screen redraws are costly */
#define SKY_COMET_SPEED     300.0f      /* px/s */
#define SKY_COMET_LIFE      1.4f        /* s */

static struct {
    os_node_t *star[SKY_STARS], *head, *tail[SKY_TAIL];
    float phase[SKY_STARS], rate[SKY_STARS];    /* twinkle: phase in turns, turns per second */
    uint8_t peak[SKY_STARS];                    /* brightest opacity */
    float t_tw;                                 /* time since the last twinkle update */
    float wait;                                 /* until the next falling star */
    bool comet;
    float cx, cy, vx, vy, age;
} K;

static float frand(void)
{
    return (float)(esp_random() & 0xFFFF) / 65535.0f;
}

static void sky_create(os_node_t *parent)
{
    for (int i = 0; i < SKY_STARS; i++) {
        int x, y;
        do {    /* keep the date and the clock clear */
            x = 8 + (int)(frand() * (W - 16));
            y = 8 + (int)(frand() * (H - 16));
        } while (y > 60 && y < 250 && x > 30 && x < W - 30);
        const int size = frand() < 0.3f ? 4 : 3;
        K.star[i] = os_node_rect(parent, x, y, size, size, 1, OS_RGB(225, 230, 255));
        K.phase[i] = frand();
        K.rate[i] = 1.0f / (3.0f + 4.0f * frand());
        K.peak[i] = (uint8_t)(110 + frand() * 145);
        os_node_set_opacity(K.star[i], 0);
    }
    for (int i = 0; i < SKY_TAIL; i++) {
        K.tail[i] = os_node_rect(parent, 0, 0, 3, 3, 1, OS_RGB(225, 230, 255));
        os_node_set_visible(K.tail[i], false);
    }
    K.head = os_node_rect(parent, 0, 0, 4, 4, 2, OS_RGB(255, 255, 255));
    os_node_set_visible(K.head, false);
    K.wait = 2.0f;
}

static void sky_comet_show(bool on)
{
    os_node_set_visible(K.head, on);
    for (int i = 0; i < SKY_TAIL; i++) {
        os_node_set_visible(K.tail[i], on);
    }
}

static void sky_step(float dt)
{
    K.t_tw += dt;
    if (K.t_tw >= 1.0f / SKY_TWINKLE_HZ) {
        for (int i = 0; i < SKY_STARS; i++) {
            K.phase[i] += K.rate[i] * K.t_tw;
            K.phase[i] -= floorf(K.phase[i]);
            /* 0.25 .. 1 of the peak, a smooth sine */
            const float v = 0.25f + 0.75f * (0.5f + 0.5f * sinf(K.phase[i] * 6.2831853f));
            os_node_set_opacity(K.star[i], (uint8_t)(K.peak[i] * v));
        }
        K.t_tw = 0;
    }

    if (!K.comet) {
        K.wait -= dt;
        if (K.wait > 0) {
            return;
        }
        /* From the upper part, down and to the left or right at 25..40 degrees */
        const float dir = frand() < 0.5f ? -1.0f : 1.0f, a = 0.45f + 0.25f * frand();
        K.cx = dir < 0 ? W * (0.45f + 0.5f * frand()) : W * (0.05f + 0.5f * frand());
        K.cy = H * 0.35f * frand();
        K.vx = dir * cosf(a) * SKY_COMET_SPEED;
        K.vy = sinf(a) * SKY_COMET_SPEED;
        K.age = 0;
        K.comet = true;
        sky_comet_show(true);
    }
    K.age += dt;
    if (K.age >= SKY_COMET_LIFE) {
        K.comet = false;
        K.wait = 3.0f + 5.0f * frand();
        sky_comet_show(false);
        return;
    }
    K.cx += K.vx * dt;
    K.cy += K.vy * dt;
    /* Fades in fast, out over the last half */
    const float life = K.age / SKY_COMET_LIFE;
    const float fade = fminf(life * 8.0f, 1.0f) * (life < 0.65f ? 1.0f : 1.0f - (life - 0.65f) / 0.35f);
    os_node_set_pos(K.head, (int)K.cx - 1, (int)K.cy - 1);
    os_node_set_opacity(K.head, (uint8_t)(255 * fade));
    /* The tail: segments back along the path, each fainter */
    const float len = fminf(K.age * SKY_COMET_SPEED, 96.0f);
    for (int i = 0; i < SKY_TAIL; i++) {
        const float k = (float)(i + 1) / SKY_TAIL;
        os_node_set_pos(K.tail[i], (int)(K.cx - K.vx / SKY_COMET_SPEED * len * k),
                        (int)(K.cy - K.vy / SKY_COMET_SPEED * len * k));
        os_node_set_opacity(K.tail[i], (uint8_t)(255 * fade * (1.0f - k * k)));
    }
}

void lock_create_top(os_node_t *parent)
{
    menu_create(parent);
    L.cover = os_node_rect(parent, 0, 0, W, H, 0, OS_RGB(0, 0, 0));   /* opaque, shown only asleep */
    os_node_set_visible(L.cover, false);
    L.aod = os_node_group(parent, 0, 0);
    if (AOD_SKY) {
        sky_create(L.aod);
    }
    clock_nodes(L.aod, AOD_COLOR, AOD_COLOR, &L.aod_date, &L.aod_clock);
    weather_line_create(L.aod, &L.aod_wx, true);
    weather_update();       /* both lines exist now: show what the store already has */
    os_node_set_visible(L.aod, false);
    /* The ringing screen, over the sleep cover and the AOD clock */
    alarm_ui_create(parent);
    L.last_input_us = esp_timer_get_time();
    update_time(true);
}

/* ---- state ---- */

static int user_brightness(void)
{
    return os_setting_get(OS_SETTING_BRIGHTNESS, OS_BRIGHTNESS_DEFAULT);
}

static void set_brightness(int b)
{
    if (b != L.brightness) {
        L.brightness = b;
        co5300_set_brightness((uint8_t)b);
        frame_wake();       /* a ramp step is an input to the frame: the loop must not idle over it */
    }
}

static void menu_close_now(void);

static void sleep_now(void)
{
    if (L.sleeping) {
        return;
    }
    L.sleeping = true;
    L.level.target = 0;
    L.disp = os_setting_get(OS_SETTING_AOD, 1) ? DISP_AOD : DISP_OFF;
    ESP_LOGI(TAG, "sleep (%s)", L.disp == DISP_AOD ? "always-on display" : "display off");
}

/* At zero brightness: swap the picture for the sleep one */
static void enter_sleep_picture(void)
{
    L.asleep = true;
    menu_close_now();
    L.locked = true;
    L.slide = (spring_t){ 0 };
    L.dragging = false;
    shell_on_lock();
    os_node_set_visible(L.cover, true);
    os_node_set_visible(L.aod, L.disp == DISP_AOD);
    if (L.disp == DISP_AOD) {
        L.shift = 0;
        os_node_set_pos(L.aod, 0, 0);
        L.level.target = 1;     /* up to the AOD level */
    } else {
        co5300_set_power(false);
    }
}

static void wake(void)
{
    if (!L.sleeping) {
        return;
    }
    if (L.asleep) {
        /* From the dim clock or a dark panel: the lock screen ramps up from zero */
        set_brightness(0);
        if (L.disp == DISP_OFF) {
            co5300_set_power(true);
        }
        os_node_set_visible(L.cover, false);
        os_node_set_visible(L.aod, false);
        L.asleep = false;
        L.level = (spring_t){ 0 };
    }
    L.sleeping = false;
    L.level.target = 1;
    L.last_input_us = esp_timer_get_time();
}

static void menu_open(void)
{
    L.menu_open = true;
    L.menu_p.target = 1;
    L.knob_x[0] = L.knob_x[1] = (spring_t){ 0 };
    L.drag_knob = -1;
}

static void menu_close(void)
{
    L.menu_open = false;
    L.menu_p.target = 0;
    L.drag_knob = -1;
}

static void menu_close_now(void)
{
    menu_close();
    L.menu_p = (spring_t){ 0 };
}

void lock_key(power_key_t key)
{
    if (key == POWER_KEY_NONE || L.action != ACT_NONE || L.alarm) {
        return;             /* the ring screen owns the device until Стоп / Отложить */
    }
    if (key == POWER_KEY_LONG) {
        wake();
        menu_open();
    } else if (L.menu_open) {
        menu_close();
    } else if (L.sleeping) {
        wake();
    } else {
        sleep_now();
    }
}

void lock_tap_wake(void)
{
    wake();
}

void lock_alarm_wake(int brightness)
{
    if (brightness < ALARM_MIN_BRIGHTNESS) {
        brightness = ALARM_MIN_BRIGHTNESS;
    }
    L.alarm_was_asleep = L.sleeping;
    float from = 0.0f;
    if (L.sleeping) {
        /* Same as wake(), but the lock screen stays locked */
        if (L.asleep) {
            set_brightness(0);
            if (L.disp == DISP_OFF) {
                co5300_set_power(true);
            }
            os_node_set_visible(L.cover, false);
            os_node_set_visible(L.aod, false);
            L.asleep = false;
        }
        L.sleeping = false;
        L.level = (spring_t){ 1.0f, 0.0f, 1.0f };
    } else if (L.brightness > 0) {
        /* Already on: ramp from where the panel is, no dip */
        from = (float)L.brightness / (float)brightness;
        from = fminf(from, 1.0f);
    }
    L.alarm = true;
    L.alarm_full = brightness;
    L.alarm_level = (spring_t){ .x = from, .target = 1.0f };
    L.last_input_us = esp_timer_get_time();
}

void lock_alarm_sleep_if_was(void)
{
    if (!L.alarm) {
        return;
    }
    L.alarm = false;
    if (L.alarm_was_asleep) {
        L.alarm_was_asleep = false;
        sleep_now();        /* ramps down, then the AOD or a dark panel again */
    }
}

void lock_wake_open(void)
{
    /* The assistant answers like Siri: the screen wakes and the lock screen slides away (there
     * is no passcode, so this is the same as a swipe up) */
    wake();
    if (L.locked) {
        L.slide.target = -H;
    }
}

void lock_activity(void)
{
    L.last_input_us = esp_timer_get_time();
}

bool lock_sleeping(void)
{
    return L.sleeping;
}

/* Asleep and nothing of the sleep picture is still moving: the frame loop may idle (the power
 * saver). The brightness ramp ends at L.level == target, which is also the last set_brightness;
 * no menu, no ring and no drag can be running while asleep. */
bool lock_sleep_settled(void)
{
    return L.sleeping && L.asleep && !L.menu_open && !L.alarm && L.action == ACT_NONE && !L.dragging &&
           L.level.x == L.level.target && L.slide.x == L.slide.target;
}

bool lock_menu_open(void)
{
    return L.menu_open;
}

bool lock_covers(void)
{
    return L.locked;
}

float lock_cover_amount(void)
{
    return L.locked ? 1.0f + L.slide.x / (float)H : 0.0f;
}

/* ---- lock screen strokes ---- */

void lock_drag(int dy)
{
    L.dragging = true;
    /* Up follows the finger; down only a little (rubber band) */
    L.slide.x = dy < 0 ? (float)dy : (float)dy * 0.2f;
    L.slide.v = 0;
}

void lock_release(int dy, float vy)
{
    L.dragging = false;
    if (-dy > UNLOCK_DISTANCE || vy < -UNLOCK_FLICK_PX_S) {
        L.slide.target = -H;
        L.slide.v = fminf(vy, 0);
        ESP_LOGI(TAG, "unlocked");
    } else {
        L.slide.target = 0;
    }
}

/* ---- power menu strokes ---- */

void lock_menu_touch(int x, int y)
{
    L.drag_knob = -1;
    for (int i = 0; i < 2; i++) {
        int kx, ky;
        scene_origin(L.knob[i], &kx, &ky);
        if (x >= kx - 12 && x < kx + KNOB + 12 && y >= ky - 12 && y < ky + KNOB + 12) {
            L.drag_knob = i;
            L.knob0 = L.knob_x[i].x;
        }
    }
}

void lock_menu_drag(int dx)
{
    if (L.drag_knob < 0) {
        return;
    }
    const float x = L.knob0 + (float)dx;
    L.knob_x[L.drag_knob].x = x < 0 ? 0 : x > KNOB_TRAVEL ? KNOB_TRAVEL : x;
    L.knob_x[L.drag_knob].v = 0;
}

void lock_menu_release(bool tap, int x, int y)
{
    const int k = L.drag_knob;
    L.drag_knob = -1;
    if (k >= 0) {
        if (L.knob_x[k].x >= KNOB_TRAVEL * 0.92f) {
            L.knob_x[k].x = L.knob_x[k].target = KNOB_TRAVEL;
            L.action = k == 0 ? ACT_POWER_OFF : ACT_RESTART;
            ESP_LOGI(TAG, "%s", k == 0 ? "power off" : "restart");
            settings_flush();
            L.level.target = 0;
        } else {
            L.knob_x[k].target = 0;
        }
        return;
    }
    const int cx = W / 2, cy = CANCEL_Y + CANCEL / 2;
    if (tap && (x - cx) * (x - cx) + (y - cy) * (y - cy) <= (CANCEL / 2 + 12) * (CANCEL / 2 + 12)) {
        menu_close();
    }
}

/* ---- frame ---- */

static void place_menu(float dt)
{
    spring_step(&L.menu_p, dt);
    const float p = fminf(fmaxf(L.menu_p.x, 0), 1);
    os_node_set_visible(L.menu, p > 0.0f);
    if (p <= 0.0f) {
        return;
    }
    os_node_set_opacity(L.scrim, (uint8_t)lroundf(MENU_SCRIM * p));
    os_node_set_pos(L.top, 0, (int)lroundf(-MENU_TOP_OFF * (1.0f - p)));
    os_node_set_pos(L.bottom, 0, (int)lroundf(MENU_BOTTOM_OFF * (1.0f - p)));
    for (int i = 0; i < 2; i++) {
        if (L.drag_knob != i) {
            spring_step(&L.knob_x[i], dt);
        }
        const float kx = L.knob_x[i].x;
        os_node_set_pos(L.knob[i], PILL_X + KNOB_PAD + (int)lroundf(kx), PILL_Y0 + i * PILL_STEP + KNOB_PAD);
        /* The label fades out over the first half of the way */
        const float a = 1.0f - fminf(1.0f, 2.0f * kx / KNOB_TRAVEL);
        os_node_set_opacity(L.label[i], (uint8_t)lroundf(255 * a));
    }
}

void lock_frame(float dt)
{
    const int64_t now = esp_timer_get_time();
    update_time(false);

    /* A voice session counts as activity: no auto-lock / AOD while the assistant is on a call */
    if (assistant_state() != OS_ASSIST_IDLE) {
        L.last_input_us = now;
    }

    /* Auto-lock: idle in an app or at home, or (shorter) on the lock screen. Not while ringing */
    if (!L.sleeping && !L.menu_open && !L.alarm && L.action == ACT_NONE) {
        const int64_t autolock = (int64_t)os_setting_get(OS_SETTING_AUTOLOCK, OS_AUTOLOCK_DEFAULT) * 1000000;
        const int64_t limit = L.locked && L.slide.target == 0 ? LOCK_IDLE_US : autolock;
        if (limit > 0 && now - L.last_input_us > limit) {
            sleep_now();
        }
    }

    /* Panel brightness: ramps to zero for sleep / power off, up to the user's or AOD level */
    spring_step(&L.level, dt);
    L.level.x = fminf(fmaxf(L.level.x, 0), 1);
    if (L.level.target == 0 && L.level.x == 0) {
        if (L.action == ACT_POWER_OFF) {
            power_off();
        } else if (L.action == ACT_RESTART) {
            esp_restart();
        } else if (L.sleeping && !L.asleep) {
            enter_sleep_picture();
        }
    }
    if (!(L.asleep && L.disp == DISP_OFF)) {
        int full = user_brightness();
        float level = L.level.x;
        if (L.alarm) {
            spring_step_omega(&L.alarm_level, dt, ALARM_RAMP_OMEGA);
            L.alarm_level.x = fminf(fmaxf(L.alarm_level.x, 0.0f), 1.0f);
            if (L.alarm_full > full) {
                full = L.alarm_full;
            }
            level = L.alarm_level.x;
        } else if (L.asleep) {
            full = full * AOD_PERCENT / 100 < AOD_MIN_BRIGHTNESS ? AOD_MIN_BRIGHTNESS : full * AOD_PERCENT / 100;
        }
        /* Perceived brightness is roughly the square root of the level: ramp in squares */
        set_brightness((int)lroundf(full * level * level));
    }

    if (AOD_SKY && L.asleep && L.disp == DISP_AOD) {
        sky_step(dt);
    }

    /* Lock screen */
    if (!L.dragging) {
        spring_step_omega(&L.slide, dt, 22.0f);
    }
    if (L.locked && L.slide.target == -H && L.slide.x <= -H + 0.5f) {
        L.locked = false;
    }
    os_node_set_visible(L.layer, L.locked);
    os_node_set_pos(L.layer, 0, (int)lroundf(L.slide.x));

    place_menu(dt);
}

/* The shell forwards every bus event here: weather readings and the 1 Hz tick refresh the line */
void lock_event(const os_event_t *e)
{
    if (e->id == OS_EVT_WEATHER || e->id == OS_EVT_TIME_TICK) {
        weather_update();
    }
}

void lock_stats(char *buf, size_t len)
{
    snprintf(buf, len, "locked=%d display=%s menu=%d", L.locked ? 1 : 0,
             !L.sleeping ? "on" : L.disp == DISP_AOD ? "aod" : "off", L.menu_open ? 1 : 0);
}
