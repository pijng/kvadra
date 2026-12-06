/*
 * Frame loop: one frame per panel scan pass. Shell logic (input, apps, animations), then
 * scene_prepare, then only the damage is rendered in bands on two cores and sent by the co5300
 * driver. Without a scan position the bands of a frame go out at the scan speed, top to bottom
 * in the board's orientation (see the pacing comment below).
 */
#include <pthread.h>

#include "esp_pthread.h"
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "co5300.h"
#include "cst9220.h"
#include "esp_check.h"
#include "esp_private/esp_clk.h"    /* esp_clk_cpu_freq: the live DFS frequency */
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#if CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "os_internal.h"

static const char *TAG = "os.frame";

#define W OS_SCREEN_W
#define H OS_SCREEN_H

#define UI_CORE             1
#define HELPER_CORE         0
#define UI_PRIO             5
#define UI_STACK            8192
/* The UI task also runs WASM apps (interpreter frames on top of the app callbacks) */
#define UI_MAIN_STACK       16384

/* Frame pacing by the panel scan (see wait_scan_window) */
#define SCAN_START          300
#define SCAN_START_END      400

static float s_fps;
static uint32_t s_frames_drawn;

/* ---- frame pacing by the panel scan (CO5300 Get Scan Line, 0x45) ----
 *
 * The panel shows GRAM rows as its scan passes them. A frame written while the scan runs would
 * show the old frame above the scan line and the new one below it (a tear) — unless the write
 * never crosses the scan. Our write (~33 rows/ms at 80 MHz) is a bit faster than the scan
 * (~30 rows/ms at 60 Hz). Starting the write at row 0 while the scan is at row b:
 *   - the write would catch up with the scan in this pass at row ~11 * b: needs b >~ 45;
 *   - the next pass must not catch up with the write: the scan has (lines - b) rows to go
 *     before it comes back to row 0, which tolerates a write up to ~22 ms long for b = 300.
 * So each frame starts when the scan is in [SCAN_START, SCAN_START_END), once per pass.
 */
static uint16_t s_scan_lines = H;   /* scan lines per pass incl. blanking, learnt from reads */

/* Scan position reads that never change (a panel that answers reads with a constant) mean there
 * is no scan position to pace by: frames then go by the clock, ~60 Hz */
#define STUCK_READS         40
static bool s_timer_pacing;

/* Band pacing without a scan position (frame_set_pacing): the scan time of one line, assumed
 * 60 Hz and ~510 lines per pass (480 + blanking; the datasheet leaves the porches open; 510
 * looked best on the board, 498 and 530 tore more). The board is mounted on its right side, so
 * with MADCTL 0x00 the scan runs top to bottom of the picture: writing the bands in that order
 * (PACE_RATE_DOWN) keeps the write front on the scan line and is the default. */
static int s_pace_mode = PACE_RATE_DOWN;
static int s_row_ns = 1000000000 / (60 * 510);

void frame_set_pacing(int mode, int row_ns)
{
    if (mode >= PACE_BURST && mode <= PACE_RATE_UP) {
        s_pace_mode = mode;
    }
    if (row_ns >= 20000 && row_ns <= 50000) {
        s_row_ns = row_ns;
    }
}

void frame_get_pacing(int *mode, int *row_ns)
{
    *mode = s_pace_mode;
    *row_ns = s_row_ns;
}

/* Until the given time: sleeps whole ticks, spins the last stretch (sub-millisecond accuracy) */
static void pace_until(int64_t t)
{
    int64_t left = t - esp_timer_get_time();
    if (left > 2000) {
        vTaskDelay(pdMS_TO_TICKS((left - 1000) / 1000));
    }
    while (esp_timer_get_time() < t) {
    }
}

static uint16_t wait_timer(void)
{
    static int64_t next;
    const int64_t now = esp_timer_get_time();
    if (next == 0 || now - next > 100000) {
        next = now;
    }
    next += 16667;
    const int64_t wait_us = next - now;
    if (wait_us > 1000) {
        vTaskDelay(pdMS_TO_TICKS((wait_us + 999) / 1000));
    }
    return 0;
}

static uint16_t wait_scan_window(void)
{
    static bool armed = true;       /* the scan has left the window since the last frame */
    static uint16_t last = 0xFFFF;
    static int same;
    uint16_t line = 0;

    if (s_timer_pacing) {
        return wait_timer();
    }
    for (;;) {
        if (co5300_read_scanline(&line) != ESP_OK) {
            /* No scan position (the panel does not answer reads): pace by the clock */
            s_timer_pacing = true;
            return wait_timer();
        }
        same = line == last ? same + 1 : 0;
        last = line;
        if (same >= STUCK_READS) {
            s_timer_pacing = true;
            ESP_LOGW(TAG, "panel scan line reads stay at %u: frames paced by the clock (tearing possible)",
                     line);
            return wait_timer();
        }
        if (line + 1 > s_scan_lines) {
            s_scan_lines = line + 1;
        }
        const bool in_window = line >= SCAN_START && line < SCAN_START_END;
        if (in_window && armed) {
            armed = false;
            return line;
        }
        if (!in_window) {
            armed = true;
        }
        const int64_t line_us = 1000000 / 60 / s_scan_lines;
        const int lines_to_go = in_window ? SCAN_START_END - line : (SCAN_START - line + s_scan_lines) % s_scan_lines;
        const int64_t wait_us = lines_to_go * line_us;
        /* Sleep most of the way (1 ms ticks), then poll: the window is ~3 ms wide */
        vTaskDelay(wait_us > 2000 ? pdMS_TO_TICKS((wait_us - 1000) / 1000) : 1);
    }
}

/* The scan is still in the start window (true when the scan position cannot be used) */
static bool scan_in_window(void)
{
    uint16_t line;
    return s_timer_pacing || co5300_read_scanline(&line) != ESP_OK ||
           (line >= SCAN_START && line < SCAN_START_END);
}

/* ---- two-core rendering: core 1 draws the left half of each band, core 0 the right ---- */

static TaskHandle_t s_helper;
static SemaphoreHandle_t s_helper_done;
static band_t s_helper_band;

static void helper_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        scene_render(&s_helper_band);
        xSemaphoreGive(s_helper_done);
    }
}

static void render_band(uint16_t *buf, int y0, int rows)
{
    s_helper_band = (band_t){ buf, y0, rows, W / 2, W };
    xTaskNotifyGive(s_helper);
    const band_t left = { buf, y0, rows, 0, W / 2 };
    scene_render(&left);
    xSemaphoreTake(s_helper_done, portMAX_DELAY);
}

/* ---- snapshots (app transitions and switcher cards) ---- */


/* Average of four panel-order RGB565 pixels */
static inline uint16_t avg4(uint16_t a, uint16_t b, uint16_t c, uint16_t d)
{
#define SPREAD(p) ({ uint32_t v_ = (uint16_t)((p) >> 8 | (p) << 8); (v_ | v_ << 16) & 0x07E0F81F; })
    const uint32_t m = ((SPREAD(a) + SPREAD(b) + SPREAD(c) + SPREAD(d)) >> 2) & 0x07E0F81F;
#undef SPREAD
    const uint16_t px = (uint16_t)(m | m >> 16);
    return (uint16_t)(px >> 8 | px << 8);
}

void frame_snapshot(uint16_t *full, uint16_t *half)
{
    /* Scratch: a band buffer. Snapshots run on the UI task between frames, when every transfer
     * has drained (the frame loop ends with co5300_wait_idle), so one is free right away. */
    const int band = co5300_band_rows();
    uint16_t *const scratch = co5300_band_acquire();
    for (int y0 = 0; y0 < H; y0 += band) {
        render_band(scratch, y0, band);
        if (full) {
            memcpy(full + (size_t)y0 * W, scratch, (size_t)W * band * 2);
        }
        if (!half) {
            continue;
        }
        for (int r = 0; r < band; r += 2) {
            const uint16_t *r0 = scratch + (size_t)r * W, *r1 = r0 + W;
            uint16_t *out = half + (size_t)((y0 + r) / 2) * (W / 2);
            for (int x = 0; x < W; x += 2) {
                out[x / 2] = avg4(r0[x], r0[x + 1], r1[x], r1[x + 1]);
            }
        }
    }
    co5300_band_release(scratch);
}

float frame_fps(void)
{
    return s_fps;
}

uint32_t frame_drawn(void)
{
    return s_frames_drawn;
}

/* ---- frame loop ---- */

static volatile bool s_quiet;
static uint32_t s_underruns_total;  /* bands cut short on the bus since boot (STATS cut=) */

void frame_quiet(bool quiet)
{
    s_quiet = quiet;
}

/* Screenshot for the service console: another task asks, the UI task renders between frames */
static uint16_t *volatile s_capture;
static SemaphoreHandle_t s_capture_done;

/* ---- power saver while asleep (OS_SETTING_AOD_SAVER) ----
 *
 * Asleep (AOD or a dark panel) with the saver on, nothing on the screen moves: the loop waits
 * on a task notification instead of spinning at 60 Hz, the CPU is capped at AOD_MAX_MHZ and the
 * Wi-Fi modem sleeps between DTIMs. The AOD clock shows HH:MM only, so the tick goes out once a
 * minute and the wait is aligned to the next minute boundary. Every wake source calls
 * frame_wake() at once: a touch report (cst9220), any os_publish (bus: alarm, assistant,
 * settings, a BLE scan, time), the PWR key (power.c), a screenshot request and the lock screen's
 * own ramps. Awake or animating nothing changes: 60 Hz, 240 MHz, WIFI_PS_MIN_MODEM.
 */

/* The wake word model needs ~3x its 6 ms at 240 MHz, i.e. ~18 ms of each 30 ms inference window
 * (plus the 10 ms audio blocks around it): 80 MHz fits. Measure `voice_status` inference rate
 * (33/s) and the audio read warnings on the board; if it drops, this becomes 160. */
#define AOD_MAX_MHZ     80

static TaskHandle_t s_ui_task;              /* the frame loop, woken by frame_wake */
static volatile bool s_saver;               /* the saver is in effect (asleep) */
static int s_pm_max_mhz;                    /* the esp_pm maximum now in force; 0: not configured */
#if CONFIG_PM_ENABLE
static esp_pm_lock_handle_t s_cpu_lock;     /* ESP_PM_CPU_FREQ_MAX: held unless the loop idles asleep */
#endif
static bool s_cpu_full;                     /* the lock is held and the maximum is the default */
static float s_wakeups_per_s;               /* idle waits per second in the last STATS window */
static int64_t s_saver_log_us;              /* next 5-minute "asleep" INFO line */

void frame_wake(void)
{
    const TaskHandle_t ui = s_ui_task;
    if (ui && xTaskGetCurrentTaskHandle() != ui) {
        xTaskNotifyGive(ui);
    }
}

/* The CPU frequency range: min 80 MHz, max 240 awake / AOD_MAX_MHZ asleep, no light sleep
 * (I2S/DMA/panel timing untouched) */
static void pm_set_max(int mhz)
{
    if (mhz == s_pm_max_mhz) {
        return;
    }
    s_pm_max_mhz = mhz;
#if CONFIG_PM_ENABLE
    const esp_pm_config_t cfg = { .max_freq_mhz = mhz, .min_freq_mhz = 80, .light_sleep_enable = false };
    const esp_err_t err = esp_pm_configure(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm max %d MHz: %s", mhz, esp_err_to_name(err));
    }
#else
    ESP_LOGW(TAG, "CONFIG_PM_ENABLE is off: the CPU stays at %d MHz", mhz);
#endif
}

/* Full speed unless the loop is about to idle asleep: an ESP_PM_CPU_FREQ_MAX lock guarantees
 * 240 MHz for every frame (DFS would otherwise drop the CPU while the loop waited for the panel
 * scan, and the first frame after the gap rendered slow), while the AOD ceiling of AOD_MAX_MHZ
 * applies only once the lock is dropped. Called on the UI task only: release before the idle
 * wait, acquire right after it, so no frame is ever rendered at the reduced clock. */
static void cpu_full(bool full)
{
    if (full == s_cpu_full) {
        return;
    }
    s_cpu_full = full;
    if (full) {
        pm_set_max(CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
#if CONFIG_PM_ENABLE
        if (s_cpu_lock) {
            const esp_err_t err = esp_pm_lock_acquire(s_cpu_lock);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "CPU frequency lock: %s", esp_err_to_name(err));
            }
        }
#endif
    } else {
        pm_set_max(AOD_MAX_MHZ);    /* the ceiling first, then the lock: the CPU may drop */
#if CONFIG_PM_ENABLE
        if (s_cpu_lock) {
            esp_pm_lock_release(s_cpu_lock);
        }
#endif
    }
}

/* The saver state follows the sleep state; the tick, the console and the 5-minute line read it */
static void saver_apply(bool on)
{
    if (on == s_saver) {
        return;
    }
    s_saver = on;
    if (on) {
        wifi_set_low_power(true);
        s_saver_log_us = esp_timer_get_time() + 300000000;
        ESP_LOGI(TAG, "power saver: up to %d MHz, Wi-Fi max modem sleep, the UI loop idles", AOD_MAX_MHZ);
    } else {
        wifi_set_low_power(false);
        ESP_LOGI(TAG, "power saver off: up to %d MHz, Wi-Fi min modem sleep", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    }
}

/* Local minute (tm_yday * 1440 + hh * 60 + mm): the AOD clock text changes once a minute */
static int clock_minute(void)
{
    const time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    return tm.tm_yday * 1440 + tm.tm_hour * 60 + tm.tm_min;
}

/* Milliseconds to just after the next local minute boundary (20..60020) */
static int ms_to_next_minute(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    const int ms = 60020 - (int)(tv.tv_sec % 60) * 1000 - (int)(tv.tv_usec / 1000);
    return ms < 20 ? 20 : ms;
}

/* "power stats" (service console) and the 5-minute log while asleep */
void frame_power_stats(char *buf, size_t len)
{
    snprintf(buf, len,
             "wakeups/s=%.2f cpu_mhz=%d max_mhz=%d wifi_ps=%s saver=%d asleep=%d capture=%d voice=%s"
             " mic=%d assistant=%d wifi_sleep=%d free_internal=%u free_psram=%u",
             (double)s_wakeups_per_s, esp_clk_cpu_freq() / 1000000, s_pm_max_mhz, wifi_ps_name(),
             os_setting_get(OS_SETTING_AOD_SAVER, 1) ? 1 : 0, lock_sleeping() ? 1 : 0,
             audio_running() ? 1 : 0, voice_state_name(), os_setting_get(OS_SETTING_MIC, 1) ? 1 : 0,
             os_setting_get(OS_SETTING_ASSISTANT, 1) ? 1 : 0,
             os_setting_get(OS_SETTING_WIFI_SLEEP, 0) ? 1 : 0,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

bool frame_capture(uint16_t *out, int timeout_ms)
{
    if (!s_capture_done) {
        return false;
    }
    xSemaphoreTake(s_capture_done, 0);
    s_capture = out;
    frame_wake();       /* the loop may be idling asleep */
    if (xSemaphoreTake(s_capture_done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        s_capture = NULL;
        return false;
    }
    return true;
}


static void ui_task(void *arg)
{
    (void)arg;
    s_ui_task = xTaskGetCurrentTaskHandle();
    diag_stage("ui");
    diag_frame_done();      /* prime the watchdog: the first iteration has 3 s to finish */
    const int band = co5300_band_rows();
    int64_t win_start = esp_timer_get_time(), prev_t0 = win_start, next_tick = win_start + 1000000;
    uint32_t win_ticks = 0, win_drawn = 0, win_missed = 0, win_late = 0;
    int64_t win_rows = 0, win_busy_us = 0, win_max_us = 0, win_acquire_us = 0, win_render_us = 0,
            win_submit_us = 0, win_drain_us = 0;
    uint32_t win_wakes = 0;     /* idle waits in this second (the power saver) */
    uint16_t scanline = 0;
    int tick_minute = clock_minute();

    for (;;) {
        scanline = wait_scan_window();
        const int64_t t0 = esp_timer_get_time();
        /* Animation step: time between frame starts, capped so a stall does not jump the springs */
        const float dt = (t0 - prev_t0) > 50000 ? 0.05f : (float)(t0 - prev_t0) / 1e6f;
        if (t0 - prev_t0 > 25000) {
            win_missed += (uint32_t)((t0 - prev_t0 + 8333) / 16667) - 1;
        }
        prev_t0 = t0;

        if (!s_saver) {
            if (next_tick < t0 - 100000) {
                next_tick = t0;     /* after a long idle the 1 Hz tick phase restarts */
            }
            if (t0 >= next_tick) {
                next_tick += 1000000;
                const os_event_t tick = { .id = OS_EVT_TIME_TICK, .value = (int32_t)(t0 / 1000000) };
                os_publish(&tick);
            }
        } else if (clock_minute() != tick_minute) {
            /* Asleep the AOD clock shows HH:MM: one tick per minute is all that clock needs */
            tick_minute = clock_minute();
            const os_event_t tick = { .id = OS_EVT_TIME_TICK, .value = (int32_t)(t0 / 1000000) };
            os_publish(&tick);
        }
        shell_frame(dt);
        diag_frame_done();
        if (s_capture) {
            frame_snapshot(s_capture, NULL);
            s_capture = NULL;
            xSemaphoreGive(s_capture_done);
        }

        damage_t dmg = { 0, 0 };
        scene_prepare(&dmg);
        /* A band was cut short on the bus: the panel shows a damaged strip, repaint everything */
        if (co5300_take_underruns(&s_underruns_total)) {
            damage_add(&dmg, 0, H);
        }
        /* Windows start on an even row and span an even number of rows */
        dmg.y0 &= ~1;
        dmg.y1 = (dmg.y1 + 1) & ~1;
        /* Slow callbacks may have let the scan leave the window: then this frame goes out on the
         * next pass (a skipped pass, not a tear) */
        while (dmg.y1 > dmg.y0 && !scan_in_window()) {
            win_late++;
            scanline = wait_scan_window();
        }

        int rows_sent = 0;
        int64_t t1 = t0;
        /* Without a scan position, write at the scan's own speed: the write front and the
         * scan line then move together and do not cross whatever the (unknown) phase is */
        const bool rate = s_timer_pacing && s_pace_mode != PACE_BURST;
        const bool up = rate && s_pace_mode == PACE_RATE_UP;
        const int64_t ts = esp_timer_get_time();
        for (int i = 0, n = (dmg.y1 - dmg.y0 + band - 1) / band; i < n; i++) {
            const int y = up ? dmg.y0 + (n - 1 - i) * band : dmg.y0 + i * band;
            const int h = y + band > dmg.y1 ? dmg.y1 - y : band;
            const int64_t a = esp_timer_get_time();
            uint16_t *buf = co5300_band_acquire();
            const int64_t b = esp_timer_get_time();
            render_band(buf, y, h);
            const int64_t c = esp_timer_get_time();
            if (rate) {
                pace_until(ts + (int64_t)i * band * s_row_ns / 1000);
            }
            co5300_band_submit(buf, 0, y, W, h);
            win_acquire_us += b - a;
            win_render_us += c - b;
            win_submit_us += esp_timer_get_time() - c;
        }
        const int64_t drain0 = esp_timer_get_time();
        co5300_wait_idle();
        t1 = esp_timer_get_time();
        win_drain_us += t1 - drain0;
        rows_sent = dmg.y1 - dmg.y0;
        /* The gap before the next pass: flash writes stall both cores, so they go here */
        settings_flush();
        diag_frame_done();      /* this iteration completed: feed the UI watchdog */

        win_ticks++;
        if (rows_sent > 0) {
            s_frames_drawn++;
            win_drawn++;
            win_rows += rows_sent;
            win_busy_us += t1 - t0;
            win_max_us = t1 - t0 > win_max_us ? t1 - t0 : win_max_us;
        }
        if (t1 - win_start >= 1000000) {
            s_fps = (float)win_ticks * 1e6f / (float)(t1 - win_start);
            const double n = win_drawn ? win_drawn : 1;
            cst9220_sample_t cur = { 0 };
            cst9220_get_latest(&cur);
            char shell[320];
            shell_stats(shell, sizeof(shell));
            /* One line per second, parsed by tools/emu_smoke.py; not while the console streams */
            if (!s_quiet) {
                printf("STATS fps=%.2f frame_ms=%.2f scanline=%u touches=%lu down=%d x=%d y=%d"
                       " acquire_ms=%.2f render_ms=%.2f submit_ms=%.2f drain_ms=%.2f max_frame_ms=%.2f"
                       " drawn=%lu rows=%.0f missed=%lu late=%lu cut=%lu wake=%.1f %s\n",
                       (double)s_fps, win_busy_us / 1000.0 / n, scanline, (unsigned long)cst9220_report_count(),
                       cur.down ? 1 : 0, cur.x, cur.y, win_acquire_us / 1000.0 / n, win_render_us / 1000.0 / n,
                       win_submit_us / 1000.0 / n, win_drain_us / 1000.0 / n, win_max_us / 1000.0,
                       (unsigned long)win_drawn, win_rows / n, (unsigned long)win_missed,
                       (unsigned long)win_late, (unsigned long)s_underruns_total, (double)s_wakeups_per_s, shell);
            }
            fflush(stdout);
            s_wakeups_per_s = (float)win_wakes * 1e6f / (float)(t1 - win_start);
            win_start = t1;
            win_ticks = win_drawn = win_missed = win_late = win_wakes = 0;
            win_rows = win_busy_us = win_max_us = 0;
            win_acquire_us = win_render_us = win_submit_us = win_drain_us = 0;
        }

        /* Power saver: asleep, the sleep ramp settled, nothing drawn and no finger down — wait
         * for a wake instead of spinning. The AOD clock needs only the minute boundary (60 s);
         * a notification carries every other wake at once: touch, any os_publish, PWR, a
         * screenshot request. */
        const bool saver = lock_sleeping() && os_setting_get(OS_SETTING_AOD_SAVER, 1) && lock_sleep_settled();
        saver_apply(saver);
        if (s_saver && rows_sent == 0) {
            cst9220_sample_t cur = { 0 };
            const bool down = cst9220_get_latest(&cur) && cur.down;
            if (!down && !s_capture) {
                cpu_full(false);    /* about to idle: no frame is in flight, the CPU may drop */
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ms_to_next_minute()));
                const int64_t w = esp_timer_get_time();
                win_wakes++;
                prev_t0 = w;        /* the idle time is not a late frame and must not jump dt */
                if (w >= s_saver_log_us) {
                    s_saver_log_us = w + 300000000;
                    char line[256];
                    frame_power_stats(line, sizeof(line));   /* still at the sleeping clock */
                    ESP_LOGI(TAG, "asleep: %s", line);
                }
                cpu_full(true);     /* before the next frame: it renders at 240 MHz */
            }
        }
    }
}

static void *ui_thread(void *arg)
{
    ui_task(arg);
    return NULL;
}

esp_err_t frame_start(void)
{
#if CONFIG_PM_ENABLE
    const esp_err_t perr = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "frame", &s_cpu_lock);
    if (perr != ESP_OK) {
        ESP_LOGW(TAG, "no CPU frequency lock: %s (frames may render at a reduced clock)",
                 esp_err_to_name(perr));
    }
#endif
    cpu_full(true);                                 /* DFS: 240 MHz for the first frame */
    cst9220_set_report_hook(frame_wake);            /* a touch wakes the idling loop */
    s_capture_done = xSemaphoreCreateBinary();
    s_helper_done = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_helper_done, ESP_ERR_NO_MEM, TAG, "frame buffers");
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(helper_task, "ui2", UI_STACK, NULL, UI_PRIO, &s_helper,
                                                HELPER_CORE) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "ui helper task");
    /* The UI task is a pthread: the WASM runtime (WAMR) asks for pthread_self() on it */
    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.stack_size = UI_MAIN_STACK;
    cfg.prio = UI_PRIO;
    cfg.pin_to_core = UI_CORE;
    cfg.thread_name = "ui";
    ESP_RETURN_ON_ERROR(esp_pthread_set_cfg(&cfg), TAG, "ui thread config");
    pthread_t ui;
    ESP_RETURN_ON_FALSE(pthread_create(&ui, NULL, ui_thread, NULL) == 0, ESP_ERR_NO_MEM, TAG, "ui thread");
    pthread_detach(ui);
    const esp_pthread_cfg_t def = esp_pthread_get_default_config();
    esp_pthread_set_cfg(&def);
    return ESP_OK;
}
