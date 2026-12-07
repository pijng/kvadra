/* Internal interfaces between the OS services (not part of the app API). */
#pragma once

#include <time.h>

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
/* Set the clock: system time and the RTC (UTC) */
void clock_set(time_t utc);
/* Apply the time zone setting to localtime() */
void clock_apply_tz(void);
void console_start(void);
/* Frame pacing when the panel scan position is unknown: PACE_BURST writes bands as fast as
 * possible; PACE_RATE_DOWN / _UP write them at the scan speed (row_ns per line), top-down
 * (default: the board is mounted on its right side and the scan runs top to bottom of the
 * picture) or bottom-up. Service console "pace" / "rowns" / "madctl", for bring-up. */
enum { PACE_BURST, PACE_RATE_DOWN, PACE_RATE_UP };
void frame_set_pacing(int mode, int row_ns);
void frame_get_pacing(int *mode, int *row_ns);
/* Battery monitor task (AXP2101): publishes OS_EVT_BATTERY on changes */
void power_start(void);
/* Last known state; percent -1 when unknown */
void power_get(int *percent, bool *charging);
typedef enum { POWER_KEY_NONE, POWER_KEY_SHORT, POWER_KEY_LONG } power_key_t;
/* The last PWR key press since the previous call (long wins) */
power_key_t power_take_key(void);
/* Cut the power (the PMU turns everything off; PWR turns it back on) */
void power_off(void);
/* Print the charger registers (service console "pmu") */
void power_dump(void);
void power_dump_range(unsigned from, unsigned to);
float power_drain(int minutes);
/* Same, and the window the value is based on: a 1 % gauge over 10 min is worth ±6 %/h */
float power_drain_span(int minutes, int *span_min);
/* Whole battery session (12 h of history): %/h, the minutes covered and the points lost */
float power_drain_session(int *span_min, int *pct_drop);
void power_drain_reset(void);
int power_vbat(void);

/* The pack in this build (3.7 V 1000 mAh); the console turns the gauge slope into mA with it */
#define BAT_CAPACITY_MAH 1000
bool power_reg_write(unsigned reg, unsigned val);

/* ---- radio services (wifi.c, bt.c): started by os_start, enabled by their settings ---- */
/* The chip has a radio (false in the emulator: no factory MAC) */
bool radio_present(void);
void wifi_start(void);
esp_err_t net_start(void);
/* wifi.c closed a sync window: in-flight requests finish with OS_NET_ERR_WINDOW */
void net_window_closed(void);
void wifi_set_enabled(bool on);
void bt_start(void);
void bt_set_enabled(bool on);

/* ---- audio and wake word (audio.c, voice*.c) ---- */
/* Microphone capture: ES7210 + I2S RX, 16 kHz mono int16. Start/stop free everything. */
esp_err_t audio_start(void);
void audio_stop(void);
bool audio_running(void);
/* Blocking read of n mono samples (10 ms = 160); false on timeout/stopped */
bool audio_read(int16_t *out, size_t n, int timeout_ms);
/* Speaker: ES8311 DAC on the same I2S0 port, 16 kHz mono int16. audio_play_write() blocks up to
 * timeout_ms per 10 ms block and returns the samples consumed. */
esp_err_t audio_play_start(void);
void audio_play_stop(void);
size_t audio_play_write(const int16_t *pcm, size_t n, int timeout_ms);
/* 0..100, live while playing; always cached for the next audio_play_start() (no NVS on the playback path) */
void audio_set_volume(int pct);
/* MIC1 and the ES8311 output tap (MIC3), same frame, aligned; either pointer may be NULL. */
bool audio_read_ref(int16_t *mic, int16_t *ref, size_t n, int timeout_ms);
/* Bring-up: quiet chirp -> measured playback-to-capture delay in samples (`audio delay`) */
esp_err_t audio_delay_probe(int *delay_samples);
/* Bring-up: play 1 kHz for 1 s at vol; print mean |x| of the 4 raw TDM slots + ES7210 regs */
#define AUDIO_TEST_DB (-30)   /* quiet level for the service-console audio tests */
esp_err_t audio_slot_levels(int level_db);
void audio_set_volume_db(int db);
void audio_set_test_level_db(int db);

/* Feature frontend (voice_features.h) and streaming models (voice_model.h): multi-instance
 * handles, used by voice.c (wake word) and assistant.c (stop word in a call) */

/* Wake word service (voice.c): runs while OS_SETTING_MIC and OS_SETTING_ASSISTANT are both on */
void voice_start(void);
void voice_set_enabled(bool on);
/* A call owns the capture: the task stops reading audio but keeps the model, frontend and I2S
 * capture initialised, so resume is instant. Non-blocking (queued). */
void voice_pause(bool paused);

/* ---- weather (weather.c): the lock screen line follows the events ---- */
void weather_start(void);
void lock_event(const os_event_t *e);

/* ---- firmware update (ota.c) ---- */
void ota_start(void);

/* ---- diagnostics (diag.c) ---- */
/* The frame loop completed an iteration: feed the 1 Hz UI watchdog (3 s stall while awake). */
void diag_frame_done(void);
/* Service console "crash": reset reason, stages, core dump presence; clear erases the image. */
void diag_report(bool clear);

/* ---- alarms (alarm.c, alarm_ui.c) ---- */
/* Load the store and start the 1 Hz scheduler (os_start) */
void alarm_start(void);
/* The ring screen, created over the sleep cover and the AOD clock (lock_create_top) */
void alarm_ui_create(os_node_t *parent);
/* OS_EVT_ALARM handling (the shell's events_update) */
void alarm_ui_event(const os_event_t *e);
/* The ring screen is up: it takes every touch */
bool alarm_ui_covers(void);
/* A tap on the ring screen (the shell's touch routing) */
void alarm_ui_tap(int x, int y);
/* Wake the panel for a ring at `brightness`, remembering whether it was asleep */
void lock_alarm_wake(int brightness);
/* After the ring: back to the AOD or off when the device was asleep before */
void lock_alarm_sleep_if_was(void);
void voice_set_cutoff(int c255);
void voice_set_log(bool on);
void voice_status(char *out, size_t n);
/* Run a 16 kHz mono WAV through the wake model, or the stop model when stop_word */
esp_err_t voice_replay(const char *wav_path, bool stop_word);
/* Assistant config (assistant_setup.c): fill missing defaults and apply the saved wake word
 * cutoff; call after settings_init() and before voice_start(). */
void assist_cfg_init(void);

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
/* The wallpaper darkened by 30%: the lock screen */
const uint16_t *wallpaper_dimmed(void);

/* ---- scene ---- */

/* Rows [y0, y1) to redraw (full width) */
typedef struct {
    int y0, y1;
} damage_t;

void damage_add(damage_t *dmg, int y0, int y1);

/* A band of the screen being drawn: rows [y0, y0 + rows), columns [xs, xe). Row r of the buffer
 * starts at pixel r * OS_SCREEN_W and holds screen columns [0, OS_SCREEN_W): pixel (x, y) is
 * buf[(y - y0) * OS_SCREEN_W + x] */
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
/* No other node is drawn over `widget` at (x, y): nothing outside its subtree that comes later in
 * paint order (shown, non-group) contains the point */
bool scene_reachable(const os_node_t *widget, int x, int y);
void scene_tap(os_node_t *node);
/* State from the last scene_prepare */
bool scene_shown(const os_node_t *node);
bool scene_contains(const os_node_t *node, int x, int y);
void scene_origin(const os_node_t *node, int *x, int *y);
/* Position relative to the parent, as set */
void scene_pos(const os_node_t *node, int *x, int *y);
/* Set the position without cancelling a running animation (the frame loop) */
void scene_set_pos_raw(os_node_t *node, int x, int y);
/* A node is being freed: widgets and animations bound to it let go */
void anim_forget(const os_node_t *node);
void pager_forget(const os_node_t *node);
void slider_forget(const os_node_t *node);
void wheel_forget(const os_node_t *node);
void scroll_forget(const os_node_t *node);
void chart_forget(const os_node_t *node);
void anim_step(float dt);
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
 * (settles in ~5 / omega s); snaps when settled. Integrated in substeps of at most 4 ms: the
 * method is only stable for omega * step < 1, and a long frame (up to the 50 ms dt cap) would
 * otherwise make a stiff spring overshoot more every frame and shake */
static inline void spring_step_omega(spring_t *s, float dt, float omega)
{
    const int n = 1 + (int)(dt * 250.0f);
    const float h = dt / (float)n;
    for (int i = 0; i < n; i++) {
        const float a = -omega * omega * (s->x - s->target) - 2.0f * omega * s->v;
        s->v += a * h;
        s->x += s->v * h;
    }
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

/* ---- wheel (os_node_wheel) ---- */

void wheel_set_owner(os_node_t *owner);
void wheel_release_owner(os_node_t *owner);
/* Touch at (x, y) takes hold of the wheel there; false when there is none */
bool wheel_grab(int x, int y);
void wheel_drag(int dy);
/* tap: the finger did not move, select the row under y. vy: finger velocity, px/s down positive */
void wheel_release(bool tap, int y, float vy);
void wheel_step(float dt);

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

/* ---- home indicator (the bar at the bottom, shell.c and lock.c) ---- */

#define HOME_BAR_W 180                  /* rest width */
#define HOME_BAR_H 6
#define HOME_BAR_R 3
#define HOME_BAR_GAP 14                 /* gap from the bottom screen edge to the bar */
#define HOME_BAR_Y (OS_SCREEN_H - HOME_BAR_GAP - HOME_BAR_H)
#define HOME_BAR_X(w) ((OS_SCREEN_W - (w)) / 2)    /* centred, for the current width */

/* ---- frame loop and shell ---- */

esp_err_t frame_start(void);
/* Render the current scene: full resolution into full (OS_SCREEN_W x OS_SCREEN_H) and/or half
 * resolution into half (WALLPAPER_W x WALLPAPER_H); either may be NULL */
void frame_snapshot(uint16_t *full, uint16_t *half);
/* From any task: render the current screen into out (W x H RGB565, panel byte order) on the UI
 * task between frames; false on timeout */
bool frame_capture(uint16_t *out, int timeout_ms);
/* Hold back the STATS lines (the console streams a screenshot) */
void frame_quiet(bool quiet);
/* Power saver (frame.c): wake the idling loop from any task; stats line for `power stats` */
void frame_wake(void);
void frame_power_stats(char *buf, size_t len);
/* lock.c: asleep and the sleep ramp has settled (the frame loop may idle) */
bool lock_sleep_settled(void);
/* wifi.c: deep modem sleep while asleep; the PS mode name for `power stats` */
void wifi_set_low_power(bool on);
/* wifi.c: sleep-policy timing override for the console; false when seconds < 1 */
bool wifi_set_sleep_timing(bool window, int seconds);
/* wifi.c: the sync-window state of the sleep policy (os_net_window); ms_left = -1 while the
 * station is not held to windows (screen awake, or wifi_sleep = 1) */
void wifi_window_state(bool *open, int *ms_left, int *ms_next);
const char *wifi_ps_name(void);
/* voice.c: 'off' / 'listening' / 'replay' for `power stats` */
const char *voice_state_name(void);
float frame_fps(void);
uint32_t frame_drawn(void);
/* Once per frame on the UI task: input, events, apps, animations */
void shell_frame(float dt);
/* Shell state for the STATS line: "key=value ..." */
void shell_stats(char *buf, size_t len);
/* The screen got locked (lock.c): close the shade and the switcher */
void shell_on_lock(void);
/* The text input layer: above the apps, below the lock screen and the status bar */
os_node_t *shell_text_layer(void);

/* ---- lock screen, sleep, power menu (lock.c) ---- */

void lock_create_screen(os_node_t *parent);    /* over the apps, under the shade */
void lock_create_top(os_node_t *parent);       /* over everything: power menu, sleep cover */
void lock_frame(float dt);
void lock_key(power_key_t key);
void lock_activity(void);                      /* any touch: restarts the auto-lock timer */
void lock_tap_wake(void);
void lock_wake_open(void);                    /* wake word: wake up and slide the lock screen away */
bool lock_sleeping(void);
bool lock_menu_open(void);
bool lock_covers(void);                        /* the lock screen is up (touches go to it) */
float lock_cover_amount(void);                 /* 1 lock screen in place .. 0 gone */
void lock_drag(int dy);
void lock_release(int dy, float vy);
void lock_menu_touch(int x, int y);
void lock_menu_drag(int dx);
void lock_menu_release(bool tap, int x, int y);
void lock_stats(char *buf, size_t len);

/* ---- text input sheet (keyboard.c) ---- */

/* A sheet is up (including while it slides away): the shell sends it every touch */
bool keyboard_open(void);
void keyboard_down(int x, int y);
void keyboard_move(int x, int y);
void keyboard_up(int x, int y);
/* Once per frame on the UI task: the scrim fade, the caret blink and backspace auto-repeat */
void keyboard_frame(float dt);
/* Close now without waiting for the animation (the screen is locking); cb(NULL) is called */
void keyboard_cancel_now(void);
