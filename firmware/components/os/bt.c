/*
 * Bluetooth LE service: the radio follows OS_SETTING_BT. NimBLE runs in the observer role only:
 * a scan collects nearby advertisers (address, name, signal) for the Bluetooth screen; nothing
 * connects or advertises. Turning Bluetooth off stops the scan and deinitialises the port, so the
 * controller stops and the radio goes quiet.
 *
 * The radio work runs on the service task (nimble_port_init/stop may block): the public functions
 * only queue commands or read the cached table, so they are safe to call from the UI task. The
 * NimBLE host task delivers advertising reports; the device table and the own address are
 * protected by a mutex.
 *
 * There is no radio in the emulator: nimble_port_init fails there. The service then logs a
 * warning and stays unavailable (off, no results, empty address) without blocking the boot.
 */
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "os_internal.h"

#define BT_MAX_DEVICES     48
#define BT_MIN_INTERNAL    (48 * 1024)     /* free internal RAM needed to start the controller */
#define BT_SCAN_MAX_S      60
#define BT_QUEUE_DEPTH     8
#define BT_TASK_STACK      3072
#define BT_TASK_PRIO       4
#define BT_TASK_CORE       0
#define BT_SYNC_TIMEOUT_MS 2000
#define BT_SCAN_ITVL       0x60    /* 60 ms: scan interval, 0.625 ms units */
#define BT_SCAN_WINDOW     0x30    /* 30 ms: scan window */

typedef enum { BT_CMD_ENABLE, BT_CMD_DISABLE, BT_CMD_SCAN } bt_cmd_t;

typedef struct {
    bt_cmd_t cmd;
    int seconds;
} bt_msg_t;

/* The public device plus what we know about the name: a complete name beats a shortened one */
typedef struct {
    os_bt_device_t dev;
    bool name_complete;
} bt_entry_t;

static const char *TAG = "os.bt";

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_lock;        /* the table, the scan state and the address */
static SemaphoreHandle_t s_sync_sem;    /* the host finished starting (given by the host task) */
static EXT_RAM_BSS_ATTR bt_entry_t s_devs[BT_MAX_DEVICES];
static EXT_RAM_BSS_ATTR os_bt_device_t s_sorted[BT_MAX_DEVICES];
static size_t s_count;
static char s_addr[18];                 /* "AA:BB:CC:DD:EE:FF", "" when off */
static uint8_t s_own_addr_type;
static volatile bool s_enabled;         /* the setting; read by os_bt_scan */
static bool s_inited;                   /* nimble_port_init succeeded */
static volatile bool s_synced;          /* the host is up and has an address */
static bool s_scanning;
static bool s_stopping;                 /* turning off: a completion is not published */

static void bt_publish_done(size_t count)
{
    os_event_t ev = { .id = OS_EVT_BT_SCAN_DONE, .value = (int32_t)count };
    os_publish(&ev);
}

static void bt_format_addr(const uint8_t addr[6], char out[18])
{
    /* NimBLE keeps the address little-endian; people read it most significant byte first */
    static const char hex[] = "0123456789ABCDEF";
    char *p = out;
    for (int i = 5; i >= 0; i--) {
        *p++ = hex[addr[i] >> 4];
        *p++ = hex[addr[i] & 0x0F];
        if (i > 0) {
            *p++ = ':';
        }
    }
    *p = '\0';
}

/* Device slot for an advertising report: the existing one, a free one, or the weakest one when
 * the table is full and the new device is stronger. NULL when the report is not worth keeping;
 * the caller holds s_lock. */
static bt_entry_t *bt_slot(const uint8_t addr[6], int8_t rssi)
{
    for (size_t i = 0; i < s_count; i++) {
        if (memcmp(s_devs[i].dev.addr, addr, 6) == 0) {
            return &s_devs[i];
        }
    }
    if (s_count < BT_MAX_DEVICES) {
        bt_entry_t *e = &s_devs[s_count++];
        memset(e, 0, sizeof(*e));
        memcpy(e->dev.addr, addr, 6);
        return e;
    }
    size_t weakest = 0;
    for (size_t i = 1; i < BT_MAX_DEVICES; i++) {
        if (s_devs[i].dev.rssi < s_devs[weakest].dev.rssi) {
            weakest = i;
        }
    }
    if (rssi <= s_devs[weakest].dev.rssi) {
        return NULL;
    }
    bt_entry_t *e = &s_devs[weakest];
    memset(e, 0, sizeof(*e));
    memcpy(e->dev.addr, addr, 6);
    return e;
}

static void bt_on_adv(const struct ble_gap_disc_desc *disc)
{
    struct ble_hs_adv_fields fields;
    int rc = ble_hs_adv_parse_fields(&fields, disc->data, disc->length_data);
    if (rc != 0) {
        return;     /* malformed advertising data: nothing useful in this report */
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bt_entry_t *e = bt_slot(disc->addr.val, disc->rssi);
    if (e != NULL) {
        e->dev.rssi = disc->rssi;
        if (fields.name != NULL && fields.name_len > 0 &&
            (e->dev.name[0] == '\0' || fields.name_is_complete || !e->name_complete)) {
            size_t len = fields.name_len;
            if (len > sizeof(e->dev.name) - 1) {
                len = sizeof(e->dev.name) - 1;
            }
            memcpy(e->dev.name, fields.name, len);
            e->dev.name[len] = '\0';
            e->name_complete = fields.name_is_complete;
        }
    }
    xSemaphoreGive(s_lock);
}

static void bt_on_disc_complete(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_scanning = false;
    const bool stopping = s_stopping;
    const size_t count = s_count;
    xSemaphoreGive(s_lock);

    if (!stopping) {
        bt_publish_done(count);
    }
}

static int bt_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_DISC:
        bt_on_adv(&event->disc);
        return 0;
    case BLE_GAP_EVENT_DISC_COMPLETE:
        bt_on_disc_complete();
        return 0;
    default:
        return 0;
    }
}

/* The host is up: it has an identity address and can scan (NimBLE host task). */
static void bt_on_sync(void)
{
    uint8_t addr[6];
    uint8_t own_addr_type = BLE_OWN_ADDR_PUBLIC;
    char text[18] = "";

    /* Make sure an identity address exists (public preferred); the scan requests use it */
    int rc = ble_hs_util_ensure_addr(0);
    if (rc == 0) {
        rc = ble_hs_id_infer_auto(0, &own_addr_type);
    }
    if (rc != 0) {
        ESP_LOGW(TAG, "no usable own address type (%d)", rc);
    }

    int arc = ble_hs_id_copy_addr(BLE_ADDR_PUBLIC, addr, NULL);
    if (arc != 0) {
        arc = ble_hs_id_copy_addr(BLE_ADDR_RANDOM, addr, NULL);
    }
    if (arc == 0) {
        bt_format_addr(addr, text);
    } else {
        ESP_LOGW(TAG, "no Bluetooth address (%d)", arc);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(s_addr, text, sizeof(text));
    s_own_addr_type = own_addr_type;
    s_synced = true;
    xSemaphoreGive(s_lock);
    xSemaphoreGive(s_sync_sem);
}

static void bt_on_reset(int reason)
{
    ESP_LOGW(TAG, "host reset (%d)", reason);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_synced = false;
    s_scanning = false;
    s_addr[0] = '\0';
    xSemaphoreGive(s_lock);
}

static void bt_host_task(void *arg)
{
    (void)arg;
    nimble_port_run();              /* returns once nimble_port_stop() was called */
    nimble_port_freertos_deinit();
}

/* Service task: bring the host up. False when there is no radio (emulator) or no memory. */
static bool bt_host_start(void)
{
    if (s_inited) {
        return true;
    }
    /* The controller takes ~36 KB of internal RAM and asserts (reboots) instead of failing when
     * it runs out: start it only with room to spare */
    const size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (free_internal < BT_MIN_INTERNAL) {
        ESP_LOGW(TAG, "Bluetooth not started: %u bytes of internal RAM free, %u needed", (unsigned)free_internal,
                 (unsigned)BT_MIN_INTERNAL);
        return false;
    }
    xSemaphoreTake(s_sync_sem, 0);  /* drop a sync left over from the previous host */
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Bluetooth unavailable (%s)", esp_err_to_name(err));
        return false;
    }
    ble_hs_cfg.reset_cb = bt_on_reset;
    ble_hs_cfg.sync_cb = bt_on_sync;
    s_inited = true;
    nimble_port_freertos_init(bt_host_task);
    ESP_LOGI(TAG, "host started");
    return true;
}

/* Service task: stop the scan and the host so the controller and the radio are off. */
static void bt_host_stop(void)
{
    if (!s_inited) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_stopping = true;
    const bool scanning = s_scanning;
    xSemaphoreGive(s_lock);

    if (scanning) {
        ble_gap_disc_cancel();
    }
    nimble_port_stop();
    nimble_port_deinit();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_inited = false;
    s_synced = false;
    s_scanning = false;
    s_stopping = false;
    s_count = 0;
    s_addr[0] = '\0';
    xSemaphoreGive(s_lock);
}

/* Service task: wait for the host to sync after an init just happened. */
static bool bt_wait_synced(void)
{
    if (s_synced) {
        return true;
    }
    if (!s_inited) {
        return false;
    }
    if (xSemaphoreTake(s_sync_sem, pdMS_TO_TICKS(BT_SYNC_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "host did not start");
        return false;
    }
    return s_synced;
}

/* Service task: start an active scan (scan responses carry the names). */
static void bt_scan_start(int seconds)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_scanning) {
        xSemaphoreGive(s_lock);     /* let the running scan finish; its result is on the way */
        return;
    }
    s_scanning = true;
    s_count = 0;
    const uint8_t own_addr_type = s_own_addr_type;
    xSemaphoreGive(s_lock);

    const struct ble_gap_disc_params params = {
        .itvl = BT_SCAN_ITVL,
        .window = BT_SCAN_WINDOW,
        .filter_policy = 0,
        .limited = 0,
        .passive = 0,
        .filter_duplicates = 0,
        .disable_observer_mode = 0,
    };
    int rc = ble_gap_disc(own_addr_type, seconds * 1000, &params, bt_gap_event, NULL);
    if (rc != 0) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_scanning = false;
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "scan failed (%d)", rc);
    }
}

static void bt_task(void *arg)
{
    (void)arg;
    bt_msg_t msg;
    for (;;) {
        if (xQueueReceive(s_queue, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        switch (msg.cmd) {
        case BT_CMD_ENABLE:
            if (s_enabled) {
                bt_host_start();
            }
            break;
        case BT_CMD_DISABLE:
            if (!s_enabled) {
                bt_host_stop();
            }
            break;
        case BT_CMD_SCAN:
            if (!s_enabled || !s_inited || !bt_wait_synced()) {
                break;
            }
            bt_scan_start(msg.seconds);
            break;
        }
    }
}

static void bt_post(const bt_msg_t *msg)
{
    if (s_queue != NULL && xQueueSend(s_queue, msg, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command %d dropped (busy)", (int)msg->cmd);
    }
}

void bt_start(void)
{
    if (!radio_present()) {
        ESP_LOGW(TAG, "Bluetooth unavailable: no radio (emulator)");
        return;
    }
    s_queue = xQueueCreate(BT_QUEUE_DEPTH, sizeof(bt_msg_t));
    s_lock = xSemaphoreCreateMutex();
    s_sync_sem = xSemaphoreCreateBinary();
    if (s_queue == NULL || s_lock == NULL || s_sync_sem == NULL ||
        xTaskCreatePinnedToCore(bt_task, "bt", BT_TASK_STACK, NULL, BT_TASK_PRIO, NULL, BT_TASK_CORE) != pdPASS) {
        ESP_LOGW(TAG, "no Bluetooth service");
        return;
    }
    bt_set_enabled(os_setting_get(OS_SETTING_BT, 0) != 0);
}

/* Called from the UI task: never blocks, the service task does the radio work. */
void bt_set_enabled(bool on)
{
    if (s_queue == NULL) {
        return;
    }
    if (s_enabled == on) {
        return;
    }
    s_enabled = on;
    const bt_msg_t msg = { .cmd = on ? BT_CMD_ENABLE : BT_CMD_DISABLE };
    bt_post(&msg);
}

void os_bt_scan(int seconds)
{
    if (seconds <= 0 || s_queue == NULL || !s_enabled) {
        return;
    }
    if (seconds > BT_SCAN_MAX_S) {
        seconds = BT_SCAN_MAX_S;
    }
    const bt_msg_t msg = { .cmd = BT_CMD_SCAN, .seconds = seconds };
    bt_post(&msg);
}

static int bt_cmp(const void *a, const void *b)
{
    const os_bt_device_t *x = a;
    const os_bt_device_t *y = b;
    const bool xn = x->name[0] != '\0';
    const bool yn = y->name[0] != '\0';

    if (xn != yn) {
        return xn ? -1 : 1;             /* named devices first */
    }
    if (x->rssi != y->rssi) {
        return (int)y->rssi - (int)x->rssi;     /* then the strongest */
    }
    return memcmp(x->addr, y->addr, 6);         /* stable for equal signal */
}

size_t os_bt_scan_results(os_bt_device_t *out, size_t max)
{
    if (out == NULL || max == 0 || s_lock == NULL) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const size_t n = s_count;
    for (size_t i = 0; i < n; i++) {
        s_sorted[i] = s_devs[i].dev;
    }
    qsort(s_sorted, n, sizeof(s_sorted[0]), bt_cmp);
    const size_t got = n < max ? n : max;
    memcpy(out, s_sorted, got * sizeof(*out));
    xSemaphoreGive(s_lock);
    return got;
}

void os_bt_get_address(char out[18])
{
    if (out == NULL) {
        return;
    }
    out[0] = '\0';
    if (s_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(out, s_addr, sizeof(s_addr));
    xSemaphoreGive(s_lock);
}
