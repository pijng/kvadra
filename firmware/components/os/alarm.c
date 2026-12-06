/*
 * Alarms: the persistent store, the 1 Hz scheduler, the ring state machine and the ring sound.
 *
 * Storage: one NVS blob in the namespace "alarm" (see alarm_blob_t): a header and OS_ALARM_MAX
 * entries kept compacted and sorted by id. The store is written on every os_alarm_set/delete and
 * when a one-shot alarm switches itself off at the end of a ring; it is read once at start.
 *
 * Scheduler: an esp_timer ticks every second and notifies the "alarm" task (internal stack: it
 * writes NVS), so the check cannot be starved by the UI task. An alarm fires when the local
 * hh:mm matches, its weekday bit is set (days == 0: the next occurrence, once) and it has not
 * fired this minute. A snooze is RAM only: 9 minutes later the same alarm rings again.
 *
 * Ringing: os_alarm_ringing() holds the id, the UI shows the ring screen on OS_EVT_ALARM, and the
 * "alarm.snd" task (PSRAM stack, core 0, priority 3) loops the embedded PCM with a 1 s fade-in at
 * the alarm's own volume. The user's volume is restored when the ring ends; the ring ends on
 * os_alarm_stop() or after 15 minutes. A one-shot alarm disables itself when the ring ends.
 */
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "os_internal.h"

static const char *TAG = "os.alarm";

#define STORE_NS            "alarm"
#define STORE_KEY           "list"
#define STORE_MAGIC         0x414C524D      /* "ALRM" */
#define STORE_VERSION       1

#define SNOOZE_SECONDS      (9 * 60)
#define RING_LIMIT_US       (15LL * 60 * 1000000)
#define TICK_US             1000000
#define TIME_VALID_MIN    1500000000LL    /* 2017: earlier means the clock is not set */

#define SCHED_PRIO          4
#define SCHED_STACK         4096            /* NVS writes: internal RAM */
#define SND_PRIO            3
#define SND_STACK           4096            /* audio_play_* only: PSRAM */

#define FADE_SAMPLES        16000           /* 1 s fade-in at 16 kHz */
#define PLAY_BLOCK          160             /* one audio_play_write(): 10 ms */

/* The three alarms from components/os/CMakeLists.txt EMBED_FILES. Played in place from flash. */
extern const uint8_t _binary_alarm0_pcm_start[] asm("_binary_alarm0_pcm_start");
extern const uint8_t _binary_alarm0_pcm_end[] asm("_binary_alarm0_pcm_end");
extern const uint8_t _binary_alarm1_pcm_start[] asm("_binary_alarm1_pcm_start");
extern const uint8_t _binary_alarm1_pcm_end[] asm("_binary_alarm1_pcm_end");
extern const uint8_t _binary_alarm2_pcm_start[] asm("_binary_alarm2_pcm_start");
extern const uint8_t _binary_alarm2_pcm_end[] asm("_binary_alarm2_pcm_end");

/* The NVS blob: magic, version, count, then the compacted (sorted by id) entries. */
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint8_t count;
    uint8_t reserved;
    os_alarm_t alarms[OS_ALARM_MAX];
} alarm_blob_t;

_Static_assert(sizeof(os_alarm_t) == 32, "os_alarm_t is stored as a raw NVS blob");
_Static_assert(sizeof(alarm_blob_t) == 264, "alarm blob layout is fixed");

static struct {
    os_alarm_t alarms[OS_ALARM_MAX];
    size_t count;
    nvs_handle_t nvs;
    bool nvs_ok;
    /* ring state (RAM) */
    int ring_id;                    /* -1: silent */
    os_alarm_t ring;                /* the ringing alarm, even if it is deleted meanwhile */
    int64_t ring_t0_us;
    int64_t snooze_at;              /* unix seconds, 0: none */
    int snooze_id;
    int64_t last_fire[OS_ALARM_MAX];    /* absolute minute of the last fire, 0: never */
    /* sound */
    TaskHandle_t sched_task, snd_task;
    esp_timer_handle_t tick;
    atomic_bool snd_run;            /* a ring sound should be playing */
    atomic_int snd_gen;             /* bumped on every fire: a late volume restore must not win */
    atomic_int snd_percent;
    const uint8_t *snd_pcm;
    size_t snd_len;
    int prev_volume;
} A = { .ring_id = -1, .snooze_id = -1, .snd_pcm = NULL };

/* ---- state lock ---- */

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static StaticSemaphore_t s_mutex_buf;
static SemaphoreHandle_t s_mutex;

static void locks_init(void)
{
    portENTER_CRITICAL(&s_mux);
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutexStatic(&s_mutex_buf);
    }
    portEXIT_CRITICAL(&s_mux);
}

static void lock(void)
{
    locks_init();
    xSemaphoreTake(s_mutex, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_mutex);
}

/* ---- store ---- */

static int find_locked(uint8_t id)
{
    for (size_t i = 0; i < A.count; i++) {
        if (A.alarms[i].id == id) {
            return (int)i;
        }
    }
    return -1;
}

/* Keep the entries in a well-defined state whatever came from NVS or an app. */
static void fixup(os_alarm_t *a)
{
    if (!memchr(a->label, 0, sizeof(a->label))) {
        a->label[sizeof(a->label) - 1] = 0;
    }
    a->days &= 0x7F;
    if (a->sound > 2) {
        a->sound = 2;
    }
    if (a->volume > 100) {
        a->volume = 100;
    }
}

static void insert_locked(const os_alarm_t *a)
{
    size_t at = A.count;
    for (size_t i = 0; i < A.count; i++) {
        if (A.alarms[i].id > a->id) {
            at = i;
            break;
        }
    }
    for (size_t i = A.count; i > at; i--) {
        A.alarms[i] = A.alarms[i - 1];
    }
    A.alarms[at] = *a;
    A.count++;
}

static void save_locked(void)
{
    if (!A.nvs_ok) {
        return;
    }
    alarm_blob_t blob = {
        .magic = STORE_MAGIC,
        .version = STORE_VERSION,
        .count = (uint8_t)A.count,
    };
    memcpy(blob.alarms, A.alarms, sizeof(blob.alarms));
    esp_err_t err = nvs_set_blob(A.nvs, STORE_KEY, &blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(A.nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "store: %s", esp_err_to_name(err));
    }
}

static void load_locked(void)
{
    alarm_blob_t blob;
    size_t len = sizeof(blob);
    const esp_err_t err = nvs_get_blob(A.nvs, STORE_KEY, &blob, &len);
    if (err != ESP_OK) {
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "store unreadable: %s", esp_err_to_name(err));
        }
        return;
    }
    if (len != sizeof(blob) || blob.magic != STORE_MAGIC) {
        ESP_LOGW(TAG, "store has an unknown layout (%u bytes)", (unsigned)len);
        return;
    }
    A.count = 0;
    const uint8_t count = blob.count > OS_ALARM_MAX ? OS_ALARM_MAX : blob.count;
    for (uint8_t i = 0; i < count; i++) {
        os_alarm_t a = blob.alarms[i];
        if (a.id >= OS_ALARM_MAX || a.hour > 23 || a.minute > 59 || find_locked(a.id) >= 0) {
            continue;
        }
        fixup(&a);
        insert_locked(&a);
    }
    ESP_LOGI(TAG, "%u alarm(s) loaded", (unsigned)A.count);
}

/* ---- public store API ---- */

size_t os_alarm_list(os_alarm_t *out, size_t max)
{
    lock();
    size_t n = A.count < max ? A.count : max;
    if (out && n) {
        memcpy(out, A.alarms, n * sizeof(*out));
    } else {
        n = 0;
    }
    unlock();
    return n;
}

esp_err_t os_alarm_set(const os_alarm_t *a)
{
    if (!a || a->id >= OS_ALARM_MAX || a->hour > 23 || a->minute > 59) {
        return ESP_ERR_INVALID_ARG;
    }
    os_alarm_t v = *a;
    fixup(&v);
    lock();
    const int idx = find_locked(v.id);
    if (idx >= 0) {
        A.alarms[idx] = v;
    } else if (A.count < OS_ALARM_MAX) {
        insert_locked(&v);
    } else {
        unlock();
        return ESP_ERR_NO_MEM;
    }
    /* A freshly set or re-armed alarm may fire in the minute it was created in; the guard is
     * re-armed only by an actual fire (ring -> stop -> same minute stays silent). */
    A.last_fire[v.id] = 0;
    if (A.snooze_id == v.id && !v.enabled) {
        A.snooze_at = 0;
        A.snooze_id = -1;
    }
    save_locked();
    unlock();
    return ESP_OK;
}

void os_alarm_delete(uint8_t id)
{
    if (id >= OS_ALARM_MAX) {
        return;
    }
    lock();
    const int idx = find_locked(id);
    if (idx >= 0) {
        for (size_t i = (size_t)idx; i + 1 < A.count; i++) {
            A.alarms[i] = A.alarms[i + 1];
        }
        A.count--;
        memset(&A.alarms[A.count], 0, sizeof(A.alarms[0]));
        A.last_fire[id] = 0;
        if (A.snooze_id == id) {
            A.snooze_at = 0;
            A.snooze_id = -1;
        }
        save_locked();
    }
    unlock();
}

int os_alarm_ringing(void)
{
    lock();
    const int id = A.ring_id;
    unlock();
    return id;
}

/* ---- next fire time ---- */

/* The next local unix second `a` rings at (repeat: its weekday; once: the next occurrence),
 * strictly after now; 0 when there is none. */
static int64_t next_fire(const os_alarm_t *a, time_t now)
{
    struct tm base;
    localtime_r(&now, &base);
    base.tm_hour = 0;
    base.tm_min = 0;
    base.tm_sec = 0;
    base.tm_isdst = -1;
    const int days = a->days ? 8 : 2;
    for (int d = 0; d < days; d++) {
        struct tm c = base;
        c.tm_mday += d;
        c.tm_hour = a->hour;
        c.tm_min = a->minute;
        c.tm_isdst = -1;
        const time_t t = mktime(&c);
        if (t == (time_t)-1 || t <= now) {
            continue;
        }
        if (a->days) {
            const int wd = (c.tm_wday + 6) % 7;     /* tm_wday: 0 = Sunday; days bit 0 = Monday */
            if (!(a->days & (1u << wd))) {
                continue;
            }
        }
        return (int64_t)t;
    }
    return 0;
}

int64_t os_alarm_next(void)
{
    os_alarm_t list[OS_ALARM_MAX];
    size_t n;
    lock();
    const int64_t snooze = A.snooze_at;
    n = A.count;
    memcpy(list, A.alarms, n * sizeof(list[0]));
    unlock();
    if (snooze > 0) {
        return snooze;
    }
    const time_t now = time(NULL);
    int64_t best = 0;
    for (size_t i = 0; i < n; i++) {
        if (!list[i].enabled) {
            continue;
        }
        const int64_t t = next_fire(&list[i], now);
        if (t > 0 && (best == 0 || t < best)) {
            best = t;
        }
    }
    return best;
}

/* ---- ring state machine ---- */

static void publish_state(int id, const char *key)
{
    os_event_t ev = { .id = OS_EVT_ALARM, .value = id };
    strncpy(ev.key, key, sizeof(ev.key) - 1);
    os_publish(&ev);
}

static void sound_pcm(uint8_t sound, const uint8_t **pcm, size_t *len)
{
    switch (sound) {
    case 1:
        *pcm = _binary_alarm1_pcm_start;
        *len = (size_t)(_binary_alarm1_pcm_end - _binary_alarm1_pcm_start);
        break;
    case 2:
        *pcm = _binary_alarm2_pcm_start;
        *len = (size_t)(_binary_alarm2_pcm_end - _binary_alarm2_pcm_start);
        break;
    default:
        *pcm = _binary_alarm0_pcm_start;
        *len = (size_t)(_binary_alarm0_pcm_end - _binary_alarm0_pcm_start);
        break;
    }
}

static void fire(const os_alarm_t *a)
{
    lock();
    A.ring = *a;
    A.ring_id = a->id;
    A.ring_t0_us = esp_timer_get_time();
    A.snooze_at = 0;
    A.snooze_id = -1;
    A.prev_volume = (int)os_setting_get(OS_SETTING_VOLUME, OS_VOLUME_DEFAULT);
    sound_pcm(a->sound, &A.snd_pcm, &A.snd_len);
    atomic_store(&A.snd_percent, (int)a->volume);
    atomic_fetch_add(&A.snd_gen, 1);
    atomic_store(&A.snd_run, true);
    unlock();

    /* The voice assistant must not start a call over the ringing */
    if (assistant_state() != OS_ASSIST_IDLE) {
        assistant_stop();
    }
    if (A.snd_task) {
        xTaskNotifyGive(A.snd_task);
    }
    ESP_LOGI(TAG, "alarm %u fired (%02u:%02u)", a->id, a->hour, a->minute);
    diag_stage("alarm");
    publish_state(a->id, "fired");
}

void os_alarm_stop(void)
{
    lock();
    if (A.ring_id < 0) {
        unlock();
        return;
    }
    const int id = A.ring_id;
    A.ring_id = -1;
    atomic_store(&A.snd_run, false);
    if (A.ring.days == 0) {
        const int idx = find_locked((uint8_t)id);
        if (idx >= 0) {
            A.alarms[idx].enabled = false;      /* a once alarm rings once */
            save_locked();
        }
    }
    unlock();
    publish_state(id, "stopped");
}

void os_alarm_snooze(void)
{
    lock();
    if (A.ring_id < 0 || !A.ring.snooze) {
        unlock();
        return;
    }
    const int id = A.ring_id;
    A.ring_id = -1;
    atomic_store(&A.snd_run, false);
    A.snooze_id = id;
    A.snooze_at = (int64_t)time(NULL) + SNOOZE_SECONDS;
    unlock();
    publish_state(id, "snoozed");
}

/* ---- the 1 Hz check ---- */

static void check(void)
{
    const time_t now = time(NULL);
    if ((int64_t)now < TIME_VALID_MIN) {
        return;     /* the clock has not been set: no local time yet */
    }

    lock();
    const bool ring_capped = A.ring_id >= 0 && esp_timer_get_time() - A.ring_t0_us >= RING_LIMIT_US;
    unlock();
    if (ring_capped) {
        ESP_LOGI(TAG, "the ring hit the 15 minute limit");
        os_alarm_stop();
    }

    /* A due snooze */
    os_alarm_t due;
    bool have = false;
    lock();
    if (A.snooze_at > 0 && (int64_t)now >= A.snooze_at) {
        const int idx = find_locked((uint8_t)A.snooze_id);
        if (A.ring_id < 0 && idx >= 0 && A.alarms[idx].enabled) {
            due = A.alarms[idx];
            have = true;
        }
        A.snooze_at = 0;
        A.snooze_id = -1;
    }
    unlock();
    if (have) {
        fire(&due);
        return;
    }

    /* A regular alarm at this minute */
    struct tm tm;
    localtime_r(&now, &tm);
    const int wd = (tm.tm_wday + 6) % 7;
    const int64_t minute = (int64_t)now / 60;
    lock();
    if (A.ring_id < 0) {
        /* A snooze pending does not block a new alarm: fire() cancels it */
        for (size_t i = 0; i < A.count && !have; i++) {
            const os_alarm_t *a = &A.alarms[i];
            if (!a->enabled || a->hour != tm.tm_hour || a->minute != tm.tm_min) {
                continue;
            }
            if (a->days && !(a->days & (1u << wd))) {
                continue;
            }
            if (A.last_fire[a->id] == minute) {
                continue;
            }
            A.last_fire[a->id] = minute;
            due = *a;
            have = true;
        }
    }
    unlock();
    if (have) {
        fire(&due);
    }
}

static void tick_cb(void *arg)
{
    (void)arg;
    if (A.sched_task) {
        xTaskNotifyGive(A.sched_task);
    }
}

static void sched_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        check();
    }
}

/* ---- ring sound: loop the PCM with a 1 s fade-in, at the alarm's volume ---- */

static void ring_once(void)
{
    int16_t block[PLAY_BLOCK];
    const uint8_t *pcm = A.snd_pcm;
    const size_t len = A.snd_len;
    const size_t total = len / sizeof(int16_t);
    if (!pcm || total == 0) {
        return;
    }

    audio_set_volume(atomic_load(&A.snd_percent));
    if (audio_play_start() != ESP_OK) {
        ESP_LOGW(TAG, "audio start failed");
        return;     /* the task retries while the ring is on */
    }
    size_t pos = 0;
    uint32_t played = 0;
    while (atomic_load(&A.snd_run)) {
        size_t n = total - pos;
        if (n > PLAY_BLOCK) {
            n = PLAY_BLOCK;
        }
        const int16_t *src = (const int16_t *)(const void *)(pcm + pos * sizeof(int16_t));
        for (size_t i = 0; i < n; i++) {
            int32_t v = src[i];
            const uint32_t p = played + (uint32_t)i;
            if (p < FADE_SAMPLES) {
                v = v * (int32_t)p / FADE_SAMPLES;
            }
            block[i] = (int16_t)v;
        }
        if (audio_play_write(block, n, 100) != n) {
            break;      /* a stalled write: stop and let the task retry */
        }
        pos += n;
        played += (uint32_t)n;
        if (pos >= total) {
            pos = 0;
        }
    }
    audio_play_stop();
}

static void sound_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        while (atomic_load(&A.snd_run)) {
            const int gen = atomic_load(&A.snd_gen);
            const int prev = A.prev_volume;
            ring_once();
            if (atomic_load(&A.snd_run)) {
                vTaskDelay(pdMS_TO_TICKS(200));
                continue;
            }
            audio_play_stop();
            if (atomic_load(&A.snd_gen) == gen) {
                audio_set_volume(prev);     /* a ring that started meanwhile keeps its own volume */
            }
        }
    }
}

/* ---- start ---- */

void alarm_start(void)
{
    locks_init();
    const esp_err_t err = nvs_open(STORE_NS, NVS_READWRITE, &A.nvs);
    if (err == ESP_OK) {
        A.nvs_ok = true;
        lock();
        load_locked();
        unlock();
    } else {
        ESP_LOGW(TAG, "store unavailable: %s", esp_err_to_name(err));
    }

    if (xTaskCreatePinnedToCore(sched_task, "alarm", SCHED_STACK, NULL, SCHED_PRIO, &A.sched_task, 0) != pdPASS) {
        ESP_LOGE(TAG, "no scheduler task");
        A.sched_task = NULL;
    }
    if (xTaskCreatePinnedToCoreWithCaps(sound_task, "alarm.snd", SND_STACK, NULL, SND_PRIO, &A.snd_task, 0,
                                       MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "no sound task");
        A.snd_task = NULL;
    }

    if (A.sched_task) {
        const esp_timer_create_args_t args = { .callback = tick_cb, .name = "alarm" };
        if (esp_timer_create(&args, &A.tick) == ESP_OK) {
            esp_timer_start_periodic(A.tick, TICK_US);
        } else {
            ESP_LOGE(TAG, "no 1 Hz timer");
        }
    }
}
