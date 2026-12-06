/*
 * Diagnostics across resets: a breadcrumb ring in RTC memory, the reset reason and the core
 * dump image in flash.
 *
 * Every diag_stage() call records a stage name and the uptime in milliseconds in an 8-entry
 * ring that lives in RTC_NOINIT memory, so it survives a panic or a software reset (not a
 * power cycle). On boot the previous ring is moved aside, the reset reason is read and one
 * INFO line prints both; the service console "crash" prints them again with the core dump
 * state. The image itself is decoded on the host, not here (the parent reads it over esptool).
 *
 * The same file owns the UI watchdog: a 1 Hz esp_timer checks that the frame loop completed a
 * frame in the last 3 s. The loop calls diag_frame_done() each iteration; no new task. While
 * the device sleeps (AOD or panel off) the loop idles by design, so the check is suspended.
 *
 * Nothing here runs at idle except the 1 Hz timer callback; the core dump is written to flash
 * only by the panic handler.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_core_dump.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "os_internal.h"

static const char *TAG = "os.diag";

/* os_internal.h carries these for the rest of the firmware; repeated here so this file does not
 * depend on the header being updated in the same change. */
void diag_start(void);
void diag_stage(const char *name);
void diag_frame_done(void);
void diag_report(bool clear);

#define STAGE_NAME      16      /* bytes per stage name, including the NUL */
#define STAGE_RING      8       /* stages kept for the current boot */
#define STAGE_TEXT      (STAGE_RING * 32)    /* ", name@4294967295ms" is 30 bytes: 15+1+10+2+2 */

#define DIAG_MAGIC      0x4B564452u     /* "KVDR" */

#define WDT_PERIOD_US   1000000         /* check once a second */
#define WDT_STALL_MS    3000            /* no frame for this long while awake: restart */

/* One breadcrumb: 16-byte name + uptime ms (RTC memory layout is fixed between bootstraps) */
typedef struct {
    uint32_t ms;
    char name[STAGE_NAME];
} diag_stage_t;

typedef struct {
    uint32_t magic;
    uint32_t reset_reason;      /* esp_reset_reason() of this boot */
    uint32_t seq;               /* stages written this boot; ring index = seq % STAGE_RING */
    uint32_t prev_seq;          /* stages kept from the boot before */
    diag_stage_t ring[STAGE_RING];
    diag_stage_t prev[STAGE_RING];
} diag_rtc_t;

static RTC_NOINIT_ATTR diag_rtc_t s_rtc;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_ready;                    /* s_rtc describes this boot */

static esp_timer_handle_t s_wdt;
static volatile bool s_wdt_armed;       /* the UI loop has completed a frame at least once */
static volatile uint32_t s_last_frame_ms;

static const char *reset_reason_name(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_EXT: return "external pin";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT: return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_SDIO: return "SDIO";
    case ESP_RST_USB: return "USB";
    case ESP_RST_JTAG: return "JTAG";
    case ESP_RST_EFUSE: return "eFuse";
    case ESP_RST_PWR_GLITCH: return "power glitch";
    case ESP_RST_CPU_LOCKUP: return "CPU lockup";
    default: return "unknown";
    }
}

static void stage_copy(char dst[STAGE_NAME], const char *src)
{
    size_t i = 0;
    for (; i < STAGE_NAME - 1 && src[i]; i++) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
}

/* "boot@0ms, board@812ms, ui@1023ms" (oldest first); "none" when the ring is empty */
static void format_stages(const diag_stage_t ring[STAGE_RING], uint32_t seq, char *out, size_t cap)
{
    out[0] = '\0';
    if (seq == 0) {
        snprintf(out, cap, "none");
        return;
    }
    const uint32_t first = seq > STAGE_RING ? seq - STAGE_RING : 0;
    size_t n = 0;
    for (uint32_t i = first; i < seq; i++) {
        const diag_stage_t *e = &ring[i % STAGE_RING];
        const int w = snprintf(out + n, cap - n, "%s%s@%ums", i > first ? ", " : "", e->name,
                               (unsigned)e->ms);
        if (w < 0 || (size_t)w >= cap - n) {
            break;
        }
        n += (size_t)w;
    }
}

/* First call in a boot: keep the previous ring for the post-mortem, start a new one */
static bool init_once(void)
{
    const esp_reset_reason_t reason = esp_reset_reason();
    bool first = false;
    portENTER_CRITICAL(&s_mux);
    if (!s_ready) {
        s_ready = true;
        first = true;
        if (s_rtc.magic == DIAG_MAGIC) {
            memcpy(s_rtc.prev, s_rtc.ring, sizeof(s_rtc.prev));
            s_rtc.prev_seq = s_rtc.seq;
        } else {
            s_rtc.magic = DIAG_MAGIC;
            memset(s_rtc.prev, 0, sizeof(s_rtc.prev));
            s_rtc.prev_seq = 0;
        }
        s_rtc.reset_reason = (uint32_t)reason;
        s_rtc.seq = 0;
        memset(s_rtc.ring, 0, sizeof(s_rtc.ring));
    }
    portEXIT_CRITICAL(&s_mux);
    return first;
}

/* The last stages of the boot that ended, as a single line */
static void log_boot(void)
{
    char stages[STAGE_TEXT];
    format_stages(s_rtc.prev, s_rtc.prev_seq, stages, sizeof(stages));
    ESP_LOGI(TAG, "last reset: %s; last stages: %s",
             reset_reason_name((esp_reset_reason_t)s_rtc.reset_reason), stages);
}

/* Copy one ring out of the way of the writers (the console and the watchdog read it) */
static void ring_snapshot(diag_stage_t out[STAGE_RING], uint32_t *seq, bool previous)
{
    portENTER_CRITICAL(&s_mux);
    *seq = previous ? s_rtc.prev_seq : s_rtc.seq;
    memcpy(out, previous ? s_rtc.prev : s_rtc.ring, sizeof(diag_stage_t) * STAGE_RING);
    portEXIT_CRITICAL(&s_mux);
}

static void wdt_check(void *arg)
{
    (void)arg;
    if (!s_wdt_armed || lock_sleeping()) {
        return;     /* asleep: the frame loop idles (AOD power saver) by design */
    }
    const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    const uint32_t last = __atomic_load_n(&s_last_frame_ms, __ATOMIC_RELAXED);
    if (now - last < WDT_STALL_MS) {
        return;
    }
    diag_stage_t ring[STAGE_RING];
    uint32_t seq = 0;
    ring_snapshot(ring, &seq, false);
    char stages[STAGE_TEXT];
    format_stages(ring, seq, stages, sizeof(stages));
    ESP_LOGE(TAG, "UI stalled: no frame for %u ms while awake; last stages: %s; restarting",
             (unsigned)(now - last), stages);
    diag_stage("watchdog");     /* the breadcrumb that explains the next boot */
    esp_restart();
}

static void start_once(void)
{
    if (!init_once()) {
        return;
    }
    log_boot();
    const esp_timer_create_args_t args = {
        .callback = wdt_check,
        .arg = NULL,
        .name = "diag_wdt",
        .dispatch_method = ESP_TIMER_TASK,
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&args, &s_wdt) != ESP_OK || esp_timer_start_periodic(s_wdt, WDT_PERIOD_US) != ESP_OK) {
        if (s_wdt) {
            esp_timer_delete(s_wdt);    /* create worked, start did not */
        }
        ESP_LOGW(TAG, "no UI watchdog timer");
        s_wdt = NULL;
    }
}

void diag_start(void)
{
    start_once();
}

void diag_stage(const char *name)
{
    start_once();       /* diag_stage("boot") may come before diag_start() */
    if (!name) {
        name = "";
    }
    const uint32_t ms = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_mux);
    diag_stage_t *e = &s_rtc.ring[s_rtc.seq % STAGE_RING];
    e->ms = ms;
    stage_copy(e->name, name);
    s_rtc.seq++;
    portEXIT_CRITICAL(&s_mux);
}

void diag_frame_done(void)
{
    __atomic_store_n(&s_last_frame_ms, (uint32_t)(esp_timer_get_time() / 1000), __ATOMIC_RELAXED);
    __atomic_store_n(&s_wdt_armed, true, __ATOMIC_RELAXED);
}

void diag_report(bool clear)
{
    start_once();
    const esp_reset_reason_t reason = (esp_reset_reason_t)s_rtc.reset_reason;
    diag_stage_t ring[STAGE_RING];
    uint32_t seq = 0;
    char stages[STAGE_TEXT];

    printf("reset: %s (%d)\n", reset_reason_name(reason), (int)reason);
    ring_snapshot(ring, &seq, true);
    format_stages(ring, seq, stages, sizeof(stages));
    printf("stages last boot: %s\n", stages);
    ring_snapshot(ring, &seq, false);
    format_stages(ring, seq, stages, sizeof(stages));
    printf("stages this boot: %s\n", stages);

    size_t addr = 0, size = 0;
    esp_err_t err = esp_core_dump_image_get(&addr, &size);
    if (err == ESP_OK) {
        printf("coredump: %u bytes at 0x%08x\n", (unsigned)size, (unsigned)addr);
    } else if (err == ESP_ERR_NOT_FOUND || err == ESP_ERR_INVALID_SIZE) {
        /* IDF also reports a blank (0xFFFFFFFF) partition as INVALID_SIZE: no image there */
        printf("coredump: none\n");
    } else {
        printf("coredump: error %s\n", esp_err_to_name(err));
    }

    if (clear) {
        err = esp_core_dump_image_erase();
        if (err == ESP_OK) {
            printf("coredump: erased\n");
        } else {
            printf("coredump: erase failed: %s\n", esp_err_to_name(err));
        }
    }
}
