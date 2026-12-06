/*
 * Persistent settings: int32 values in the NVS namespace "sys".
 *
 * Values live in a RAM cache; changes reach flash later, from settings_flush() which the UI task
 * calls in the idle gap after a frame. A flash write stalls the caches of both cores, so it must
 * not land in the middle of a frame.
 */
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "os_internal.h"

#define CACHE_SIZE      32
#define FLUSH_DELAY_US  300000      /* let a burst of changes settle before writing */

static const char *TAG = "os.settings";

typedef struct {
    char key[OS_KEY_MAX];
    int32_t value;
    bool present;       /* stored (or set); false: known to be absent from NVS */
    bool dirty;
} entry_t;

static nvs_handle_t s_nvs;
static entry_t s_cache[CACHE_SIZE];
static size_t s_count;
static int64_t s_changed_us;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

esp_err_t settings_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs erasing (%s)", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err == ESP_OK) {
        err = nvs_open("sys", NVS_READWRITE, &s_nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "settings unavailable: %s", esp_err_to_name(err));
    }
    return err;
}

/* Cache entry for key, loaded from NVS on first use; NULL when the cache is full. Call locked. */
static entry_t *lookup(const char *key)
{
    for (size_t i = 0; i < s_count; i++) {
        if (!strncmp(s_cache[i].key, key, OS_KEY_MAX - 1)) {
            return &s_cache[i];
        }
    }
    return s_count < CACHE_SIZE ? &s_cache[s_count] : NULL;
}

int32_t os_setting_get(const char *key, int32_t def)
{
    portENTER_CRITICAL(&s_lock);
    entry_t *e = lookup(key);
    const bool cached = e && e < &s_cache[s_count];
    const int32_t v = cached && e->present ? e->value : def;
    portEXIT_CRITICAL(&s_lock);
    if (cached || !e) {
        return v;
    }
    /* First use: read NVS outside the lock, then remember (also that it is absent) */
    int32_t stored = 0;
    const bool present = s_nvs && nvs_get_i32(s_nvs, key, &stored) == ESP_OK;
    portENTER_CRITICAL(&s_lock);
    e = lookup(key);
    if (e && e == &s_cache[s_count]) {
        strncpy(e->key, key, OS_KEY_MAX - 1);
        e->value = stored;
        e->present = present;
        e->dirty = false;
        s_count++;
    }
    const int32_t out = e && e->present ? e->value : def;
    portEXIT_CRITICAL(&s_lock);
    return out;
}

bool os_setting_present(const char *key)
{
    (void)os_setting_get(key, 0);     /* make sure it is cached */
    portENTER_CRITICAL(&s_lock);
    entry_t *e = lookup(key);
    const bool present = e && e < &s_cache[s_count] && e->present;
    portEXIT_CRITICAL(&s_lock);
    return present;
}

esp_err_t os_setting_set(const char *key, int32_t value)
{
    if (strlen(key) >= OS_KEY_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    os_setting_get(key, 0);     /* make sure it is cached */
    portENTER_CRITICAL(&s_lock);
    entry_t *e = lookup(key);
    const bool cached = e && e < &s_cache[s_count];
    const bool changed = cached && (!e->present || e->value != value);
    if (changed) {
        e->value = value;
        e->present = true;
        e->dirty = true;
        s_changed_us = esp_timer_get_time();
    }
    portEXIT_CRITICAL(&s_lock);
    if (!cached) {
        ESP_LOGE(TAG, "%s not stored: too many settings", key);
        return ESP_ERR_NO_MEM;
    }
    if (changed) {
        if (!strcmp(key, OS_SETTING_VOLUME)) {
            audio_set_volume((int)value);
        }
        os_event_t ev = { .id = OS_EVT_SETTING_CHANGED, .value = value };
        strncpy(ev.key, key, sizeof(ev.key) - 1);
        os_publish(&ev);
    }
    return ESP_OK;
}

void settings_flush(void)
{
    if (!s_nvs) {
        return;
    }
    bool wrote = false;
    for (;;) {
        char key[OS_KEY_MAX];
        int32_t value = 0;
        bool found = false;
        portENTER_CRITICAL(&s_lock);
        if (esp_timer_get_time() - s_changed_us >= FLUSH_DELAY_US) {
            for (size_t i = 0; i < s_count && !found; i++) {
                if (s_cache[i].dirty) {
                    s_cache[i].dirty = false;
                    memcpy(key, s_cache[i].key, sizeof(key));
                    value = s_cache[i].value;
                    found = true;
                }
            }
        }
        portEXIT_CRITICAL(&s_lock);
        if (!found) {
            break;
        }
        const esp_err_t err = nvs_set_i32(s_nvs, key, value);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "%s = %ld not stored: %s", key, (long)value, esp_err_to_name(err));
        }
        wrote = true;
    }
    if (wrote && nvs_commit(s_nvs) != ESP_OK) {
        ESP_LOGE(TAG, "commit failed");
    }
}
