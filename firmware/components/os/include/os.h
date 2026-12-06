/*
 * Kvadra: the system layer ("OS") of the AMOLED-2.16 firmware: the API apps are written against.
 *
 * Apps describe their UI as a tree of nodes; the system owns the frame loop and draws the tree
 * (60 fps, synchronised with the panel scan, only the changed rows). App callbacks — create,
 * tap handlers, events — all run on the system UI task, one at a time, so apps need no locking.
 *
 * Screen layout (iOS-like): a transparent status bar on top (time, Wi-Fi, Bluetooth, battery),
 * the home indicator at the bottom (swipe up: home or the app switcher), the quick settings
 * shade from the top edge. Apps draw the whole screen and keep content inside the safe area.
 *
 * Everything here is plain C so that the same API can later be exported to loadable (WASM) apps.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "os_assets.h"

#ifdef __cplusplus
extern "C" {
#endif

#define OS_NAME             "Kvadra"
#define OS_API_VERSION      2
#define OS_SCREEN_W         480
#define OS_SCREEN_H         480
/* Safe area: the status bar above it, the home indicator below it */
#define OS_SAFE_TOP         48
#define OS_SAFE_BOTTOM      (OS_SCREEN_H - 28)

/* ---- colours: RGB565 in the panel's byte order ---- */

typedef uint16_t os_color_t;
#define OS_RGB(r, g, b) \
    ((os_color_t)(((((r) & 0xF8) | (((g) & 0xE0) >> 5))) | (((((g) & 0x1C) << 3) | (((b) & 0xF8) >> 3)) << 8)))

/* ---- design tokens (docs/GUIDELINES.md) ----
 * Dark iOS 18 palette, Kvadra accent = iOS indigo. Sizes for a desk gadget seen from 50–70 cm.
 * Greys are chosen to be exact in RGB565 (red/blue in steps of 8, green of 4): the iOS values
 * would round to greenish greys. */

#define OS_COLOR_BG             OS_RGB(0, 0, 0)         /* screens (AMOLED: off pixels) */
#define OS_COLOR_GROUP          OS_RGB(32, 32, 32)      /* grouped rows, cards */
#define OS_COLOR_FILL           OS_RGB(64, 64, 64)      /* inactive controls, tracks */
#define OS_COLOR_SEPARATOR      OS_RGB(56, 56, 56)
#define OS_COLOR_TEXT           OS_RGB(255, 255, 255)
#define OS_COLOR_SECONDARY      OS_RGB(152, 152, 160)   /* captions, values */
#define OS_COLOR_ACCENT         OS_RGB(94, 92, 230)     /* actions, links, "on" */
#define OS_COLOR_GREEN          OS_RGB(48, 209, 88)     /* switches on, charging */
#define OS_COLOR_RED            OS_RGB(255, 69, 58)     /* destructive, warnings */
#define OS_COLOR_ORANGE         OS_RGB(255, 159, 10)

#define OS_SPACE_XS             4                       /* spacing scale (multiples of 4) */
#define OS_SPACE_S              8
#define OS_SPACE_M              16
#define OS_SPACE_L              24
#define OS_SPACE_XL             32
#define OS_MARGIN               20                      /* screen edge to content */

#define OS_RADIUS_S             10                      /* small chips */
#define OS_RADIUS_M             18                      /* groups, cards */
#define OS_RADIUS_L             28                      /* modules, app icons */
#define OS_TOUCH_MIN            56                      /* smallest touch target side */

/* ---- events (system bus) ---- */

typedef enum {
    OS_EVT_SETTING_CHANGED = 1, /* key = setting, value = new value */
    OS_EVT_TIME_TICK,           /* once per second; value = seconds since boot */
    OS_EVT_APP_STARTED,         /* key = app id */
    OS_EVT_APP_STOPPED,         /* key = app id */
    OS_EVT_BATTERY,             /* value = percent | OS_BATTERY_CHARGING */
    OS_EVT_WIFI,                /* value = os_wifi_state_t: the connection state changed */
    OS_EVT_WIFI_SCAN_DONE,      /* value = number of networks found (os_wifi_scan_results) */
    OS_EVT_BT_SCAN_DONE,        /* value = number of devices found (os_bt_scan_results) */
    OS_EVT_VOICE_ACTIVITY,      /* speech-level sound at the microphone (at most ~4 per second while it
                                   lasts); value = level 0..255 */
    OS_EVT_NET_DONE,            /* HTTP(S) request finished: value = request id (os_net_result) */
    OS_EVT_NET_WS,              /* WebSocket state/frames: value = id, key = "open"|"msg"|"closed"|"error" */
    OS_EVT_WAKE_WORD,           /* wake word heard: value = averaged probability 0..255, key = the
                                   configured model's key ("andromeda"). The system opens the
                                   assistant app ("andromeda") */
    OS_EVT_OTA,                 /* firmware update state: value = os_ota_state_t, key = error code */
    OS_EVT_WEATHER,             /* weather updated: value = temperature °C, key = "ok"|"error" */
    OS_EVT_ALARM,               /* alarm state: value = alarm id, key = "fired"|"snoozed"|"stopped" */
    OS_EVT_ASSISTANT,           /* the voice session changed state: value = os_assist_state_t,
                                   key = error code while ERROR ("auth"|"quota"|"network"|"internal") */
} os_event_id_t;

#define OS_BATTERY_CHARGING 0x100
#define OS_KEY_MAX 16

typedef struct {
    uint16_t id;
    int32_t value;
    char key[OS_KEY_MAX];
} os_event_t;

/* Publish from any task. Delivered to every running app's event callback on the UI task. */
void os_publish(const os_event_t *event);

/* ---- settings (persistent, NVS) ---- */

#define OS_SETTING_BRIGHTNESS   "bright"    /* 10..255, default OS_BRIGHTNESS_DEFAULT */
#define OS_BRIGHTNESS_DEFAULT   255
#define OS_SETTING_WIFI         "wifi"      /* 0/1 */
#define OS_SETTING_WIFI_SLEEP   "wifi_sleep" /* 0/1: 0 (default) = the radio goes off while the screen is
                                             * asleep and wakes every 15 min for a 12 s sync window;
                                             * 1 = the station stays connected all the time */
#define OS_SETTING_BT           "bt"        /* 0/1 */
#define OS_SETTING_VOLUME       "volume"    /* 0..100, default OS_VOLUME_DEFAULT */
#define OS_VOLUME_DEFAULT       60
#define OS_SETTING_MIC          "mic"       /* 0/1: microphone allowed, default 1 */
#define OS_SETTING_ASSISTANT    "assistant" /* 0/1: voice assistant (wake word listening + calls), default 1 */
#define OS_SETTING_AUTOLOCK     "autolock"  /* seconds until the screen locks, 0 = never; default 60 */
#define OS_AUTOLOCK_DEFAULT     60
#define OS_SETTING_TZ           "tz"        /* minutes east of UTC, default OS_TZ_DEFAULT (Moscow) */
#define OS_TZ_DEFAULT           180
#define OS_SETTING_AOD          "aod"       /* 0/1: always-on display (clock on the locked screen), default 1 */
#define OS_SETTING_AOD_SAVER    "aod_saver" /* 0/1: power saver while asleep (AOD/off): idle the UI loop,
                                               * lower the CPU clock, deep Wi-Fi modem sleep; default 1 */

int32_t os_setting_get(const char *key, int32_t def);
/* Stores the value; publishes OS_EVT_SETTING_CHANGED when it changed */
esp_err_t os_setting_set(const char *key, int32_t value);
/* False when the key was never written (os_setting_get then returns the caller default) */
bool os_setting_present(const char *key);

/* ---- assistant (assistant_setup.c): NVS namespace "assist" ---- */

/* A stored string value ("relay_url", "relay_key", "relay_cert", "chatgpt_cookie", "voice", "language");
 * out may be NULL to test whether it is set. False when absent (or it does not fit cap). */
bool assist_cfg_get_str(const char *key, char *out, size_t cap);
/* A stored integer ("barge_in" 0..100, "mic_gain_db" 0..36, "cutoff" 0..255), or def. */
int assist_cfg_get_int(const char *key, int def);

typedef enum { OS_ASSIST_IDLE = 0, OS_ASSIST_CONNECTING, OS_ASSIST_LISTENING, OS_ASSIST_THINKING,
               OS_ASSIST_SPEAKING, OS_ASSIST_ENDED, OS_ASSIST_ERROR } os_assist_state_t;
/* Relay voice session (os/assistant.c): ESP_ERR_INVALID_STATE at once when relay_url is unset or
 * relay_key/relay_cert are missing. Returns immediately: the service task connects and publishes
 * states as OS_EVT_ASSISTANT; a start during a teardown is queued, not waited for. */
esp_err_t assistant_start(void);
/* Returns at once: the service task sends "end", plays the hangup cue, tears down and publishes
 * OS_EVT_ASSISTANT idle. */
void assistant_stop(void);
int assistant_state(void);

/* The local setup page (port 8080 over the Wi-Fi station), live until assist_setup_stop() or
 * 10 minutes without requests. url_out gets "http://<ip>:8080/", pin_out the 6-digit PIN. */
esp_err_t assist_setup_start(char url_out[64], char pin_out[8]);
void assist_setup_stop(void);
bool assist_setup_running(void);

/* ---- UI nodes ---- */

typedef struct os_node os_node_t;

typedef enum {
    OS_ALIGN_LEFT,      /* x is the left edge of the text */
    OS_ALIGN_CENTER,    /* x is the centre */
    OS_ALIGN_RIGHT,     /* x is the right edge */
} os_align_t;

/* Positions are relative to the parent */
os_node_t *os_node_group(os_node_t *parent, int x, int y);
os_node_t *os_node_rect(os_node_t *parent, int x, int y, int w, int h, int radius, os_color_t color);
/* UTF-8 text, one line; y is the top of the line (ascent + descent high) */
os_node_t *os_node_text(os_node_t *parent, int x, int y, os_font_t font, os_align_t align, os_color_t color,
                        const char *text);
os_node_t *os_node_icon(os_node_t *parent, int x, int y, os_icon_t icon, os_color_t color);
/* Frosted backdrop: the blurred, darkened wallpaper under the rectangle */
os_node_t *os_node_glass(os_node_t *parent, int x, int y, int w, int h, int radius);
/* Raised glass: a lighter frosted platter on top of glass (modules, buttons over the backdrop) */
os_node_t *os_node_glass_raised(os_node_t *parent, int x, int y, int w, int h, int radius);

/*
 * Horizontal pages, iOS home screen style: full screen width, swiped left and right with the
 * finger and snapping to a page; page dots at dots_y (relative to the pager).
 */
os_node_t *os_node_pager(os_node_t *parent, int y, int h, int pages, int dots_y);
/* Group of page i (0-based) to put content in; its origin is the page's top-left corner */
os_node_t *os_pager_page(os_node_t *pager, int i);

/*
 * Slider, iOS style: track from (x, y) w px long, y is its centre line. The finger drags the
 * knob, a tap on the track jumps there; cb gets every new integer value in min..max.
 */
typedef void (*os_slider_cb_t)(os_node_t *slider, int value, void *ctx);
os_node_t *os_node_slider(os_node_t *parent, int x, int y, int w, int min, int max, int value, os_slider_cb_t cb,
                          void *ctx);
/*
 * Control Center slider: a w x h (tall) platter filled from the bottom, an icon at the bottom.
 * The finger drags the level up and down.
 */
os_node_t *os_node_slider_fill(os_node_t *parent, int x, int y, int w, int h, os_icon_t icon, int min, int max,
                               int value, os_slider_cb_t cb, void *ctx);
/* Set the value without calling cb (ignored while the finger holds the slider) */
void os_slider_set(os_node_t *slider, int value);

/*
 * Vertical scroll view, iOS style: a w x h viewport at (x, y) that cuts its content; the finger
 * scrolls it with momentum and rubber-band ends, an indicator shows while it moves. Put content
 * under os_scroll_content() (its origin is the viewport's top-left at offset 0); the scrollable
 * height follows the content.
 */
os_node_t *os_node_scroll(os_node_t *parent, int x, int y, int w, int h);
os_node_t *os_scroll_content(os_node_t *scroll);
/* Current offset in px (0 = top) */
int os_scroll_offset(os_node_t *scroll);
/* node (a group) fades in as the offset goes from `from` to `to`: e.g. the compact title in a
 * fixed header once the large title has scrolled away */
void os_scroll_link_opacity(os_node_t *scroll, os_node_t *node, int from, int to);

void os_node_set_pos(os_node_t *node, int x, int y);
/* Spring the node to (x, y) (~0.2 s); done (optional) runs on arrival and may destroy the node */
typedef void (*os_anim_done_t)(os_node_t *node, void *ctx);
void os_node_animate_pos(os_node_t *node, int x, int y, os_anim_done_t done, void *ctx);
void os_node_set_size(os_node_t *node, int w, int h);
void os_node_set_color(os_node_t *node, os_color_t color);
void os_node_set_text(os_node_t *node, const char *text);
void os_node_set_visible(os_node_t *node, bool visible);
/* Rectangles: 255 = opaque, 0 = invisible (still tappable); blends over what is below */
void os_node_set_opacity(os_node_t *node, uint8_t opacity);

/* Width of the text in pixels */
int os_text_width(os_font_t font, const char *text);
/* Line height of a font (ascent + descent): a text node at y covers y .. y + height */
int os_font_height(os_font_t font);
/* Size of an icon in pixels */
void os_icon_size(os_icon_t icon, int *w, int *h);

typedef void (*os_tap_cb_t)(os_node_t *node, void *ctx);
/* Call cb when the node is tapped (its area) */
void os_node_on_tap(os_node_t *node, os_tap_cb_t cb, void *ctx);

/* Destroys the node and its children */
void os_node_destroy(os_node_t *node);

/* ---- apps ---- */

typedef enum { OS_BACK_BEGIN, OS_BACK_MOVE, OS_BACK_COMMIT, OS_BACK_CANCEL } os_back_phase_t;

typedef struct {
    const char *id;
    const char *name;
    os_color_t color;                       /* home screen icon background */
    os_icon_t icon;                         /* home screen icon */
    void (*create)(os_node_t *root);        /* build the UI under root (full screen) */
    void (*destroy)(void);                  /* optional: release app state; nodes are freed by the system */
    void (*event)(const os_event_t *event); /* optional: bus events (also while in the background) */
    bool (*back_gesture)(os_back_phase_t phase, int dx); /* optional: interactive back from the
                                               left edge. BEGIN: return false when there is
                                               nothing to go back to (the system then goes home
                                               on release). MOVE: finger dx (>= 0). COMMIT /
                                               CANCEL: release. */
} os_app_t;

/*
 * Open an app: started if it is not running, brought to the front otherwise. Apps stay loaded
 * when the user leaves them (the app switcher shows them) until closed there.
 * Takes effect after the current callback returns.
 */
void os_app_launch(const char *id);
/* Leave the foreground app (it keeps running) and go to the home screen */
void os_app_home(void);
/* Quit the calling app: it goes home (if in front) and then closes, gone from the switcher too */
void os_app_quit(const char *id);
/* Registered apps, in registration order */
size_t os_app_list(const os_app_t **out, size_t max);
const os_app_t *os_app_foreground(void);
/* The home screen tells where an app's icon is: apps open out of it and shrink back into it */
void os_app_set_icon_node(const os_app_t *app, os_node_t *node);

/* A line in the system log (serial console), tagged with the app */
void os_log(const char *text);

/*
 * Chart: the last `points` values as columns (iOS battery-chart style), newest on the right, in a
 * w x h box; values in min..max (clamped), columns in `color`, a faint baseline. Push values with
 * os_chart_push; the chart keeps them (no app storage needed).
 */
os_node_t *os_node_chart(os_node_t *parent, int x, int y, int w, int h, int points, int32_t min, int32_t max,
                         os_color_t color);
void os_chart_push(os_node_t *chart, int32_t value);

/*
 * Text input, iOS style: a sheet slides up over everything with a title, one text field and the
 * on-screen keyboard (Russian / English letters, digits and symbols). «Отмена» on the left closes
 * it with cb(NULL); done_label (e.g. "Подключиться") on the right, active once the text is not
 * empty, closes it with cb(text). secret: the field shows dots with an eye button to reveal.
 * One sheet at a time (a second call while open is ignored). Max 63 bytes of UTF-8.
 */
typedef void (*os_text_input_cb_t)(const char *text, void *ctx);
void os_text_input(const char *title, const char *initial, bool secret, const char *done_label,
                   os_text_input_cb_t cb, void *ctx);

/* ---- Wi-Fi (follows OS_SETTING_WIFI; the system reconnects to the saved network) ---- */

typedef enum { OS_WIFI_OFF, OS_WIFI_DISCONNECTED, OS_WIFI_CONNECTING, OS_WIFI_CONNECTED, OS_WIFI_FAILED } os_wifi_state_t;

typedef struct {
    char ssid[33];
    int8_t rssi;                /* dBm */
    bool secure;                /* needs a password */
    bool saved;                 /* credentials are stored */
} os_wifi_ap_t;

typedef struct {
    os_wifi_state_t state;
    char ssid[33];              /* current or last network */
    int8_t rssi;                /* dBm, when connected */
    char ip[16];                /* dotted IPv4, when connected */
    char mac[18];               /* this device */
} os_wifi_status_t;

/* Start a scan (only while Wi-Fi is on); OS_EVT_WIFI_SCAN_DONE when finished */
void os_wifi_scan(void);
/* Networks of the last scan: one entry per SSID (strongest), strongest first; returns the count */
size_t os_wifi_scan_results(os_wifi_ap_t *out, size_t max);
/* Connect (password may be NULL or "" for open networks); the credentials are saved once the
 * connection succeeds. Progress via OS_EVT_WIFI. */
esp_err_t os_wifi_connect(const char *ssid, const char *password);
/* Forget a saved network (disconnects if it is the current one) */
void os_wifi_forget(const char *ssid);
void os_wifi_get_status(os_wifi_status_t *out);
/* Signal 0..3 bars for an RSSI (status bar, lists) */
int os_wifi_bars(int rssi);

/* ---- Bluetooth (follows OS_SETTING_BT) ---- */

typedef struct {
    uint8_t addr[6];
    char name[32];              /* advertised name, "" if none */
    int8_t rssi;
} os_bt_device_t;

/* Scan for nearby Bluetooth LE devices for `seconds`; OS_EVT_BT_SCAN_DONE when finished */
void os_bt_scan(int seconds);
/* Devices of the last scan, named ones first, then by signal; returns the count */
size_t os_bt_scan_results(os_bt_device_t *out, size_t max);
/* This device's Bluetooth address as text, "" when Bluetooth is off */
void os_bt_get_address(char out[18]);

/* ---- value wheel (os/wheel.c) ---- */

typedef void (*os_wheel_cb_t)(os_node_t *wheel, int value, void *ctx);

/* Value wheel, iOS picker style: a w x h viewport (h an odd multiple of the 44 px row, e.g.
 * 5 x 44 = 220), the selected value on a light rounded band, two values visible above and
 * below. The finger drags the column 1:1 with momentum, the ends rubber-band, a release
 * snaps to one row and springs. digits 0 prints naturally, 2 zero-pads ("09"). cb gets every
 * user-driven change; os_wheel_set is silent. NULL: max <= min, w <= 0, h outside 44..308,
 * or the pool is full. */
os_node_t *os_node_wheel(os_node_t *parent, int x, int y, int w, int h, int min, int max, int value, int digits,
                         os_wheel_cb_t cb, void *ctx);
/* Set the value without calling cb; animated springs to it (ignored while the finger holds it) */
void os_wheel_set(os_node_t *wheel, int value, bool animated);
int os_wheel_value(os_node_t *wheel);

/* ---- firmware update (os/ota.c): GitHub releases of pijng/kvadra, ECDSA-signed ---- */

typedef enum {
    OS_OTA_IDLE = 0,
    OS_OTA_CHECKING,
    OS_OTA_AVAILABLE,
    OS_OTA_DOWNLOADING,
    OS_OTA_VERIFYING,
    OS_OTA_DONE,
    OS_OTA_ERROR,
} os_ota_state_t;

/* Ask GitHub for the latest release (needs Wi-Fi); progress via OS_EVT_OTA */
esp_err_t ota_check(void);
/* Download, verify and install the release found by ota_check, then reboot */
esp_err_t ota_install(void);
int ota_state(void);
/* Version of the available release ("" when none) */
void ota_available(char *out, size_t n);
/* 0..100 while downloading */
int ota_progress(void);
/* Release notes of the available release ("" when none) */
const char *ota_notes(void);

/* ---- diagnostics: breadcrumbs that survive a reset (os/diag.c) ---- */

/* First call of a boot: records the reset reason, keeps the previous boot's stages and logs
 * "last reset: …; last stages: …" at INFO */
void diag_start(void);
/* A breadcrumb in RTC_NOINT memory: stage name (<=15 bytes) + uptime ms; survives a panic or a
 * software reset, not a power cycle. Call from tasks only. */
void diag_stage(const char *name);

/* ---- weather (os/weather.c): open-meteo, no key, needs Wi-Fi ---- */

typedef struct {
    bool valid;                 /* data present (may be stale: see updated_s) */
    int16_t temp_c;
    int16_t tmax_c, tmin_c;     /* today */
    uint8_t code;               /* WMO weather code, as open-meteo returns it */
    uint32_t updated_s;         /* seconds since the last successful update */
    char city[32];              /* what the user typed */
} os_weather_t;

bool os_weather_get(os_weather_t *out);
/* Ask for an update now (ignored without Wi-Fi) */
void os_weather_refresh(void);
/* Geocode and store the city, then refresh; ESP_ERR_NOT_FOUND when nothing matched */
esp_err_t os_weather_set_city(const char *name);
/* Russian one-line description of a WMO code ("Ясно", "Дождь", …) */
const char *os_weather_text(uint8_t code);

/* ---- alarms (os/alarm.c; the ringing screen is os/alarm_ui.c) ---- */

#define OS_ALARM_MAX        8

typedef struct {
    uint8_t id;             /* 0 .. OS_ALARM_MAX-1 */
    bool enabled;
    uint8_t hour, minute;   /* local time */
    uint8_t days;           /* bit 0 = Monday .. bit 6 = Sunday; 0 = once (it then switches itself off) */
    char label[24];         /* UTF-8; "" shows «Будильник» */
    uint8_t sound;          /* 0..2: «Сигнал», «Мягкий», «Радио» */
    bool snooze;            /* offer the Snooze button */
    uint8_t volume;         /* 0..100: the alarm's own volume */
} os_alarm_t;

/* Stored alarms, one entry per id (disabled ones included); returns the count */
size_t os_alarm_list(os_alarm_t *out, size_t max);
/* Insert or replace by id (an unused id = a new alarm); false when the store is full */
esp_err_t os_alarm_set(const os_alarm_t *a);
void os_alarm_delete(uint8_t id);
/* Local unix time of the next ringing, 0 when nothing is enabled (snooze included) */
int64_t os_alarm_next(void);
/* The ringing screen: done / again in 9 minutes */
void os_alarm_stop(void);
void os_alarm_snooze(void);
/* Id of the alarm ringing now, -1 when silent */
int os_alarm_ringing(void);

/* ---- network: HTTP(S) requests and WebSockets (need Wi-Fi CONNECTED) ---- */

/* The Wi-Fi station and the background network budget.
 *
 * Foreground: while the screen is awake the station stays up and requests run unrestricted.
 * Sleep policy (OS_SETTING_WIFI_SLEEP): 1 = the station stays up through sleep; 0 = the station
 * is disconnected while the screen sleeps and comes back only in sync windows — every 15 min
 * for 12 s by default, overridable from the console with `wifi period <s>` / `wifi window <s>`.
 * A window is the ONLY background network opportunity: it is not extended for outstanding
 * requests (a keep-alive or WebSocket would hold it open forever) and it is never moved earlier
 * on an app's request. A request issued while the station is down fails at once with
 * OS_NET_ERR_STATE; requests cut by the close finish with OS_NET_ERR_WINDOW. Nothing is queued
 * by the system.
 */

typedef enum {
    OS_NET_OK = 0,
    OS_NET_ERR_ARG = -1,        /* bad method/url/arguments */
    OS_NET_ERR_STATE = -2,      /* Wi-Fi is not connected, or the net service is not running */
    OS_NET_ERR_BUSY = -3,       /* 4 requests outstanding or the queue is full */
    OS_NET_ERR_TIMEOUT = -4,
    OS_NET_ERR_CANCELED = -5,
    OS_NET_ERR_FAIL = -6,       /* DNS/TCP/TLS/HTTP failure */
    OS_NET_ERR_WINDOW = -7,     /* the sync window closed with the request in flight */
    OS_NET_ERR_PERM = -8,       /* the app has no network permission (WASM apps: app.json) */
} os_net_err_t;

#define OS_NET_MAX_BODY (256 * 1024)

typedef struct {
    int status;                 /* HTTP status, or a negative os_net_err_t */
    const void *body;           /* PSRAM, valid until os_net_free */
    size_t len;
    bool truncated;             /* body cut at OS_NET_MAX_BODY (or the peer stalled mid-body) */
    uint32_t elapsed_ms;
} os_net_result_t;

typedef struct {
    bool open;      /* a sync window is open right now */
    int ms_left;    /* while open: the rest of the window, else 0 */
    int ms_next;    /* while closed: until the next window opens, else 0 */
} os_net_window_t;

/* The background network budget: apps and services plan around it instead of guessing. With the
 * station kept up (foreground, or wifi_sleep = 1) it reports open = true and ms_left = -1. */
void os_net_window(os_net_window_t *out);

/* Queue an HTTP(S) request (method NULL = GET; headers "K: V\r\n" or NULL; body may be NULL).
 * Returns the request id (> 0) or a negative os_net_err_t at once. OS_EVT_NET_DONE (value = id)
 * when finished; read with os_net_result, release with os_net_free. Max 4 outstanding. */
int os_net_request(const char *method, const char *url, const char *headers, const void *body, size_t body_len);
/* Response of a finished request; false while it runs or after free */
bool os_net_result(int id, os_net_result_t *out);
/* Ask the worker to stop (the event follows, status OS_NET_ERR_CANCELED); the id stays until free */
void os_net_cancel(int id);
/* Release the request/response (cancels and frees in the background if it is still running);
 * also releases a closed WebSocket */
void os_net_free(int id);

typedef enum {
    OS_NET_WS_PENDING = 0,
    OS_NET_WS_CONNECTING,
    OS_NET_WS_OPEN,
    OS_NET_WS_CLOSED,
    OS_NET_WS_ERROR,
} os_net_ws_state_t;

/* Open ws:// or wss:// (headers as for requests); returns the id or a negative os_net_err_t.
 * Connection progress via OS_EVT_NET_WS; on "msg" drain with os_net_ws_recv until it returns 0. */
int os_net_ws_open(const char *url, const char *headers);
/* As os_net_ws_open, but the server is verified against ca_pem (PEM) only, common name not
 * checked; ca_pem is copied into PSRAM for the connection's lifetime. Needs Wi-Fi CONNECTED. */
int os_net_ws_open_cert(const char *url, const char *headers, const char *ca_pem);
/* Queue one frame (text or binary); 0 queued, negative error. Send failures surface as a state change */
int os_net_ws_send(int id, const void *data, size_t len, bool binary);
/* Next received chunk: bytes copied (0 = nothing, -1 = cap too small, frame kept), sets *binary */
int os_net_ws_recv(int id, void *buf, size_t cap, bool *binary);
void os_net_ws_close(int id);
os_net_ws_state_t os_net_ws_state(int id);

/* ---- system status ---- */

typedef struct {
    float fps;                  /* frame loop rate (scan passes) */
    uint32_t frames_drawn;      /* frames that sent pixels, since boot */
    size_t free_internal;       /* bytes */
    size_t free_psram;
    size_t total_internal;      /* heap size, bytes */
    size_t total_psram;
    uint64_t storage_total;     /* app storage partition, bytes */
    uint64_t storage_free;
    const char *firmware_version;
    const char *firmware_slot;  /* running OTA slot */
    int battery_percent;        /* -1: unknown */
    bool charging;
    int running_apps;
} os_status_t;

void os_get_status(os_status_t *out);

/* ---- start ---- */

typedef struct {
    const os_app_t *const *apps;
    size_t napps;
    const char *home;           /* id of the home app (launcher) */
    void (*storage_ready)(void); /* optional: called once /storage is mounted, before the UI is
                                    built: register installed apps here (os_system.h) */
} os_config_t;

/* Start the system services and the UI task. Display and touch must be initialised. */
esp_err_t os_start(const os_config_t *config);

#ifdef __cplusplus
}
#endif
