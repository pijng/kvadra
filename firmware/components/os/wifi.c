/*
 * Wi-Fi station: esp_wifi in station mode, saved networks in NVS and time from SNTP.
 *
 * The public functions run on the UI task (or the shell) and only queue a command; all radio
 * work happens on the "wifi" task. Radio events arrive on the default event loop's task and
 * update the state under a mutex; work that must not stall that task (flash writes, SNTP start,
 * the RTC write) is left as a flag for the wifi task tick.
 *
 * Saved networks: up to MAX_SAVED {ssid, password} records in one blob in the NVS namespace
 * "wifi", most recent first. They are written only when a connection got an IP address.
 *
 * Without a radio (the emulator) esp_wifi_init fails: the service logs a warning and stays
 * unavailable, in the OFF state, and never blocks boot.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_attr.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "os_internal.h"

#define WIFI_SSID_LEN       32
#define WIFI_PASS_LEN       63
#define MAX_SAVED           8
#define MAX_SCAN            32
#define SCAN_FETCH_MAX      64          /* AP records fetched per scan before dedupe */
#define CONNECT_RETRIES     2           /* retries during connect before FAILED */
#define RETRY_INTERVAL_US   (10 * 1000 * 1000)
#define CMD_DEPTH           8
#define TASK_TICK_MS        500
#define NVS_NAMESPACE       "wifi"
#define NVS_KEY_NETS        "nets"

typedef struct {
    char ssid[WIFI_SSID_LEN + 1];
    char pass[WIFI_PASS_LEN + 1];
} wifi_cred_t;

typedef enum {
    CMD_ENABLE,
    CMD_CONNECT,
    CMD_SCAN,
    CMD_FORGET,
    CMD_SLEEP,              /* asleep/awake: modem PS and the sleep policy (radio off + sync windows) */
} wifi_cmd_type_t;

typedef struct {
    wifi_cmd_type_t type;
    bool on;
    char ssid[WIFI_SSID_LEN + 1];
    char pass[WIFI_PASS_LEN + 1];
} wifi_cmd_t;

static const char *TAG = "os.wifi";

static SemaphoreHandle_t s_lock;
static QueueHandle_t s_queue;
static bool s_available;

/* Connection state */
static bool s_enabled;                  /* OS_SETTING_WIFI */
static bool s_started;                  /* esp_wifi_start done */
static os_wifi_state_t s_state = OS_WIFI_OFF;
static char s_ssid[WIFI_SSID_LEN + 1];  /* target or last network */
static char s_password[WIFI_PASS_LEN + 1];
static int8_t s_rssi;
static char s_ip[16];
static char s_mac[18];
static int s_failures;                  /* disconnects since the current connect attempt */
static bool s_reconnect;                /* retry esp_wifi_connect for the current attempt */
static bool s_connect_pending;          /* apply the config and connect again (state was busy) */
static bool s_connecting;               /* an attempt is in flight (also while DISCONNECTED) */
static bool s_low_power;                /* WIFI_PS_MAX_MODEM between DTIMs (asleep, the power saver) */
static int64_t s_retry_at_us;           /* next auto-reconnect (later disconnects) */

/* Sleep policy (OS_SETTING_WIFI_SLEEP=0): the radio is disconnected while the screen sleeps and
 * comes back only inside short sync windows. Times are esp_timer_get_time(). */
static bool s_sleep_paused;             /* asleep with the radio off: a sync window reconnects */
static int64_t s_sync_at_us;            /* when the next sync window opens (0: none) */
static int64_t s_window_until_us;       /* nonzero while a sync window is open */
static int64_t s_period_us = 900e6;     /* sync every 15 min */
static int64_t s_window_us = 12e6;      /* 12 s inside a window */

/* Saved networks, most recent first */
static EXT_RAM_BSS_ATTR wifi_cred_t s_saved[MAX_SAVED];
static size_t s_saved_count;

/* Last scan */
static EXT_RAM_BSS_ATTR os_wifi_ap_t s_scan[MAX_SCAN];
static size_t s_scan_count;
static bool s_scan_pending;             /* requested while connecting: start it later */
static EXT_RAM_BSS_ATTR os_wifi_ap_t s_scan_build[MAX_SCAN]; /* used only by the event handler (small stack there) */

/* Work passed from the event handler to the wifi task */
static bool s_save_pending;
static bool s_sntp_pending;
static bool s_sntp_started;
static bool s_time_set;
static bool s_time_synced;

static nvs_handle_t s_nvs;
static bool s_nvs_ok;

static void wifi_lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void wifi_unlock(void)
{
    xSemaphoreGive(s_lock);
}

static void publish_state(os_wifi_state_t state)
{
    const os_event_t ev = { .id = OS_EVT_WIFI, .value = state };
    os_publish(&ev);
}

static void publish_scan_done(size_t count)
{
    const os_event_t ev = { .id = OS_EVT_WIFI_SCAN_DONE, .value = (int32_t)count };
    os_publish(&ev);
}

/* ---- saved networks (the credential list is protected by s_lock, NVS only by the task) ---- */

static bool cred_saved_locked(const char *ssid)
{
    for (size_t i = 0; i < s_saved_count; i++) {
        if (!strcmp(s_saved[i].ssid, ssid)) {
            return true;
        }
    }
    return false;
}

/* Add or move to the front (most recent first), dropping the oldest beyond MAX_SAVED */
static void cred_save_locked(const char *ssid, const char *pass)
{
    size_t i;
    for (i = 0; i < s_saved_count; i++) {
        if (!strcmp(s_saved[i].ssid, ssid)) {
            break;
        }
    }
    if (i == s_saved_count) {
        if (s_saved_count < MAX_SAVED) {
            s_saved_count++;
        } else {
            i = MAX_SAVED - 1;
        }
        memmove(&s_saved[1], &s_saved[0], i * sizeof(s_saved[0]));
        i = 0;
    } else if (i > 0) {
        const wifi_cred_t moved = s_saved[i];
        memmove(&s_saved[1], &s_saved[0], i * sizeof(s_saved[0]));
        s_saved[0] = moved;
        i = 0;
    }
    snprintf(s_saved[i].ssid, sizeof(s_saved[i].ssid), "%s", ssid);
    snprintf(s_saved[i].pass, sizeof(s_saved[i].pass), "%s", pass);
}

static bool cred_forget_locked(const char *ssid)
{
    for (size_t i = 0; i < s_saved_count; i++) {
        if (strcmp(s_saved[i].ssid, ssid)) {
            continue;
        }
        memmove(&s_saved[i], &s_saved[i + 1], (s_saved_count - i - 1) * sizeof(s_saved[0]));
        s_saved_count--;
        memset(&s_saved[s_saved_count], 0, sizeof(s_saved[0]));
        for (size_t j = 0; j < s_scan_count; j++) {
            s_scan[j].saved = cred_saved_locked(s_scan[j].ssid);
        }
        return true;
    }
    return false;
}

/* Write the whole credential list to NVS; task context only */
static void saved_store(void)
{
    if (!s_nvs_ok) {
        return;
    }
    wifi_cred_t nets[MAX_SAVED];
    wifi_lock();
    memcpy(nets, s_saved, sizeof(nets));
    wifi_unlock();
    esp_err_t err = nvs_set_blob(s_nvs, NVS_KEY_NETS, nets, sizeof(nets));
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "saved networks not stored: %s", esp_err_to_name(err));
    }
}

/* Load and sanitize the credential list; called once before the task runs */
static void saved_load(void)
{
    wifi_cred_t nets[MAX_SAVED];
    size_t len = sizeof(nets);
    const esp_err_t err = nvs_get_blob(s_nvs, NVS_KEY_NETS, nets, &len);
    if (err != ESP_OK) {
        if (err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "saved networks unreadable: %s", esp_err_to_name(err));
        }
        return;
    }
    if (len != sizeof(nets)) {
        ESP_LOGW(TAG, "saved networks: unexpected size %u", (unsigned)len);
        return;
    }
    size_t n = 0;
    for (size_t i = 0; i < MAX_SAVED; i++) {
        if (!nets[i].ssid[0]) {
            continue;
        }
        nets[i].ssid[WIFI_SSID_LEN] = 0;
        nets[i].pass[WIFI_PASS_LEN] = 0;
        if (n != i) {
            nets[n] = nets[i];
        }
        n++;
    }
    memset(&nets[n], 0, (MAX_SAVED - n) * sizeof(nets[0]));
    wifi_lock();
    memcpy(s_saved, nets, sizeof(nets));
    s_saved_count = n;
    wifi_unlock();
    ESP_LOGI(TAG, "%u saved network(s)", (unsigned)n);
}

/* ---- actions (task context) ---- */

/* Set the station configuration and start a connection; returns the first error */
static esp_err_t radio_connect(const char *ssid, const char *pass)
{
    wifi_config_t cfg = { 0 };
    const size_t slen = strlen(ssid);
    const size_t plen = strlen(pass);
    memcpy(cfg.sta.ssid, ssid, slen);
    memcpy(cfg.sta.password, pass, plen);
    /* WPA2 or newer when a password is given (the threshold is the weakest accepted mode) */
    cfg.sta.threshold.authmode = plen ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        return err;
    }
    return esp_wifi_connect();
}

/* Issue a connection attempt to a network; also used for the boot auto-connect */
static void connect_now(const char *ssid, const char *pass)
{
    wifi_lock();
    if (!s_available || !s_enabled || !s_started) {
        wifi_unlock();
        return;
    }
    /* No password given: a saved network connects with its stored one */
    if (!pass[0]) {
        for (size_t i = 0; i < s_saved_count; i++) {
            if (!strcmp(s_saved[i].ssid, ssid)) {
                pass = s_saved[i].pass;
                break;
            }
        }
    }
    snprintf(s_ssid, sizeof(s_ssid), "%s", ssid);
    snprintf(s_password, sizeof(s_password), "%s", pass);
    char use_pass[WIFI_PASS_LEN + 1];   /* copy: s_password is shared with the event handler */
    snprintf(use_pass, sizeof(use_pass), "%s", s_password);
    s_failures = 0;
    s_reconnect = false;
    s_connect_pending = false;
    s_retry_at_us = 0;
    const os_wifi_state_t prev = s_state;
    s_state = OS_WIFI_CONNECTING;
    s_connecting = true;
    wifi_unlock();

    /* Switching networks: leave the old one first (its ASSOC_LEAVE event is ignored below) */
    if (prev == OS_WIFI_CONNECTED || prev == OS_WIFI_CONNECTING) {
        esp_wifi_disconnect();
    }
    const esp_err_t err = radio_connect(ssid, use_pass);
    if (err == ESP_ERR_WIFI_STATE) {
        /* Still leaving the old network or scanning: the task tries again shortly */
        wifi_lock();
        s_connect_pending = true;
        wifi_unlock();
        if (prev != OS_WIFI_CONNECTING) {
            publish_state(OS_WIFI_CONNECTING);
        }
        return;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "connect to %s failed: %s", ssid, esp_err_to_name(err));
        wifi_lock();
        s_state = OS_WIFI_FAILED;
        s_connecting = false;
        s_ip[0] = 0;
        s_rssi = 0;
        wifi_unlock();
        publish_state(OS_WIFI_FAILED);
        return;
    }
    ESP_LOGI(TAG, "connecting to %s", ssid);
    if (prev != OS_WIFI_CONNECTING) {
        publish_state(OS_WIFI_CONNECTING);
    }
}

/* The link of the current network went away: retry every RETRY_INTERVAL_US if it is saved */
static void schedule_retry(void)
{
    wifi_lock();
    s_retry_at_us = esp_timer_get_time() + RETRY_INTERVAL_US;
    wifi_unlock();
}

/* The scan did not produce results: report the previous ones so a waiting UI is not stuck */
static void publish_current_scan(void)
{
    wifi_lock();
    const size_t n = s_scan_count;
    wifi_unlock();
    publish_scan_done(n);
}

static void handle_scan_done(const wifi_event_sta_scan_done_t *ev)
{
    if (!ev || ev->status != 0) {
        ESP_LOGW(TAG, "scan failed");
        esp_wifi_clear_ap_list();
        publish_current_scan();
        return;
    }
    uint16_t num = ev->number;
    if (num > SCAN_FETCH_MAX) {
        num = SCAN_FETCH_MAX;
    }
    if (!num) {
        wifi_lock();
        s_scan_count = 0;
        wifi_unlock();
        publish_scan_done(0);
        return;
    }
    wifi_ap_record_t *recs = malloc((size_t)num * sizeof(*recs));
    if (!recs) {
        ESP_LOGW(TAG, "scan: out of memory");
        esp_wifi_clear_ap_list();
        publish_current_scan();
        return;
    }
    uint16_t got = num;
    const esp_err_t err = esp_wifi_scan_get_ap_records(&got, recs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan results unavailable: %s", esp_err_to_name(err));
        free(recs);
        publish_current_scan();
        return;
    }

    /* Records come strongest first; keep one entry per SSID and drop hidden networks */
    os_wifi_ap_t *out = s_scan_build;
    size_t n = 0;
    for (uint16_t i = 0; i < got && n < MAX_SCAN; i++) {
        char name[WIFI_SSID_LEN + 1];
        const size_t len = strnlen((const char *)recs[i].ssid, WIFI_SSID_LEN);
        if (!len) {
            continue;
        }
        memcpy(name, recs[i].ssid, len);
        name[len] = 0;
        bool dup = false;
        for (size_t j = 0; j < n; j++) {
            if (!strcmp(out[j].ssid, name)) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        snprintf(out[n].ssid, sizeof(out[n].ssid), "%s", name);
        out[n].rssi = recs[i].rssi;
        out[n].secure = recs[i].authmode != WIFI_AUTH_OPEN;
        out[n].saved = false;
        n++;
    }
    free(recs);

    /* Strongest first (the driver already sorts, but the order must hold after dedupe) */
    for (size_t i = 1; i < n; i++) {
        const os_wifi_ap_t tmp = out[i];
        size_t j = i;
        while (j > 0 && out[j - 1].rssi < tmp.rssi) {
            out[j] = out[j - 1];
            j--;
        }
        out[j] = tmp;
    }

    wifi_lock();
    memcpy(s_scan, out, n * sizeof(out[0]));
    s_scan_count = n;
    for (size_t i = 0; i < n; i++) {
        s_scan[i].saved = cred_saved_locked(s_scan[i].ssid);
    }
    wifi_unlock();
    ESP_LOGI(TAG, "scan: %u network(s)", (unsigned)n);
    publish_scan_done(n);
}

static void handle_disconnected(const wifi_event_sta_disconnected_t *ev)
{
    const uint8_t reason = ev ? ev->reason : 0;
    bool publish = false;
    bool retry = false;
    bool log_retry = false;
    bool failed = false;
    os_wifi_state_t state = OS_WIFI_OFF;

    wifi_lock();
    s_connecting = false;
    s_rssi = 0;
    s_ip[0] = 0;
    if (!s_enabled) {
        wifi_unlock();
        return;
    }
    if (s_sleep_paused) {
        /* The sleep policy dropped the link on purpose (or a window attempt failed): stay off
         * until the next sync window, no auto-reconnect in between */
        const bool publish = s_state != OS_WIFI_DISCONNECTED;
        s_state = OS_WIFI_DISCONNECTED;
        s_failures = 0;
        s_reconnect = false;
        s_retry_at_us = 0;
        wifi_unlock();
        if (publish) {
            publish_state(OS_WIFI_DISCONNECTED);
        }
        return;
    }
    if (s_state == OS_WIFI_CONNECTING && reason == WIFI_REASON_ASSOC_LEAVE) {
        /* The station left the old access point to start this attempt */
        wifi_unlock();
        return;
    }
    if (s_state == OS_WIFI_CONNECTING) {
        if (s_failures < CONNECT_RETRIES) {
            s_failures++;
            s_reconnect = true;
            log_retry = true;
        } else {
            s_failures = 0;
            s_state = OS_WIFI_FAILED;
            state = OS_WIFI_FAILED;
            publish = true;
            failed = true;
        }
    } else if (s_state != OS_WIFI_FAILED) {
        /* A working connection went away, or a background retry failed */
        publish = s_state != OS_WIFI_DISCONNECTED;
        s_state = OS_WIFI_DISCONNECTED;
        state = OS_WIFI_DISCONNECTED;
        if (s_ssid[0] && cred_saved_locked(s_ssid)) {
            s_retry_at_us = esp_timer_get_time() + RETRY_INTERVAL_US;
            retry = true;
        }
    }
    wifi_unlock();

    if (failed) {
        ESP_LOGW(TAG, "connect failed (reason %u): giving up", reason);
    } else if (log_retry) {
        ESP_LOGW(TAG, "connect failed (reason %u), retrying", reason);
    } else if (retry) {
        ESP_LOGW(TAG, "disconnected (reason %u), will retry", reason);
    }
    if (publish) {
        publish_state(state);
    }
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    switch (id) {
    case WIFI_EVENT_STA_START:
        wifi_lock();
        s_started = true;
        wifi_unlock();
        break;
    case WIFI_EVENT_STA_DISCONNECTED:
        handle_disconnected(data);
        break;
    case WIFI_EVENT_SCAN_DONE:
        handle_scan_done(data);
        break;
    default:
        break;
    }
}

static void ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id != IP_EVENT_STA_GOT_IP || !data) {
        return;
    }
    const ip_event_got_ip_t *ev = data;
    char ip[16];
    esp_ip4addr_ntoa(&ev->ip_info.ip, ip, sizeof(ip));
    int8_t rssi = 0;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        rssi = ap.rssi;
    }

    char ssid[WIFI_SSID_LEN + 1];
    wifi_lock();
    const bool changed = s_state != OS_WIFI_CONNECTED;
    s_state = OS_WIFI_CONNECTED;
    s_connecting = false;
    snprintf(s_ip, sizeof(s_ip), "%s", ip);
    s_rssi = rssi;
    s_failures = 0;
    s_reconnect = false;
    s_retry_at_us = 0;
    s_save_pending = true;
    s_sntp_pending = true;
    snprintf(ssid, sizeof(ssid), "%s", s_ssid);
    wifi_unlock();

    ESP_LOGI(TAG, "connected to %s: %s (%d dBm)", ssid, ip, rssi);
    if (changed) {
        publish_state(OS_WIFI_CONNECTED);
    }
}

/* ---- task ---- */

static void cmd_enable(bool on)
{
    if (!on) {
        bool changed;
        wifi_lock();
        s_enabled = false;
        s_reconnect = false;
        s_connect_pending = false;
        s_connecting = false;
        s_retry_at_us = 0;
        s_sleep_paused = false;
        s_sync_at_us = 0;
        s_window_until_us = 0;
        s_scan_pending = false;
        s_ip[0] = 0;
        s_rssi = 0;
        changed = s_state != OS_WIFI_OFF;
        s_state = OS_WIFI_OFF;
        wifi_unlock();
        if (changed) {
            publish_state(OS_WIFI_OFF);
        }
        if (s_started) {
            esp_wifi_disconnect();
            const esp_err_t err = esp_wifi_stop();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "stop failed: %s", esp_err_to_name(err));
            }
            s_started = false;
        }
        ESP_LOGI(TAG, "off");
        return;
    }

    wifi_lock();
    const bool already = s_enabled;
    s_enabled = true;
    wifi_unlock();
    if (!s_started) {
        const esp_err_t err = esp_wifi_start();
        if (err != ESP_OK && err != ESP_ERR_WIFI_STATE) {
            ESP_LOGW(TAG, "start failed: %s", esp_err_to_name(err));
            wifi_lock();
            const bool changed = s_state != OS_WIFI_OFF;
            s_state = OS_WIFI_OFF;
            wifi_unlock();
            if (changed) {
                publish_state(OS_WIFI_OFF);
            }
            return;
        }
        s_started = true;
        if (s_low_power) {
            (void)esp_wifi_set_ps(WIFI_PS_MAX_MODEM);   /* asleep while the radio was off */
        }
    }
    bool busy;
    wifi_lock();
    busy = s_state == OS_WIFI_CONNECTED || s_state == OS_WIFI_CONNECTING;
    wifi_unlock();
    if (already && busy) {
        return;
    }

    wifi_cred_t net = { 0 };
    bool have = false;
    bool publish = false;
    wifi_lock();
    if (s_saved_count) {
        net = s_saved[0];
        have = true;
    } else {
        publish = s_state != OS_WIFI_DISCONNECTED;
        s_state = OS_WIFI_DISCONNECTED;
    }
    wifi_unlock();
    if (have) {
        connect_now(net.ssid, net.pass);
    } else if (publish) {
        publish_state(OS_WIFI_DISCONNECTED);
    }
}

/* Deep modem sleep: the station stays associated and wakes per DTIM, so requests still work with
 * a longer round trip. Applied at once when the radio runs, and again after esp_wifi_start(). */
static void cmd_low_power(bool on)
{
    s_low_power = on;
    if (!s_started) {
        return;             /* applied when the radio starts */
    }
    const wifi_ps_type_t ps = on ? WIFI_PS_MAX_MODEM : WIFI_PS_MIN_MODEM;
    const esp_err_t err = esp_wifi_set_ps(ps);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "power save %s: %s", on ? "max modem" : "min modem", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "power save %s modem (the station stays connected)", on ? "max" : "min");
}

/* The sleep policy, on the wifi task: the modem power save as before, then with
 * OS_SETTING_WIFI_SLEEP=0 the station is dropped while the screen sleeps and reconnects only in
 * short sync windows (wifi_tick). With the setting on, the station stays connected. */
static void cmd_sleep(bool on)
{
    cmd_low_power(on);

    const int64_t now = esp_timer_get_time();
    if (!on) {
        /* Awake: the link comes back at once if the sleep policy had dropped it */
        wifi_lock();
        const bool paused = s_sleep_paused;
        const bool linked = s_state == OS_WIFI_CONNECTED || s_state == OS_WIFI_CONNECTING;
        wifi_cred_t net = { 0 };
        s_sleep_paused = false;
        s_window_until_us = 0;
        s_sync_at_us = 0;
        if (paused && !linked && s_saved_count) {
            net = s_saved[0];
        }
        wifi_unlock();
        if (net.ssid[0]) {
            ESP_LOGI(TAG, "awake: reconnecting");
            connect_now(net.ssid, net.pass);
        }
        return;
    }

    if (os_setting_get(OS_SETTING_WIFI_SLEEP, 0) != 0) {
        ESP_LOGI(TAG, "asleep: radio stays up (wifi_sleep=1)");
        return;
    }

    bool connected;
    int64_t period_us;
    wifi_lock();
    connected = s_started && s_state == OS_WIFI_CONNECTED;
    period_us = s_period_us;
    wifi_unlock();
    if (!connected || ota_state() == OS_OTA_DOWNLOADING) {
        return;             /* nothing to drop, or a download must keep the radio */
    }
    /* Set the pause state before the disconnect: its event may arrive first */
    wifi_lock();
    s_sleep_paused = true;
    s_sync_at_us = now + period_us;
    s_window_until_us = 0;
    s_reconnect = false;
    s_connect_pending = false;
    s_retry_at_us = 0;
    wifi_unlock();
    esp_wifi_disconnect();
    ESP_LOGI(TAG, "asleep: radio off, next sync in %d s", (int)(period_us / 1000000));
}

static void cmd_scan(void)
{
    bool go;
    bool busy;
    wifi_lock();
    go = s_available && s_enabled && s_started;
    busy = s_connecting || s_state == OS_WIFI_CONNECTING;
    if (go && busy) {
        s_scan_pending = true;
    }
    wifi_unlock();
    if (!go) {
        if (os_setting_get(OS_SETTING_WIFI, 0)) {
            wifi_lock();
            s_scan_pending = true;
            wifi_unlock();
        }
        return;
    }
    if (busy) {
        return;
    }
    const esp_err_t err = esp_wifi_scan_start(NULL, false);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "scan started");
    } else if (err == ESP_ERR_WIFI_STATE) {
        /* The station is still connecting: try again once it settles */
        wifi_lock();
        s_scan_pending = true;
        wifi_unlock();
    } else {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
        publish_current_scan();
    }
}

static void cmd_forget(const char *ssid)
{
    bool removed;
    bool publish = false;
    bool disconnect = false;
    wifi_lock();
    removed = cred_forget_locked(ssid);
    if (removed && s_ssid[0] && !strcmp(s_ssid, ssid)) {
        s_retry_at_us = 0;
        s_ip[0] = 0;
        s_rssi = 0;
        if (s_state == OS_WIFI_CONNECTED || s_state == OS_WIFI_CONNECTING) {
            s_state = OS_WIFI_DISCONNECTED;
            publish = true;
        }
        disconnect = s_started;
    }
    wifi_unlock();
    if (!removed) {
        return;
    }
    saved_store();
    ESP_LOGI(TAG, "forgot %s", ssid);
    if (publish) {
        publish_state(OS_WIFI_DISCONNECTED);
    }
    if (disconnect) {
        esp_wifi_disconnect();
    }
}

static void sntp_sync_cb(struct timeval *tv)
{
    (void)tv;
    __atomic_store_n(&s_time_synced, true, __ATOMIC_RELEASE);
}

static void sntp_start(void)
{
    if (s_sntp_started) {
        return;
    }
    /* One attempt: a missing SNTP (or no network) must not turn into a retry loop */
    s_sntp_started = true;
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    cfg.start = false;
    cfg.wait_for_sync = false;
    cfg.sync_cb = sntp_sync_cb;
    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err == ESP_OK) {
        err = esp_netif_sntp_start();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SNTP unavailable: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "SNTP started");
    }
}

/* Sync windows of the sleep policy: while the screen sleeps with the radio off, open a window
 * every s_period_us, reconnect to the most recent saved network inside it, then drop the link
 * again. A download (OTA) must never be cut: windows are not opened and closed mid-download. */
static void sleep_tick(int64_t now)
{
    bool open = false;
    bool close = false;
    bool disconnect = false;
    wifi_cred_t net = { 0 };
    int64_t period_us;
    int64_t window_us;

    wifi_lock();
    period_us = s_period_us;
    window_us = s_window_us;
    if (s_sleep_paused && !s_window_until_us && now >= s_sync_at_us) {
        if (ota_state() != OS_OTA_DOWNLOADING) {
            if (s_saved_count) {
                s_window_until_us = now + window_us;
                net = s_saved[0];
                open = true;
            } else {
                s_sync_at_us = now + period_us;     /* nothing to sync, just move the deadline */
            }
        }
    } else if (s_window_until_us && now >= s_window_until_us) {
        if (ota_state() != OS_OTA_DOWNLOADING) {
            close = true;
            disconnect = s_state == OS_WIFI_CONNECTED || s_state == OS_WIFI_CONNECTING;
            s_window_until_us = 0;
            s_sync_at_us = now + period_us;
        }
    }
    wifi_unlock();

    if (open) {
        bool linked;
        wifi_lock();
        linked = s_state == OS_WIFI_CONNECTED || s_state == OS_WIFI_CONNECTING;
        wifi_unlock();
        ESP_LOGI(TAG, "sync window open");
        if (!linked) {
            connect_now(net.ssid, net.pass);
        }
    }
    if (close) {
        ESP_LOGI(TAG, "sync window closed");
        net_window_closed();            /* in-flight requests: OS_NET_ERR_WINDOW */
        if (disconnect) {
            esp_wifi_disconnect();
        }
    }
}

static void wifi_tick(void)
{
    const int64_t now = esp_timer_get_time();
    bool reconnect = false;
    bool retry = false;
    bool save = false;
    bool sntp = false;
    bool cfg_retry = false;
    char ssid[WIFI_SSID_LEN + 1] = "";
    char pass[WIFI_PASS_LEN + 1] = "";

    wifi_lock();
    if (s_enabled && s_started) {
        if (s_reconnect) {
            s_reconnect = false;
            reconnect = s_state == OS_WIFI_CONNECTING;
        }
        if (s_connect_pending) {
            s_connect_pending = false;
            if (s_state == OS_WIFI_CONNECTING) {
                cfg_retry = true;
                snprintf(ssid, sizeof(ssid), "%s", s_ssid);
                snprintf(pass, sizeof(pass), "%s", s_password);
            }
        }
        if (s_retry_at_us && now >= s_retry_at_us) {
            s_retry_at_us = 0;
            retry = true;
        }
    }
    if (s_save_pending) {
        s_save_pending = false;
        save = true;
        snprintf(ssid, sizeof(ssid), "%s", s_ssid);
        snprintf(pass, sizeof(pass), "%s", s_password);
    }
    if (s_sntp_pending) {
        s_sntp_pending = false;
        sntp = !s_sntp_started;
    }
    wifi_unlock();

    if (save && ssid[0]) {
        bool need;
        wifi_lock();
        /* Reconnecting to the most recent network must not rewrite flash every time */
        need = !(s_saved_count && !strcmp(s_saved[0].ssid, ssid) && !strcmp(s_saved[0].pass, pass));
        if (need) {
            cred_save_locked(ssid, pass);
            for (size_t i = 0; i < s_scan_count; i++) {
                s_scan[i].saved = cred_saved_locked(s_scan[i].ssid);
            }
        }
        wifi_unlock();
        if (need) {
            saved_store();
            ESP_LOGI(TAG, "saved network %s", ssid);
        }
    }

    if (cfg_retry && ssid[0]) {
        wifi_lock();
        s_connecting = true;
        wifi_unlock();
        const esp_err_t err = radio_connect(ssid, pass);
        if (err == ESP_ERR_WIFI_STATE) {
            wifi_lock();
            s_connect_pending = true;
            wifi_unlock();
        } else if (err != ESP_OK) {
            ESP_LOGW(TAG, "connect to %s failed: %s", ssid, esp_err_to_name(err));
            wifi_lock();
            s_state = OS_WIFI_FAILED;
            s_connecting = false;
            s_ip[0] = 0;
            s_rssi = 0;
            wifi_unlock();
            publish_state(OS_WIFI_FAILED);
        }
    }

    if (reconnect) {
        wifi_lock();
        s_connecting = true;
        wifi_unlock();
        const esp_err_t err = esp_wifi_connect();
        if (err == ESP_ERR_WIFI_STATE) {
            /* Busy (scanning): apply the config and connect again shortly */
            wifi_lock();
            s_connect_pending = true;
            wifi_unlock();
        } else if (err != ESP_OK) {
            ESP_LOGW(TAG, "retry failed: %s", esp_err_to_name(err));
            wifi_lock();
            s_state = OS_WIFI_FAILED;
            s_connecting = false;
            wifi_unlock();
            publish_state(OS_WIFI_FAILED);
        }
    }

    if (retry) {
        bool ok;
        wifi_lock();
        ok = s_state == OS_WIFI_DISCONNECTED && s_ssid[0] && cred_saved_locked(s_ssid);
        if (ok) {
            s_connecting = true;
        }
        wifi_unlock();
        if (ok) {
            const esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "reconnect failed: %s", esp_err_to_name(err));
                wifi_lock();
                s_connecting = false;
                wifi_unlock();
                schedule_retry();
            }
        }
    }

    bool scan;
    wifi_lock();
    scan = s_scan_pending && s_enabled && s_started && !s_connecting && s_state != OS_WIFI_CONNECTING;
    wifi_unlock();
    if (scan) {
        const esp_err_t err = esp_wifi_scan_start(NULL, false);
        if (err == ESP_OK) {
            wifi_lock();
            s_scan_pending = false;
            wifi_unlock();
            ESP_LOGI(TAG, "scan started");
        } else if (err != ESP_ERR_WIFI_STATE) {
            wifi_lock();
            s_scan_pending = false;
            wifi_unlock();
            ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
            publish_current_scan();
        }
    }

    if (sntp) {
        sntp_start();
    }

    if (!s_time_set && __atomic_load_n(&s_time_synced, __ATOMIC_ACQUIRE)) {
        s_time_set = true;
        clock_set(time(NULL));
        ESP_LOGI(TAG, "time from SNTP");
    }

    sleep_tick(now);
}

static void wifi_task(void *arg)
{
    (void)arg;
    for (;;) {
        wifi_cmd_t cmd;
        if (xQueueReceive(s_queue, &cmd, pdMS_TO_TICKS(TASK_TICK_MS)) == pdTRUE) {
            switch (cmd.type) {
            case CMD_ENABLE:
                cmd_enable(cmd.on);
                break;
            case CMD_CONNECT:
                connect_now(cmd.ssid, cmd.pass);
                break;
            case CMD_SCAN:
                cmd_scan();
                break;
            case CMD_FORGET:
                cmd_forget(cmd.ssid);
                break;
            case CMD_SLEEP:
                cmd_sleep(cmd.on);
                break;
            }
        }
        wifi_tick();
    }
}

/* ---- start (shell, once, after NVS is up) ---- */

bool radio_present(void)
{
    /* A real chip has its MAC burnt into eFuse; the emulator reads zeros and has no radio (the
     * driver would hang in RF calibration) */
    uint8_t mac[6] = { 0 };
    if (esp_efuse_mac_get_default(mac) != ESP_OK) {
        return false;
    }
    return mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5];
}

void wifi_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(CMD_DEPTH, sizeof(wifi_cmd_t));
    if (!s_lock || !s_queue) {
        ESP_LOGW(TAG, "Wi-Fi unavailable: no memory");
        return;
    }
    if (!radio_present()) {
        ESP_LOGW(TAG, "Wi-Fi unavailable: no radio (emulator)");
        return;
    }

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Wi-Fi unavailable: netif: %s", esp_err_to_name(err));
        return;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Wi-Fi unavailable: event loop: %s", esp_err_to_name(err));
        return;
    }
    if (!esp_netif_create_default_wifi_sta()) {
        ESP_LOGW(TAG, "Wi-Fi unavailable: no station netif");
        return;
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        /* No radio (the emulator) or no memory: stay OFF, the rest of the system boots */
        ESP_LOGW(TAG, "Wi-Fi unavailable: %s", esp_err_to_name(err));
        return;
    }
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_mode(WIFI_MODE_STA);

    uint8_t mac[6] = { 0 };
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
        snprintf(s_mac, sizeof(s_mac), "%02x:%02x:%02x:%02x:%02x:%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }

    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_event, NULL, NULL);

    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &s_nvs) == ESP_OK) {
        s_nvs_ok = true;
        saved_load();
    } else {
        ESP_LOGW(TAG, "no NVS namespace, saved networks disabled");
    }

    if (xTaskCreate(wifi_task, "wifi", 4096, NULL, 3, NULL) != pdPASS) {
        ESP_LOGW(TAG, "Wi-Fi unavailable: no task");
        return;
    }
    s_available = true;
    ESP_LOGI(TAG, "station %s", s_mac);

    if (os_setting_get(OS_SETTING_WIFI, 0)) {
        const wifi_cmd_t cmd = { .type = CMD_ENABLE, .on = true };
        xQueueSend(s_queue, &cmd, 0);
    }
}

/* ---- public API ---- */

void wifi_set_enabled(bool on)
{
    if (!s_available || !s_queue) {
        return;
    }
    const wifi_cmd_t cmd = { .type = CMD_ENABLE, .on = on };
    if (xQueueSend(s_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full");
    }
}

/* The power saver: deep modem sleep while asleep, min modem sleep (the IDF default) awake, plus
 * the sleep policy (with OS_SETTING_WIFI_SLEEP=0 the radio is off between sync windows). All of it
 * runs on the wifi task: this only queues the command. */
void wifi_set_low_power(bool on)
{
    if (!s_available || !s_queue) {
        return;
    }
    const wifi_cmd_t cmd = { .type = CMD_SLEEP, .on = on };
    if (xQueueSend(s_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full");
    }
}

/* Console ("wifi period/window <seconds>"): override the sleep-policy timing for tests */
bool wifi_set_sleep_timing(bool window, int seconds)
{
    if (seconds < 1) {
        return false;
    }
    if (s_lock) {
        wifi_lock();
    }
    if (window) {
        s_window_us = (int64_t)seconds * 1000000;
    } else {
        s_period_us = (int64_t)seconds * 1000000;
    }
    if (s_lock) {
        wifi_unlock();
    }
    return true;
}

/* The background network budget (os_net_window): ms_left = -1 while the station is not held to
 * windows (screen awake, or wifi_sleep = 1), otherwise the rest of the open window or the time
 * until the next one. Times from the sleep policy are esp_timer_get_time(). */
void wifi_window_state(bool *open, int *ms_left, int *ms_next)
{
    bool is_open = false;
    int left = 0;
    int next = 0;
    if (!s_lock) {
        if (open) {
            *open = false;
        }
        if (ms_left) {
            *ms_left = 0;
        }
        if (ms_next) {
            *ms_next = 0;
        }
        return;
    }
    const int64_t now = esp_timer_get_time();
    wifi_lock();
    if (!s_sleep_paused) {
        is_open = true;
        left = -1;
    } else if (s_window_until_us) {
        const int64_t rest = (s_window_until_us - now) / 1000;
        is_open = true;
        left = rest > 0 ? (int)rest : 0;
    } else if (s_sync_at_us) {
        const int64_t wait = (s_sync_at_us - now) / 1000;
        next = wait > 0 ? (int)wait : 0;
    }
    wifi_unlock();
    if (open) {
        *open = is_open;
    }
    if (ms_left) {
        *ms_left = left;
    }
    if (ms_next) {
        *ms_next = next;
    }
}

/* "power stats": the PS mode in effect, "off" when the radio is not running */
const char *wifi_ps_name(void)
{
    wifi_ps_type_t ps;
    if (!s_available || !s_started || esp_wifi_get_ps(&ps) != ESP_OK) {
        return "off";
    }
    return ps == WIFI_PS_MAX_MODEM ? "max" : ps == WIFI_PS_NONE ? "none" : "min";
}

void os_wifi_scan(void)
{
    if (!s_available || !s_queue) {
        return;
    }
    bool on;
    wifi_lock();
    on = s_enabled;
    wifi_unlock();
    /* The enable command may still be on its way from the shell */
    if (!on && !os_setting_get(OS_SETTING_WIFI, 0)) {
        return;
    }
    const wifi_cmd_t cmd = { .type = CMD_SCAN };
    if (xQueueSend(s_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full");
    }
}

size_t os_wifi_scan_results(os_wifi_ap_t *out, size_t max)
{
    if (!out || !max || !s_lock) {
        return 0;
    }
    wifi_lock();
    const size_t n = s_scan_count < max ? s_scan_count : max;
    memcpy(out, s_scan, n * sizeof(out[0]));
    wifi_unlock();
    return n;
}

esp_err_t os_wifi_connect(const char *ssid, const char *password)
{
    if (!ssid || !ssid[0] || strlen(ssid) > WIFI_SSID_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    if (password && strlen(password) > WIFI_PASS_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_available || !s_queue || !s_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    bool on;
    wifi_lock();
    on = s_enabled;
    wifi_unlock();
    if (!on) {
        return ESP_ERR_INVALID_STATE;
    }
    wifi_cmd_t cmd = { .type = CMD_CONNECT };
    strncpy(cmd.ssid, ssid, WIFI_SSID_LEN);
    if (password) {
        strncpy(cmd.pass, password, WIFI_PASS_LEN);
    }
    return xQueueSend(s_queue, &cmd, 0) == pdTRUE ? ESP_OK : ESP_ERR_NO_MEM;
}

void os_wifi_forget(const char *ssid)
{
    if (!ssid || !ssid[0] || strlen(ssid) > WIFI_SSID_LEN) {
        return;
    }
    if (!s_available || !s_queue) {
        return;
    }
    wifi_cmd_t cmd = { .type = CMD_FORGET };
    strncpy(cmd.ssid, ssid, WIFI_SSID_LEN);
    if (xQueueSend(s_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full");
    }
}

void os_wifi_get_status(os_wifi_status_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->state = OS_WIFI_OFF;
    if (!s_lock) {
        return;
    }
    wifi_lock();
    out->state = s_state;
    snprintf(out->ssid, sizeof(out->ssid), "%s", s_ssid);
    out->rssi = s_state == OS_WIFI_CONNECTED ? s_rssi : 0;
    snprintf(out->ip, sizeof(out->ip), "%s", s_ip);
    snprintf(out->mac, sizeof(out->mac), "%s", s_mac);
    wifi_unlock();
}

int os_wifi_bars(int rssi)
{
    return rssi >= -60 ? 3 : rssi >= -70 ? 2 : rssi >= -80 ? 1 : 0;
}
