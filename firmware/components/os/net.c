/*
 * Network services: HTTP(S) requests and WebSocket clients, each on its own task.
 *
 * The UI task (and the service console) only queue work; all socket, DNS and TLS work happens on
 * the net tasks, so a slow server never stalls the frame loop. A request is identified by an id:
 * the HTTP worker publishes OS_EVT_NET_DONE (value = id) when it finishes, the caller reads the
 * response with os_net_result() and releases it with os_net_free(). WebSockets deliver
 * OS_EVT_NET_WS (value = id, key = "open" | "msg" | "closed" | "error"); received chunks are
 * kept in a PSRAM ring that os_net_ws_recv() drains (the "msg" event is edge-triggered: it is
 * published when the ring goes from empty to non-empty, so drain until recv returns 0).
 *
 * Both need a connected station: without Wi-Fi the calls fail at once with OS_NET_ERR_STATE.
 *
 * Memory: the HTTP workers and the WebSocket command worker have PSRAM stacks. That is safe
 * because these tasks never write flash (no NVS, no OTA); a task must not touch its PSRAM stack
 * while the flash cache is disabled. With CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC the TLS heap is in
 * PSRAM too (AES/SHA hardware acceleration works on PSRAM buffers on the S3: the DMA is
 * external-memory capable, see SOC_PSRAM_DMA_CAPABLE), which is what makes 4 concurrent
 * requests affordable at all. Response bodies are in PSRAM, capped at OS_NET_MAX_BODY.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "os_internal.h"

#define NET_MAX_HTTP        4               /* outstanding requests (running or unread) */
#define NET_MAX_WS          2               /* open WebSockets */
#define NET_QUEUE_DEPTH     8
#define NET_HTTP_STACK      8192            /* PSRAM: esp-tls uses ~3.6 KB, the rest is margin */
#define NET_WS_STACK        4096            /* PSRAM: our WebSocket command task */
#define NET_WS_CLIENT_STACK 6144            /* internal: the component's own task */
#define NET_TASK_PRIO       2               /* same as voice/power, below the UI and BT */
#define NET_TASK_CORE       0               /* the UI runs on core 1 */
#define NET_IO_TIMEOUT_MS   10000           /* connect and each read */
#define NET_DEADLINE_MS     60000           /* a whole request, however slow the server */
#define NET_BODY_START      (8 * 1024)      /* first response buffer; doubles up to the cap */
#define NET_WS_RING         (16 * 1024)     /* received chunks per WebSocket */
#define NET_WS_CHUNK        1024            /* the client's own read buffer */
#define NET_WS_SEND_MAX     (64 * 1024)
#define NET_WS_FRAME_HDR    5               /* 1 flags byte + 4 length bytes */

typedef struct {
    bool in_use;
    uint16_t id;
    /* request (owned by the worker while running, freed by it or by os_net_free) */
    char *method;
    char *url;
    char *headers;
    uint8_t *req_body;
    size_t req_len;
    /* completion */
    volatile bool running;
    volatile bool cancel;
    volatile bool window_closed;        /* the sync window closed under it: OS_NET_ERR_WINDOW */
    volatile bool discard;              /* os_net_free came while running: free, no event */
    bool done;
    int status;
    uint8_t *body;
    size_t len;
    bool truncated;
    uint32_t elapsed_ms;
} http_slot_t;

typedef struct {
    bool in_use;
    uint16_t id;
    char *url;
    char *headers;
    char *cert_pem;                     /* pinned CA for os_net_ws_open_cert, else NULL */
    esp_websocket_client_handle_t client;
    os_net_ws_state_t state;
    /* Flags for the WebSocket worker (the public functions only set them) */
    bool open_req;
    bool close_req;
    bool free_req;
    bool close_published;
    SemaphoreHandle_t lock;             /* the ring and state */
    uint8_t *ring;
    size_t used;
    size_t head;                        /* write offset */
    size_t tail;                        /* read offset */
} ws_slot_t;

typedef enum {
    NET_CMD_HTTP,                       /* data = request body (owned by the worker) */
    NET_CMD_WS_WAKE,                    /* flags set on the slot; nothing to carry */
    NET_CMD_WS_SEND,                    /* data = payload (owned by the worker) */
} net_cmd_type_t;

typedef struct {
    net_cmd_type_t type;
    size_t slot;
    uint8_t *data;
    size_t len;
    bool binary;                        /* NET_CMD_WS_SEND: text or binary frame */
} net_cmd_t;

static const char *TAG = "os.net";

static SemaphoreHandle_t s_lock;        /* the slot tables */
static QueueHandle_t s_http_q;
static QueueHandle_t s_ws_q;
static http_slot_t s_http[NET_MAX_HTTP];
static ws_slot_t s_ws[NET_MAX_WS];
static uint16_t s_next_id = 1;
static bool s_started;

/* ---- helpers ---- */

static bool wifi_connected(void)
{
    os_wifi_status_t st;
    os_wifi_get_status(&st);
    return st.state == OS_WIFI_CONNECTED;
}

static char *dup_psram(const char *s)
{
    if (!s) {
        return NULL;
    }
    const size_t n = strlen(s) + 1;
    char *copy = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    if (copy) {
        memcpy(copy, s, n);
    }
    return copy;
}

static uint8_t *dup_bytes_psram(const void *src, size_t len)
{
    if (!len) {
        return NULL;
    }
    uint8_t *copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (copy) {
        memcpy(copy, src, len);
    }
    return copy;
}

/* Caller holds s_lock; skips ids still in use after the counter wraps */
static uint16_t next_id_locked(void)
{
    for (;;) {
        const uint16_t id = s_next_id++;
        if (s_next_id == 0) {
            s_next_id = 1;
        }
        bool used = false;
        for (size_t i = 0; i < NET_MAX_HTTP && !used; i++) {
            used = s_http[i].in_use && s_http[i].id == id;
        }
        for (size_t i = 0; i < NET_MAX_WS && !used; i++) {
            used = s_ws[i].in_use && s_ws[i].id == id;
        }
        if (!used) {
            return id;
        }
    }
}

static http_slot_t *http_by_id_locked(uint16_t id)
{
    for (size_t i = 0; i < NET_MAX_HTTP; i++) {
        if (s_http[i].in_use && s_http[i].id == id) {
            return &s_http[i];
        }
    }
    return NULL;
}

static ws_slot_t *ws_by_id_locked(uint16_t id)
{
    for (size_t i = 0; i < NET_MAX_WS; i++) {
        if (s_ws[i].in_use && s_ws[i].id == id) {
            return &s_ws[i];
        }
    }
    return NULL;
}

static void http_release_locked(http_slot_t *r)
{
    heap_caps_free(r->method);
    heap_caps_free(r->url);
    heap_caps_free(r->headers);
    heap_caps_free(r->req_body);
    heap_caps_free(r->body);
    memset(r, 0, sizeof(*r));
}

/* ---- WebSocket events (run on the WebSocket client task) ---- */

static void ws_publish(ws_slot_t *w, const char *what)
{
    os_event_t ev = { .id = OS_EVT_NET_WS };
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ev.value = w->in_use ? (int32_t)w->id : -1;
    xSemaphoreGive(s_lock);
    if (ev.value < 0) {
        return;
    }
    strncpy(ev.key, what, sizeof(ev.key) - 1);
    os_publish(&ev);
}

static void ws_state_set(ws_slot_t *w, os_net_ws_state_t state)
{
    xSemaphoreTake(w->lock, portMAX_DELAY);
    w->state = state;
    xSemaphoreGive(w->lock);
}

/* Copy one received chunk into the ring; a chunk that does not fit is dropped whole */
static void ws_push(ws_slot_t *w, const uint8_t *data, size_t len, bool binary)
{
    if (!len || len + NET_WS_FRAME_HDR > NET_WS_RING) {
        return;
    }
    bool was_empty = false;
    bool stored = false;
    xSemaphoreTake(w->lock, portMAX_DELAY);
    if (w->used + len + NET_WS_FRAME_HDR <= NET_WS_RING) {
        const uint8_t hdr[NET_WS_FRAME_HDR] = {
            binary ? 1 : 0, (uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16), (uint8_t)(len >> 24),
        };
        was_empty = w->used == 0;
        for (size_t i = 0; i < NET_WS_FRAME_HDR; i++) {
            w->ring[w->head] = hdr[i];
            w->head = (w->head + 1) % NET_WS_RING;
        }
        for (size_t i = 0; i < len; i++) {
            w->ring[w->head] = data[i];
            w->head = (w->head + 1) % NET_WS_RING;
        }
        w->used += len + NET_WS_FRAME_HDR;
        stored = true;
    }
    xSemaphoreGive(w->lock);
    if (!stored) {
        ESP_LOGW(TAG, "ws ring full: dropped %u bytes", (unsigned)len);
        return;
    }
    if (was_empty) {
        ws_publish(w, "msg");
    }
}

static void ws_event(void *arg, esp_event_base_t base, int32_t event_id, void *data)
{
    (void)base;
    ws_slot_t *w = arg;
    esp_websocket_event_data_t *ev = data;
    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ws_state_set(w, OS_NET_WS_OPEN);
        ws_publish(w, "open");
        break;
    case WEBSOCKET_EVENT_DATA:
        if (ev && ev->data_len > 0 && (ev->op_code == 0x1 || ev->op_code == 0x2)) {
            ws_push(w, (const uint8_t *)ev->data_ptr, (size_t)ev->data_len, ev->op_code == 0x2);
        }
        break;
    case WEBSOCKET_EVENT_ERROR:
        ws_state_set(w, OS_NET_WS_ERROR);
        ws_publish(w, "error");
        break;
    case WEBSOCKET_EVENT_CLOSED:
    case WEBSOCKET_EVENT_DISCONNECTED: {
        /* "error" already told the app; do not follow it with a second state change */
        xSemaphoreTake(w->lock, portMAX_DELAY);
        const bool report = w->state != OS_NET_WS_ERROR && w->state != OS_NET_WS_CLOSED;
        w->state = OS_NET_WS_CLOSED;
        xSemaphoreGive(w->lock);
        if (report) {
            ws_publish(w, "closed");
        }
        break;
    }
    default:
        break;
    }
}

/* ---- HTTP worker ---- */

static esp_http_client_method_t method_of(const char *m)
{
    if (!m || !*m || !strcasecmp(m, "GET")) {
        return HTTP_METHOD_GET;
    }
    if (!strcasecmp(m, "POST")) {
        return HTTP_METHOD_POST;
    }
    if (!strcasecmp(m, "PUT")) {
        return HTTP_METHOD_PUT;
    }
    if (!strcasecmp(m, "PATCH")) {
        return HTTP_METHOD_PATCH;
    }
    if (!strcasecmp(m, "DELETE")) {
        return HTTP_METHOD_DELETE;
    }
    if (!strcasecmp(m, "HEAD")) {
        return HTTP_METHOD_HEAD;
    }
    if (!strcasecmp(m, "OPTIONS")) {
        return HTTP_METHOD_OPTIONS;
    }
    return HTTP_METHOD_MAX;                 /* not a method this API accepts */
}

/* "K: V\r\nK2: V2" -> one esp_http_client_set_header per line (the copy is ours to split) */
static void apply_headers(esp_http_client_handle_t c, char *headers)
{
    char *line = headers;
    while (line && *line) {
        char *eol = strchr(line, '\n');
        if (eol) {
            *eol = 0;
        }
        const size_t n = strlen(line);
        if (n && line[n - 1] == '\r') {
            line[n - 1] = 0;
        }
        char *colon = strchr(line, ':');
        if (colon) {
            *colon = 0;
            char *value = colon + 1;
            while (*value == ' ') {
                value++;
            }
            if (*line) {
                esp_http_client_set_header(c, line, value);
            }
        }
        line = eol ? eol + 1 : NULL;
    }
}

/* The status a cancelled request ends with: a window close is not the caller's cancel */
static int cancel_status(const http_slot_t *r)
{
    return r->window_closed ? OS_NET_ERR_WINDOW : OS_NET_ERR_CANCELED;
}

static void http_finish(http_slot_t *r, uint8_t *body, size_t len, bool truncated, int status, uint32_t elapsed)
{
    bool notify = false;
    int32_t id = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    r->running = false;
    r->done = true;
    r->body = body;
    r->len = len;
    r->truncated = truncated;
    r->status = status;
    r->elapsed_ms = elapsed;
    if (r->discard) {
        http_release_locked(r);
    } else {
        id = r->id;
        notify = true;
    }
    xSemaphoreGive(s_lock);
    if (notify) {
        const os_event_t ev = { .id = OS_EVT_NET_DONE, .value = id };
        os_publish(&ev);
    }
}

static void http_run(http_slot_t *r, uint8_t *body, size_t body_len)
{
    const int64_t start = esp_timer_get_time();
    uint8_t *resp = NULL;
    size_t cap = 0, len = 0;
    int status = OS_NET_ERR_FAIL;
    bool truncated = false;

    if (r->cancel) {
        /* Cancelled while still in the queue: no socket work, no window to spend */
        heap_caps_free(body);
        http_finish(r, NULL, 0, false, cancel_status(r), 0);
        return;
    }

    const esp_http_client_method_t method = method_of(r->method);
    if (method == HTTP_METHOD_MAX) {
        heap_caps_free(body);
        http_finish(r, NULL, 0, false, OS_NET_ERR_ARG, 0);
        return;
    }

    const esp_http_client_config_t cfg = {
        .url = r->url,
        .method = method,
        .timeout_ms = NET_IO_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 512,
        .buffer_size_tx = 2048,             /* request line + headers (bearer tokens) */
        .keep_alive_enable = true,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        heap_caps_free(body);
        http_finish(r, NULL, 0, false, OS_NET_ERR_FAIL, 0);
        return;
    }
    if (r->headers) {
        apply_headers(c, r->headers);
    }

    esp_err_t err = esp_http_client_open(c, (int)body_len);
    if (err == ESP_OK && body_len) {
        size_t off = 0;
        while (off < body_len) {
            if (r->cancel) {
                err = ESP_FAIL;
                break;
            }
            const int n = esp_http_client_write(c, (const char *)body + off, (int)(body_len - off));
            if (n <= 0) {
                err = ESP_FAIL;
                break;
            }
            off += (size_t)n;
        }
    }
    if (err == ESP_OK) {
        const int64_t content_len = esp_http_client_fetch_headers(c);
        if (content_len < 0 && content_len != -ESP_ERR_HTTP_EAGAIN) {
            err = ESP_FAIL;
        }
    }
    if (err == ESP_OK) {
        const int http_status = esp_http_client_get_status_code(c);
        status = http_status > 0 ? http_status : OS_NET_ERR_FAIL;
        resp = heap_caps_malloc(NET_BODY_START, MALLOC_CAP_SPIRAM);
        cap = resp ? NET_BODY_START : 0;
        if (!resp) {
            status = OS_NET_ERR_FAIL;
        }
        while (resp) {
            if (r->cancel) {
                status = cancel_status(r);
                break;
            }
            if ((esp_timer_get_time() - start) / 1000 > NET_DEADLINE_MS) {
                status = OS_NET_ERR_TIMEOUT;
                break;
            }
            if (len == cap) {
                if (cap >= OS_NET_MAX_BODY) {
                    truncated = !esp_http_client_is_complete_data_received(c);
                    break;
                }
                const size_t want = cap * 2 > OS_NET_MAX_BODY ? OS_NET_MAX_BODY : cap * 2;
                uint8_t *bigger = heap_caps_realloc(resp, want, MALLOC_CAP_SPIRAM);
                if (!bigger) {
                    status = OS_NET_ERR_FAIL;
                    break;
                }
                resp = bigger;
                cap = want;
            }
            const int n = esp_http_client_read(c, (char *)resp + len, (int)(cap - len));
            if (n > 0) {
                len += (size_t)n;
                if (esp_http_client_is_complete_data_received(c)) {
                    break;
                }
            } else if (n == -ESP_ERR_HTTP_EAGAIN) {
                continue;                   /* idle socket, bounded by the deadline */
            } else if (n == 0) {
                if (!esp_http_client_is_complete_data_received(c)) {
                    if (len) {
                        truncated = true;   /* keep what arrived, say it is partial */
                    } else {
                        status = OS_NET_ERR_FAIL;
                    }
                }
                break;
            } else {
                if (len) {
                    truncated = true;
                } else {
                    status = OS_NET_ERR_FAIL;
                }
                break;
            }
        }
    } else if (r->cancel) {
        status = cancel_status(r);
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    heap_caps_free(body);
    if (r->window_closed) {
        /* The window closed under it: the socket error is a consequence, report the cause */
        status = OS_NET_ERR_WINDOW;
    }
    const uint32_t elapsed = (uint32_t)((esp_timer_get_time() - start) / 1000);
    http_finish(r, resp, len, truncated, status, elapsed);
}

static void http_worker(void *arg)
{
    (void)arg;
    for (;;) {
        net_cmd_t cmd;
        if (xQueueReceive(s_http_q, &cmd, portMAX_DELAY) != pdTRUE || cmd.type != NET_CMD_HTTP) {
            continue;
        }
        http_run(&s_http[cmd.slot], cmd.data, cmd.len);
    }
}

/* ---- WebSocket worker ---- */

static void ws_open_client(ws_slot_t *w)
{
    esp_websocket_client_config_t cfg = {
        .uri = w->url,
        .headers = w->headers,
        /* A pinned certificate is the only CA: no bundle, and the CN is not checked at all
         * (the board reaches the relay by IP or by any name; the key pins the identity). */
        .crt_bundle_attach = w->cert_pem ? NULL : esp_crt_bundle_attach,
        .cert_pem = w->cert_pem,
        .skip_cert_common_name_check = w->cert_pem != NULL,
        .disable_auto_reconnect = true,     /* the app decides when to come back */
        .network_timeout_ms = NET_IO_TIMEOUT_MS,
        .buffer_size = NET_WS_CHUNK,
        .task_stack = NET_WS_CLIENT_STACK,
        .task_prio = NET_TASK_PRIO,
        .task_name = "net.ws",
        .task_core_id_set = true,
        .task_core_id = NET_TASK_CORE,
    };
    if (w->cert_pem) {
        cfg.ping_interval_sec = 15;         /* the relay voice session relies on the keepalive */
    }
    ws_state_set(w, OS_NET_WS_CONNECTING);
    esp_websocket_client_handle_t c = esp_websocket_client_init(&cfg);
    if (!c || esp_websocket_register_events(c, WEBSOCKET_EVENT_ANY, ws_event, w) != ESP_OK ||
        esp_websocket_client_start(c) != ESP_OK) {
        ESP_LOGW(TAG, "websocket %s: start failed", w->url);
        if (c) {
            esp_websocket_client_destroy(c);
        }
        ws_state_set(w, OS_NET_WS_ERROR);
        ws_publish(w, "error");
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    w->client = c;
    xSemaphoreGive(s_lock);
}

static void ws_close_client(ws_slot_t *w)
{
    esp_websocket_client_handle_t c = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    c = w->client;
    w->client = NULL;
    xSemaphoreGive(s_lock);
    if (c) {
        esp_websocket_client_close(c, pdMS_TO_TICKS(2000));
        esp_websocket_client_destroy(c);
    }
    bool report = false;
    xSemaphoreTake(w->lock, portMAX_DELAY);
    if (w->state != OS_NET_WS_CLOSED && !w->close_published) {
        w->state = OS_NET_WS_CLOSED;
        w->close_published = true;
        report = true;
    }
    xSemaphoreGive(w->lock);
    if (report) {
        ws_publish(w, "closed");
    }
}

static void ws_release_slot(ws_slot_t *w)
{
    esp_websocket_client_handle_t c = NULL;
    char *url = NULL;
    char *headers = NULL;
    char *cert_pem = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    c = w->client;
    url = w->url;
    headers = w->headers;
    cert_pem = w->cert_pem;
    w->client = NULL;
    w->url = NULL;
    w->headers = NULL;
    w->cert_pem = NULL;
    w->in_use = false;
    w->open_req = w->close_req = w->free_req = false;
    xSemaphoreGive(s_lock);
    if (c) {
        esp_websocket_client_close(c, pdMS_TO_TICKS(2000));
        esp_websocket_client_destroy(c);
    }
    heap_caps_free(url);
    heap_caps_free(headers);
    heap_caps_free(cert_pem);
    xSemaphoreTake(w->lock, portMAX_DELAY);
    w->used = w->head = w->tail = 0;
    w->state = OS_NET_WS_CLOSED;
    w->close_published = false;
    xSemaphoreGive(w->lock);
}

static void ws_send_payload(ws_slot_t *w, uint8_t *data, size_t len, bool binary)
{
    esp_websocket_client_handle_t c = NULL;
    xSemaphoreTake(w->lock, portMAX_DELAY);
    const os_net_ws_state_t state = w->state;
    xSemaphoreGive(w->lock);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    c = w->client;
    xSemaphoreGive(s_lock);
    if (!c || state != OS_NET_WS_OPEN || len > NET_WS_SEND_MAX) {
        ESP_LOGW(TAG, "websocket send dropped (state %d, %u bytes)", (int)state, (unsigned)len);
        heap_caps_free(data);
        return;
    }
    const int sent = binary
                         ? esp_websocket_client_send_bin(c, (const char *)data, (int)len, pdMS_TO_TICKS(2000))
                         : esp_websocket_client_send_text(c, (const char *)data, (int)len, pdMS_TO_TICKS(2000));
    if (sent < 0) {
        ESP_LOGW(TAG, "websocket send failed");
        ws_state_set(w, OS_NET_WS_ERROR);
        ws_publish(w, "error");
    }
    heap_caps_free(data);
}

static void ws_maintain(void)
{
    for (size_t i = 0; i < NET_MAX_WS; i++) {
        ws_slot_t *w = &s_ws[i];
        bool open = false, close = false, free_it = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (w->in_use) {
            free_it = w->free_req;
            close = w->close_req && !free_it;
            open = w->open_req && !free_it && !close;
            w->free_req = w->close_req = w->open_req = false;
        }
        xSemaphoreGive(s_lock);
        if (free_it) {
            ws_release_slot(w);
        } else if (close) {
            ws_close_client(w);
        } else if (open) {
            ws_open_client(w);
        }
    }
}

static void ws_worker(void *arg)
{
    (void)arg;
    for (;;) {
        net_cmd_t cmd;
        if (xQueueReceive(s_ws_q, &cmd, pdMS_TO_TICKS(500)) == pdTRUE && cmd.type == NET_CMD_WS_SEND) {
            ws_send_payload(&s_ws[cmd.slot], cmd.data, cmd.len, cmd.binary);
        }
        ws_maintain();                      /* also picks up a failed enqueue within 500 ms */
    }
}

/* ---- public API ---- */

void os_net_window(os_net_window_t *out)
{
    if (!out) {
        return;
    }
    bool open = false;
    int left = 0;
    int next = 0;
    wifi_window_state(&open, &left, &next);
    if (left < 0) {
        /* The station is not held to windows; say so only while it is actually up */
        open = wifi_connected();
        left = open ? -1 : 0;
        next = 0;
    }
    out->open = open;
    out->ms_left = open ? left : 0;
    out->ms_next = open ? 0 : next;
}

int os_net_request(const char *method, const char *url, const char *headers, const void *body, size_t body_len)
{
    if (!s_lock) {
        return OS_NET_ERR_STATE;
    }
    if (!url || !*url || (body_len && !body) || method_of(method) == HTTP_METHOD_MAX) {
        return OS_NET_ERR_ARG;
    }
    if (strncasecmp(url, "http://", 7) && strncasecmp(url, "https://", 8)) {
        return OS_NET_ERR_ARG;
    }
    if (!wifi_connected()) {
        return OS_NET_ERR_STATE;
    }

    uint8_t *body_copy = dup_bytes_psram(body, body_len);
    if (body_len && !body_copy) {
        return OS_NET_ERR_BUSY;
    }
    char *url_copy = dup_psram(url);
    char *headers_copy = headers ? dup_psram(headers) : NULL;
    char *method_copy = dup_psram(method ? method : "GET");
    http_slot_t *slot = NULL;
    size_t index = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_started) {
        for (index = 0; index < NET_MAX_HTTP; index++) {
            if (!s_http[index].in_use) {
                slot = &s_http[index];
                memset(slot, 0, sizeof(*slot));
                slot->in_use = true;
                slot->id = next_id_locked();
                slot->running = true;
                slot->method = method_copy;
                slot->url = url_copy;
                slot->headers = headers_copy;
                slot->req_body = body_copy;
                slot->req_len = body_len;
                break;
            }
        }
    }
    xSemaphoreGive(s_lock);
    if (!slot) {
        heap_caps_free(method_copy);
        heap_caps_free(url_copy);
        heap_caps_free(headers_copy);
        heap_caps_free(body_copy);
        return s_started ? OS_NET_ERR_BUSY : OS_NET_ERR_STATE;
    }
    const net_cmd_t cmd = { .type = NET_CMD_HTTP, .slot = index, .data = body_copy, .len = body_len };
    if (xQueueSend(s_http_q, &cmd, 0) != pdTRUE) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        http_release_locked(slot);
        xSemaphoreGive(s_lock);
        return OS_NET_ERR_BUSY;
    }
    return (int)slot->id;
}

bool os_net_result(int id, os_net_result_t *out)
{
    if (!s_lock || !out || id <= 0) {
        return false;
    }
    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    http_slot_t *r = http_by_id_locked((uint16_t)id);
    if (r && !r->running && r->done) {
        *out = (os_net_result_t){ .status = r->status, .body = r->body, .len = r->len,
                                  .truncated = r->truncated, .elapsed_ms = r->elapsed_ms };
        ok = true;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

void os_net_cancel(int id)
{
    if (!s_lock || id <= 0) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    http_slot_t *r = http_by_id_locked((uint16_t)id);
    if (r && r->running) {
        r->cancel = true;
    }
    xSemaphoreGive(s_lock);
}

void os_net_free(int id)
{
    if (!s_lock || id <= 0) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    http_slot_t *r = http_by_id_locked((uint16_t)id);
    if (r) {
        if (r->running) {
            r->cancel = true;
            r->discard = true;              /* the worker frees it after the socket returns */
        } else {
            http_release_locked(r);
        }
        xSemaphoreGive(s_lock);
        return;
    }
    ws_slot_t *w = ws_by_id_locked((uint16_t)id);
    size_t index = 0;
    if (w) {
        w->free_req = true;
        index = (size_t)(w - s_ws);
    }
    xSemaphoreGive(s_lock);
    if (w) {
        const net_cmd_t cmd = { .type = NET_CMD_WS_WAKE, .slot = index };
        xQueueSend(s_ws_q, &cmd, 0);        /* the worker's tick picks it up if this fails */
    }
}

/* The sync window closed (wifi.c, sleep_tick): every live request is cancelled now. The worker
 * finishes each one through http_finish with OS_NET_ERR_WINDOW, so the event still arrives. */
void net_window_closed(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; i < NET_MAX_HTTP; i++) {
        http_slot_t *r = &s_http[i];
        if (r->in_use && r->running) {
            r->window_closed = true;
            r->cancel = true;
        }
    }
    xSemaphoreGive(s_lock);
}

static int ws_open_common(const char *url, const char *headers, const char *ca_pem)
{
    if (!s_lock || !url || !*url) {
        return OS_NET_ERR_ARG;
    }
    if (strncasecmp(url, "ws://", 5) && strncasecmp(url, "wss://", 6)) {
        return OS_NET_ERR_ARG;
    }
    if (ca_pem && !*ca_pem) {
        return OS_NET_ERR_ARG;
    }
    if (!wifi_connected()) {
        return OS_NET_ERR_STATE;
    }
    char *url_copy = dup_psram(url);
    char *headers_copy = headers ? dup_psram(headers) : NULL;
    char *cert_copy = ca_pem ? dup_psram(ca_pem) : NULL;
    if (!url_copy || (headers && !headers_copy) || (ca_pem && !cert_copy)) {
        heap_caps_free(url_copy);
        heap_caps_free(headers_copy);
        heap_caps_free(cert_copy);
        return OS_NET_ERR_BUSY;
    }
    int id = OS_NET_ERR_BUSY;
    size_t index = 0;
    ws_slot_t *slot = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (index = 0; s_started && index < NET_MAX_WS; index++) {
        if (!s_ws[index].in_use) {
            slot = &s_ws[index];
            slot->in_use = true;
            slot->id = next_id_locked();
            slot->url = url_copy;
            slot->headers = headers_copy;
            slot->cert_pem = cert_copy;
            slot->client = NULL;
            slot->open_req = true;
            slot->close_req = slot->free_req = slot->close_published = false;
            slot->state = OS_NET_WS_PENDING;
            id = (int)slot->id;
            break;
        }
    }
    xSemaphoreGive(s_lock);
    if (!slot) {
        heap_caps_free(url_copy);
        heap_caps_free(headers_copy);
        heap_caps_free(cert_copy);
        return s_started ? OS_NET_ERR_BUSY : OS_NET_ERR_STATE;
    }
    const net_cmd_t cmd = { .type = NET_CMD_WS_WAKE, .slot = index };
    xQueueSend(s_ws_q, &cmd, 0);
    return id;
}

int os_net_ws_open(const char *url, const char *headers)
{
    return ws_open_common(url, headers, NULL);
}

/* As os_net_ws_open, but the server is verified against ca_pem only (PEM, copied into PSRAM for
 * the connection's lifetime) and the certificate common name is not checked. */
int os_net_ws_open_cert(const char *url, const char *headers, const char *ca_pem)
{
    if (!ca_pem) {
        return OS_NET_ERR_ARG;
    }
    return ws_open_common(url, headers, ca_pem);
}

int os_net_ws_send(int id, const void *data, size_t len, bool binary)
{
    if (!s_lock || id <= 0 || !data || len > NET_WS_SEND_MAX) {
        return OS_NET_ERR_ARG;
    }
    uint8_t *copy = dup_bytes_psram(data, len);
    if (!copy) {
        return OS_NET_ERR_BUSY;
    }
    size_t index = 0;
    bool found = false;
    os_net_ws_state_t state = OS_NET_WS_CLOSED;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ws_slot_t *w = ws_by_id_locked((uint16_t)id);
    if (w) {
        index = (size_t)(w - s_ws);
        found = true;
    }
    xSemaphoreGive(s_lock);
    if (!found) {
        heap_caps_free(copy);
        return OS_NET_ERR_ARG;
    }
    xSemaphoreTake(s_ws[index].lock, portMAX_DELAY);
    state = s_ws[index].state;
    xSemaphoreGive(s_ws[index].lock);
    if (state != OS_NET_WS_OPEN) {
        heap_caps_free(copy);
        return OS_NET_ERR_STATE;
    }
    const net_cmd_t cmd = { .type = NET_CMD_WS_SEND, .slot = index, .data = copy, .len = len, .binary = binary };
    if (xQueueSend(s_ws_q, &cmd, 0) != pdTRUE) {
        heap_caps_free(copy);
        return OS_NET_ERR_BUSY;
    }
    return 0;
}

int os_net_ws_recv(int id, void *buf, size_t cap, bool *binary)
{
    if (!s_lock || id <= 0 || !buf || !cap) {
        return -1;
    }
    int copied = 0;
    if (binary) {
        *binary = false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ws_slot_t *w = ws_by_id_locked((uint16_t)id);
    if (w) {
        xSemaphoreTake(w->lock, portMAX_DELAY);
        if (w->used >= NET_WS_FRAME_HDR) {
            uint8_t hdr[NET_WS_FRAME_HDR];
            for (size_t i = 0; i < NET_WS_FRAME_HDR; i++) {
                hdr[i] = w->ring[(w->tail + i) % NET_WS_RING];
            }
            const size_t len = (size_t)hdr[1] | ((size_t)hdr[2] << 8) | ((size_t)hdr[3] << 16) |
                               ((size_t)hdr[4] << 24);
            if (len > cap) {
                copied = -1;                /* leave the frame; the caller needs a bigger buffer */
            } else {
                if (binary) {
                    *binary = hdr[0] != 0;
                }
                for (size_t i = 0; i < len; i++) {
                    ((uint8_t *)buf)[i] = w->ring[(w->tail + NET_WS_FRAME_HDR + i) % NET_WS_RING];
                }
                w->tail = (w->tail + NET_WS_FRAME_HDR + len) % NET_WS_RING;
                w->used -= NET_WS_FRAME_HDR + len;
                copied = (int)len;
            }
        }
        xSemaphoreGive(w->lock);
    }
    xSemaphoreGive(s_lock);
    return copied;
}

void os_net_ws_close(int id)
{
    if (!s_lock || id <= 0) {
        return;
    }
    size_t index = 0;
    bool found = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ws_slot_t *w = ws_by_id_locked((uint16_t)id);
    if (w) {
        w->close_req = true;
        index = (size_t)(w - s_ws);
        found = true;
    }
    xSemaphoreGive(s_lock);
    if (found) {
        const net_cmd_t cmd = { .type = NET_CMD_WS_WAKE, .slot = index };
        xQueueSend(s_ws_q, &cmd, 0);
    }
}

os_net_ws_state_t os_net_ws_state(int id)
{
    os_net_ws_state_t state = OS_NET_WS_CLOSED;
    if (!s_lock || id <= 0) {
        return state;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ws_slot_t *w = ws_by_id_locked((uint16_t)id);
    if (w) {
        xSemaphoreTake(w->lock, portMAX_DELAY);
        state = w->state;
        xSemaphoreGive(w->lock);
    }
    xSemaphoreGive(s_lock);
    return state;
}

esp_err_t net_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    s_http_q = xQueueCreate(NET_QUEUE_DEPTH, sizeof(net_cmd_t));
    s_ws_q = xQueueCreate(NET_QUEUE_DEPTH, sizeof(net_cmd_t));
    bool ok = s_lock && s_http_q && s_ws_q;
    for (size_t i = 0; ok && i < NET_MAX_WS; i++) {
        s_ws[i].lock = xSemaphoreCreateMutex();
        s_ws[i].ring = heap_caps_malloc(NET_WS_RING, MALLOC_CAP_SPIRAM);
        ok = s_ws[i].lock && s_ws[i].ring;
    }
    for (size_t i = 0; ok && i < NET_MAX_HTTP; i++) {
        ok = xTaskCreatePinnedToCoreWithCaps(http_worker, "net", NET_HTTP_STACK, NULL, NET_TASK_PRIO, NULL,
                                             NET_TASK_CORE, MALLOC_CAP_SPIRAM) == pdPASS;
    }
    ok = ok && xTaskCreatePinnedToCoreWithCaps(ws_worker, "net.ws.cmd", NET_WS_STACK, NULL, NET_TASK_PRIO, NULL,
                                               NET_TASK_CORE, MALLOC_CAP_SPIRAM) == pdPASS;
    if (!ok) {
        ESP_LOGE(TAG, "no net service (out of memory)");
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_started = true;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "http x%d, websocket x%d", NET_MAX_HTTP, NET_MAX_WS);
    return ESP_OK;
}
