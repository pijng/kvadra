/*
 * Weather: current conditions from open-meteo (no API key), a small NVS-backed store and the
 * OS_EVT_WEATHER publisher. The city is geocoded once (also when the user sets a new one); the
 * cached coordinates are reused afterwards.
 *
 *   - "weather" task (PSRAM stack, core 0, priority 2): waits 5 s after boot, then fetches when
 *     Wi-Fi is up; every 30 minutes after a success, every 10 minutes after a failure. Only
 *     os_net_* is used for the network (synchronous completion, polled with os_net_result).
 *   - "weather.nvs" task (internal stack): the only writer of the NVS namespace "weather".
 *     Flash/NVS must not be accessed from a PSRAM stack (the cache may be off), so the weather
 *     task only queues a snapshot; this task opens its own handle and writes it.
 *   - Storage: "city" (string, what the user typed), "lat"/"lon" (int32, 1e-6 degrees), "data"
 *     (blob, os_weather_t) and "upd" (u64, unix seconds of the last successful update).
 *
 * A failed update keeps the old data and publishes key "error" at most once per 10 minutes;
 * a successful one publishes OS_EVT_WEATHER with value = the rounded temperature and key "ok".
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "os_internal.h"

static const char *TAG = "os.weather";

#define STORE_NS            "weather"
#define KEY_CITY            "city"
#define KEY_LAT             "lat"
#define KEY_LON             "lon"
#define KEY_DATA            "data"
#define KEY_UPD             "upd"

#define TASK_PRIO           2
#define TASK_STACK          8192            /* cJSON + the URL buffers: PSRAM */
#define SAVE_PRIO           2
#define SAVE_STACK          3072            /* NVS writes: internal RAM */

#define BOOT_DELAY_US       (5LL * 1000000)
#define UPDATE_US           (30LL * 60 * 1000000)
#define FAIL_RETRY_US       (10LL * 60 * 1000000)
#define NO_WIFI_RETRY_US    (10LL * 1000000)
#define REQ_LIMIT_US        (45LL * 1000000)
#define CITY_WAIT_MS        20000
#define ERROR_GAP_US        (10LL * 60 * 1000000)
#define TIME_VALID_MIN      1500000000LL    /* 2017: earlier means the clock is not set */

#define URL_MAX             256
#define CITY_MAX            32
#define GEO_BASE            "https://geocoding-api.open-meteo.com/v1/search?name="
#define GEO_TAIL            "&count=1&language=ru&format=json"
#define FORECAST_FMT        "https://api.open-meteo.com/v1/forecast?latitude=%.6f&longitude=%.6f" \
                            "&current=temperature_2m,weather_code" \
                            "&daily=temperature_2m_max,temperature_2m_min&timezone=auto&forecast_days=1"

enum { STAGE_NONE, STAGE_GEO, STAGE_FORECAST };
enum { NOTIFY_NOW = 1u << 0 };

/* What the NVS task writes: a full snapshot (last write wins) */
typedef struct {
    char city[CITY_MAX];
    int32_t lat, lon;
    os_weather_t data;
    int64_t last_unix;
} weather_save_t;

static struct {
    SemaphoreHandle_t mutex;            /* the store: task <-> callers */
    SemaphoreHandle_t city_done;        /* the geocode of a new city finished */
    StaticSemaphore_t mutex_buf, city_buf;
    TaskHandle_t task, save_task;
    QueueHandle_t save_q;
    /* the store */
    os_weather_t data;
    char city[CITY_MAX];
    int32_t lat, lon;                   /* 1e-6 degrees */
    bool has_coords;
    int64_t last_unix;                  /* 0: never */
    int64_t last_ok_us;                 /* esp_timer, RAM only */
    int64_t last_err_us;
    /* a city change the caller asked for and waits on (UI/console task) */
    bool city_waiting;
    char city_req[CITY_MAX];
    esp_err_t city_res;
    uint32_t city_gen;                  /* bumped by every set_city: stale geocodes are ignored */
    /* the weather task's request */
    int net_id;                         /* -1: none outstanding */
    int stage;
    int64_t req_us;
    int64_t next_us;
    char geo_city[CITY_MAX];            /* name in the geocode URL, copied on success */
    uint32_t geo_gen;                   /* the generation the in-flight geocode belongs to */
    bool geo_user;                      /* the geocode serves a caller (not the periodic update) */
} W = { .net_id = -1, .next_us = 0 };

/* ---- small helpers ---- */

static void locks_init(void)
{
    if (!W.mutex) {
        W.mutex = xSemaphoreCreateMutexStatic(&W.mutex_buf);
    }
    if (!W.city_done) {
        W.city_done = xSemaphoreCreateBinaryStatic(&W.city_buf);
    }
}

static void lock(void)
{
    xSemaphoreTake(W.mutex, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(W.mutex);
}

/* Copy at most cap-1 bytes, cutting only between UTF-8 characters */
static void copy_utf8(char *dst, size_t cap, const char *src)
{
    size_t n = src ? strlen(src) : 0;
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    if (n) {
        memcpy(dst, src, n);
    }
    dst[n] = 0;
}

/* Percent-encode every byte outside RFC 3986 unreserved (UTF-8 goes byte by byte) */
static void url_encode(const char *in, char *out, size_t cap)
{
    static const char HEX[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 4 < cap; p++) {
        const unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            out[o++] = (char)c;
        } else {
            out[o++] = '%';
            out[o++] = HEX[c >> 4];
            out[o++] = HEX[c & 0x0F];
        }
    }
    out[o] = 0;
}

static bool clock_valid(void)
{
    return (int64_t)time(NULL) >= TIME_VALID_MIN;
}

/* Seconds since the last success: unix when the clock is set, the monotonic timer otherwise */
static uint32_t age_s_locked(void)
{
    if (W.last_unix && clock_valid()) {
        const int64_t d = (int64_t)time(NULL) - W.last_unix;
        return d < 0 ? 0 : (uint32_t)d;
    }
    if (W.last_ok_us) {
        const int64_t d = (esp_timer_get_time() - W.last_ok_us) / 1000000;
        return d < 0 ? 0 : (uint32_t)d;
    }
    return UINT32_MAX;      /* never updated */
}

static bool wifi_connected(void)
{
    os_wifi_status_t st;
    os_wifi_get_status(&st);
    return st.state == OS_WIFI_CONNECTED;
}

/* ---- NVS: written only from the internal-stack task ---- */

static void save_task(void *arg)
{
    (void)arg;
    nvs_handle_t h;
    if (nvs_open(STORE_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "store unavailable");
        vTaskDelete(NULL);
        return;
    }
    weather_save_t st;
    for (;;) {
        if (xQueueReceive(W.save_q, &st, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        esp_err_t err = nvs_set_str(h, KEY_CITY, st.city);
        if (err == ESP_OK) {
            err = nvs_set_i32(h, KEY_LAT, st.lat);
        }
        if (err == ESP_OK) {
            err = nvs_set_i32(h, KEY_LON, st.lon);
        }
        if (err == ESP_OK) {
            err = nvs_set_blob(h, KEY_DATA, &st.data, sizeof(st.data));
        }
        if (err == ESP_OK) {
            err = nvs_set_u64(h, KEY_UPD, (uint64_t)st.last_unix);
        }
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "store: %s", esp_err_to_name(err));
        }
    }
}

/* Queue the current store for the writer; the queue holds one item, so the latest wins */
static void queue_save(void)
{
    if (!W.save_q) {
        return;
    }
    weather_save_t st;
    lock();
    memcpy(st.city, W.city, sizeof(st.city));
    st.lat = W.lat;
    st.lon = W.lon;
    st.data = W.data;
    st.last_unix = W.last_unix;
    unlock();
    xQueueOverwrite(W.save_q, &st);
}

static void load_store(void)
{
    nvs_handle_t h;
    if (nvs_open(STORE_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = sizeof(W.city);
    if (nvs_get_str(h, KEY_CITY, W.city, &len) != ESP_OK) {
        W.city[0] = '\0';
    }
    int32_t lat = 0, lon = 0;
    const bool coords = nvs_get_i32(h, KEY_LAT, &lat) == ESP_OK && nvs_get_i32(h, KEY_LON, &lon) == ESP_OK;
    if (coords && lat >= -90 * 1000000 && lat <= 90 * 1000000 && lon >= -180 * 1000000 && lon <= 180 * 1000000) {
        W.lat = lat;
        W.lon = lon;
        W.has_coords = true;
    }
    os_weather_t d;
    size_t dl = sizeof(d);
    if (nvs_get_blob(h, KEY_DATA, &d, &dl) == ESP_OK && dl == sizeof(d)) {
        if (!memchr(d.city, 0, sizeof(d.city))) {
            d.city[sizeof(d.city) - 1] = 0;
        }
        if (!W.city[0]) {
            copy_utf8(W.city, sizeof(W.city), d.city);
        }
        d.updated_s = 0;
        W.data = d;
    }
    uint64_t upd = 0;
    if (nvs_get_u64(h, KEY_UPD, &upd) == ESP_OK) {
        W.last_unix = (int64_t)upd;
    }
    nvs_close(h);
    ESP_LOGI(TAG, "store: city '%s' coords %s data %s", W.city, W.has_coords ? "yes" : "no",
             W.data.valid ? "yes" : "no");
}

/* ---- events ---- */

static void publish_ok(int16_t temp)
{
    os_event_t ev = { .id = OS_EVT_WEATHER, .value = temp };
    memcpy(ev.key, "ok", 3);
    os_publish(&ev);
}

/* At most one "error" event per 10 minutes: the UI must not blink on every retry */
static void publish_error(void)
{
    int32_t value = 0;
    int64_t now = esp_timer_get_time();
    lock();
    if (W.last_err_us && now - W.last_err_us < ERROR_GAP_US) {
        unlock();
        return;
    }
    W.last_err_us = now;
    if (W.data.valid) {
        value = W.data.temp_c;
    }
    unlock();
    os_event_t ev = { .id = OS_EVT_WEATHER, .value = value };
    memcpy(ev.key, "error", 6);
    os_publish(&ev);
}

/* ---- parsing (the body is valid until os_net_free; called before it) ---- */

static esp_err_t parse_geo(const os_net_result_t *r, int32_t *lat, int32_t *lon)
{
    if (r->status != 200 || !r->body || r->len == 0) {
        return ESP_FAIL;
    }
    cJSON *root = cJSON_ParseWithLength(r->body, r->len);
    if (!root) {
        return ESP_FAIL;
    }
    esp_err_t err = ESP_FAIL;
    const cJSON *results = cJSON_GetObjectItemCaseSensitive(root, "results");
    if (cJSON_IsArray(results)) {
        if (cJSON_GetArraySize(results) == 0) {
            err = ESP_ERR_NOT_FOUND;
        } else {
            const cJSON *first = cJSON_GetArrayItem(results, 0);
            const cJSON *la = cJSON_GetObjectItemCaseSensitive(first, "latitude");
            const cJSON *lo = cJSON_GetObjectItemCaseSensitive(first, "longitude");
            if (cJSON_IsNumber(la) && cJSON_IsNumber(lo)) {
                *lat = (int32_t)llround(la->valuedouble * 1000000.0);
                *lon = (int32_t)llround(lo->valuedouble * 1000000.0);
                err = ESP_OK;
            }
        }
    } else if (!results) {
        /* open-meteo omits "results" entirely when nothing matched */
        err = ESP_ERR_NOT_FOUND;
    }
    cJSON_Delete(root);
    return err;
}

static bool parse_forecast(const os_net_result_t *r, int16_t *temp, int16_t *tmax, int16_t *tmin, uint8_t *code)
{
    if (r->status != 200 || !r->body || r->len == 0) {
        return false;
    }
    cJSON *root = cJSON_ParseWithLength(r->body, r->len);
    if (!root) {
        return false;
    }
    bool ok = false;
    const cJSON *cur = cJSON_GetObjectItemCaseSensitive(root, "current");
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(cur, "temperature_2m");
    const cJSON *c = cJSON_GetObjectItemCaseSensitive(cur, "weather_code");
    if (cJSON_IsNumber(t) && cJSON_IsNumber(c)) {
        *temp = (int16_t)lroundf((float)t->valuedouble);
        *code = (uint8_t)lroundf((float)c->valuedouble);
        *tmax = *tmin = *temp;
        const cJSON *daily = cJSON_GetObjectItemCaseSensitive(root, "daily");
        const cJSON *dmax = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(daily, "temperature_2m_max"), 0);
        const cJSON *dmin = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(daily, "temperature_2m_min"), 0);
        if (cJSON_IsNumber(dmax)) {
            *tmax = (int16_t)lroundf((float)dmax->valuedouble);
        }
        if (cJSON_IsNumber(dmin)) {
            *tmin = (int16_t)lroundf((float)dmin->valuedouble);
        }
        ok = true;
    }
    cJSON_Delete(root);
    return ok;
}

/* ---- requests ---- */

static void geo_done(esp_err_t res, int32_t lat, int32_t lon)
{
    bool wake_caller = false;
    lock();
    /* A late answer for a city the caller has already replaced: drop it */
    const bool stale = W.geo_user && W.geo_gen != W.city_gen;
    if (stale) {
        unlock();
        W.next_us = 0;              /* the newer request is picked up next iteration */
        return;
    }
    if (res == ESP_OK) {
        copy_utf8(W.city, sizeof(W.city), W.geo_city);
        W.lat = lat;
        W.lon = lon;
        W.has_coords = true;
        if (W.city_waiting) {
            W.city_res = ESP_OK;
            W.city_waiting = false;
            wake_caller = true;
        }
    } else if (W.city_waiting) {
        W.city_res = res;
        W.city_waiting = false;
        wake_caller = true;
    }
    unlock();
    if (wake_caller) {
        xSemaphoreGive(W.city_done);
    }
    if (res == ESP_OK) {
        ESP_LOGI(TAG, "geocoded '%s'", W.geo_city);
        queue_save();
        W.next_us = 0;              /* fetch the forecast right away */
    } else {
        ESP_LOGW(TAG, "geocode '%s': %s", W.geo_city, esp_err_to_name(res));
        publish_error();
        W.next_us = esp_timer_get_time() + FAIL_RETRY_US;
    }
}

static void start_geocode(const char *name)
{
    copy_utf8(W.geo_city, sizeof(W.geo_city), name);
    char enc[3 * CITY_MAX];
    char url[URL_MAX];
    url_encode(W.geo_city, enc, sizeof(enc));
    snprintf(url, sizeof(url), GEO_BASE "%s" GEO_TAIL, enc);
    const int id = os_net_request("GET", url, NULL, NULL, 0);
    if (id < 0) {
        geo_done(id == OS_NET_ERR_STATE ? ESP_ERR_INVALID_STATE : ESP_FAIL, 0, 0);
        return;
    }
    W.net_id = id;
    W.stage = STAGE_GEO;
    W.req_us = esp_timer_get_time();
}

static void start_forecast(void)
{
    int32_t lat = 0, lon = 0;
    lock();
    if (W.has_coords) {
        lat = W.lat;
        lon = W.lon;
    }
    unlock();
    char url[URL_MAX];
    snprintf(url, sizeof(url), FORECAST_FMT, lat / 1000000.0, lon / 1000000.0);
    const int id = os_net_request("GET", url, NULL, NULL, 0);
    if (id < 0) {
        ESP_LOGW(TAG, "forecast: %d", id);
        publish_error();
        W.next_us = esp_timer_get_time() + FAIL_RETRY_US;
        return;
    }
    W.net_id = id;
    W.stage = STAGE_FORECAST;
    W.req_us = esp_timer_get_time();
}

static void forecast_done(bool ok, int16_t temp, int16_t tmax, int16_t tmin, uint8_t code)
{
    if (!ok) {
        ESP_LOGW(TAG, "forecast failed");
        publish_error();
        W.next_us = esp_timer_get_time() + FAIL_RETRY_US;
        return;
    }
    os_weather_t d;
    lock();
    d = W.data;
    d.valid = true;
    d.temp_c = temp;
    d.tmax_c = tmax;
    d.tmin_c = tmin;
    d.code = code;
    d.updated_s = 0;
    copy_utf8(d.city, sizeof(d.city), W.city);
    W.data = d;
    W.last_unix = clock_valid() ? (int64_t)time(NULL) : 0;
    W.last_ok_us = esp_timer_get_time();
    unlock();
    queue_save();
    publish_ok(temp);
    ESP_LOGI(TAG, "now %d C (%s), today %d..%d", temp, os_weather_text(code), tmin, tmax);
    W.next_us = esp_timer_get_time() + UPDATE_US;
}

static void net_done(const os_net_result_t *r)
{
    const int stage = W.stage;
    W.stage = STAGE_NONE;
    if (stage == STAGE_GEO) {
        int32_t lat = 0, lon = 0;
        const esp_err_t err = parse_geo(r, &lat, &lon);
        geo_done(err, lat, lon);
    } else if (stage == STAGE_FORECAST) {
        int16_t t = 0, tmax = 0, tmin = 0;
        uint8_t code = 0;
        const bool ok = parse_forecast(r, &t, &tmax, &tmin, &code);
        forecast_done(ok, t, tmax, tmin, code);
    }
}

/* ---- the task ---- */

static bool city_pending(void)
{
    lock();
    const bool pending = W.city_waiting;
    unlock();
    return pending;
}

/* The name of a pending city change, copied under the lock */
static void pending_city(char *out, size_t cap)
{
    lock();
    copy_utf8(out, cap, W.city_req);
    unlock();
}

static void weather_task(void *arg)
{
    (void)arg;
    W.next_us = esp_timer_get_time() + BOOT_DELAY_US;
    for (;;) {
        const int64_t now = esp_timer_get_time();
        uint32_t bits = 0;
        TickType_t wait;
        if (W.net_id > 0) {
            wait = pdMS_TO_TICKS(200);              /* poll the completion */
        } else if (W.next_us <= now) {
            wait = 0;
        } else {
            wait = pdMS_TO_TICKS((W.next_us - now) / 1000);
        }
        xTaskNotifyWait(0, 0xFFFFFFFF, &bits, wait);
        (void)bits;

        /* A request finished or timed out */
        if (W.net_id > 0) {
            os_net_result_t r;
            const int id = W.net_id;
            if (os_net_result(id, &r)) {
                W.net_id = -1;
                net_done(&r);
                os_net_free(id);
            } else if (esp_timer_get_time() - W.req_us > REQ_LIMIT_US) {
                os_net_free(id);                    /* cancels and releases in the background */
                W.net_id = -1;
                W.stage = STAGE_NONE;
                publish_error();
                W.next_us = esp_timer_get_time() + FAIL_RETRY_US;
            }
        }

        if (W.net_id > 0) {
            continue;                               /* one request at a time */
        }

        /* os_weather_refresh: an explicit request starts an update right away */
        if ((bits & NOTIFY_NOW) && !city_pending()) {
            W.next_us = 0;
        }

        /* A city the user asked for goes first */
        if (city_pending()) {
            char name[CITY_MAX];
            pending_city(name, sizeof(name));
            copy_utf8(W.geo_city, sizeof(W.geo_city), name);
            lock();
            W.geo_gen = W.city_gen;         /* a later set_city makes this answer stale */
            W.geo_user = true;
            unlock();
            if (name[0] && wifi_connected()) {
                start_geocode(name);
            } else {
                /* No Wi-Fi: tell the caller instead of waiting for the 20 s timeout */
                geo_done(name[0] ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_ARG, 0, 0);
            }
            continue;
        }

        /* The periodic update */
        if (esp_timer_get_time() >= W.next_us) {
            if (!wifi_connected()) {
                W.next_us = esp_timer_get_time() + NO_WIFI_RETRY_US;
                continue;
            }
            bool coords;
            bool have_city;
            lock();
            coords = W.has_coords;
            have_city = W.city[0] != '\0';
            unlock();
            if (coords) {
                start_forecast();
            } else if (have_city) {
                char name[CITY_MAX];
                lock();
                copy_utf8(name, sizeof(name), W.city);
                W.geo_user = false;         /* the periodic update has no caller to wake */
                unlock();
                start_geocode(name);
            } else {
                W.next_us = esp_timer_get_time() + UPDATE_US;   /* nothing to ask for */
            }
        }
    }
}

/* ---- public API ---- */

bool os_weather_get(os_weather_t *out)
{
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (!W.mutex) {
        return false;
    }
    lock();
    *out = W.data;
    out->updated_s = age_s_locked();
    const bool valid = W.data.valid;
    unlock();
    return valid;
}

void os_weather_refresh(void)
{
    if (!W.task || !wifi_connected()) {
        return;                                     /* ignored without Wi-Fi */
    }
    xTaskNotify(W.task, NOTIFY_NOW, eSetBits);
}

esp_err_t os_weather_set_city(const char *name)
{
    if (!name || !name[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!W.task || !W.mutex) {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    if (W.city_waiting) {
        unlock();
        return ESP_ERR_INVALID_STATE;               /* one city change at a time */
    }
    copy_utf8(W.city_req, sizeof(W.city_req), name);
    W.city_waiting = true;
    W.city_res = ESP_FAIL;
    W.city_gen++;
    const uint32_t gen = W.city_gen;
    unlock();
    while (xSemaphoreTake(W.city_done, 0) == pdTRUE) {
        /* a token left by a caller that timed out must not satisfy this one */
    }
    xTaskNotify(W.task, NOTIFY_NOW, eSetBits);
    if (xSemaphoreTake(W.city_done, pdMS_TO_TICKS(CITY_WAIT_MS)) != pdTRUE) {
        lock();
        if (W.city_gen == gen) {
            W.city_waiting = false;
        }
        unlock();
        return ESP_ERR_TIMEOUT;
    }
    return W.city_res;
}

const char *os_weather_text(uint8_t code)
{
    switch (code) {
    case 0:  return "Ясно";
    case 1:  return "Преимущественно ясно";
    case 2:  return "Переменная облачность";
    case 3:  return "Пасмурно";
    case 45:
    case 48: return "Туман";
    case 51:
    case 53:
    case 55: return "Морось";
    case 56:
    case 57: return "Ледяная морось";
    case 61:
    case 63:
    case 65: return "Дождь";
    case 66:
    case 67: return "Ледяной дождь";
    case 71:
    case 73:
    case 75: return "Снег";
    case 77: return "Снежные зёрна";
    case 80:
    case 81:
    case 82: return "Ливень";
    case 85:
    case 86: return "Снегопад";
    case 95: return "Гроза";
    case 96:
    case 99: return "Гроза с градом";
    default: return "Облачно";
    }
}

/* ---- start ---- */

void weather_start(void)
{
    locks_init();

    lock();
    load_store();
    unlock();

    W.save_q = xQueueCreate(1, sizeof(weather_save_t));
    if (W.save_q) {
        if (xTaskCreatePinnedToCore(save_task, "weather.nvs", SAVE_STACK, NULL, SAVE_PRIO, &W.save_task, 0) != pdPASS) {
            ESP_LOGE(TAG, "no store task");
            W.save_task = NULL;
        }
    } else {
        ESP_LOGW(TAG, "no store queue: changes stay in RAM");
    }

    if (xTaskCreatePinnedToCoreWithCaps(weather_task, "weather", TASK_STACK, NULL, TASK_PRIO, &W.task, 0,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "no weather task");
        W.task = NULL;
    }
    ESP_LOGI(TAG, "started");
}
