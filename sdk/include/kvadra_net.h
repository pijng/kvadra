/*
 * Kvadra WASM SDK: HTTP(S) requests for installable apps.
 *
 * These functions are "env" imports provided by the firmware (wasm_apps.c); a built-in app
 * calls os_net_* from os.h instead. The signatures differ in one place: the system keeps a
 * response in PSRAM, out of the app's reach, so kvadra_net_result copies the body into a
 * buffer the app owns.
 *
 * Permission: the app's app.json must contain "permissions": ["net"]. Without it
 * kvadra_net_request returns OS_NET_ERR_PERM and nothing reaches the net service.
 *
 * Lifecycle (the same rules as os_net_* in os.h):
 *   - Foreground, the screen awake: the station is up and requests are unrestricted.
 *   - Background (screen asleep, wifi_sleep = 0): the network exists only inside a sync
 *     window. OS_EVT_WIFI with OS_WIFI_CONNECTED opens it, OS_WIFI_DISCONNECTED closes it.
 *     Check kvadra_net_window() before a request that may take longer than a second; a request
 *     issued outside a window fails at once with OS_NET_ERR_STATE. A request cut by the closing
 *     window finishes with OS_NET_ERR_WINDOW: retry in the next window, it is not a network
 *     failure.
 *   - Nothing is queued: the system never holds a request until the network appears.
 *   - A window is never extended for outstanding requests; keep-alive and WebSockets do not
 *     survive sleep, so a background app connects again in every window.
 *
 * A request finishes when the app receives OS_EVT_NET_DONE with value == the id returned by
 * kvadra_net_request. Read the response with kvadra_net_result, then release it with
 * kvadra_net_free. Up to four requests may be outstanding system-wide; ids are only meaningful
 * to the app that issued them.
 */
#pragma once

#include <stdint.h>

#include "os.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int32_t status;         /* HTTP status, or a negative os_net_err_t */
    int32_t len;            /* bytes copied into buf */
    int32_t truncated;      /* 1: the body did not fit (or the system cut it at OS_NET_MAX_BODY) */
    uint32_t elapsed_ms;
} kvadra_net_result_t;

/* Queue an HTTP(S) request (method NULL = GET; headers "K: V\r\n" or NULL; body may be NULL,
 * body_len then 0, and is at most OS_NET_MAX_BODY). Returns the request id (> 0) or a negative
 * os_net_err_t at once: no permission (OS_NET_ERR_PERM), no network (OS_NET_ERR_STATE), four
 * outstanding (OS_NET_ERR_BUSY), bad arguments (OS_NET_ERR_ARG). */
int kvadra_net_request(const char *method, const char *url, const char *headers, const void *body,
                       int body_len);

/* Copy a finished response. Returns 1 and fills out, copying min(cap, body length) bytes into
 * buf; returns 0 while the request runs, for an id this app does not own, or for a bad buffer.
 * The whole response stays available until kvadra_net_free, so a larger buffer may be passed
 * and kvadra_net_result called again. out->truncated is 1 when len < the full body length. */
int kvadra_net_result(int id, kvadra_net_result_t *out, void *buf, int cap);

/* Ask the worker to stop (OS_EVT_NET_DONE follows with OS_NET_ERR_CANCELED); the id stays until
 * kvadra_net_free. */
void kvadra_net_cancel(int id);

/* Release the request and its response; also stops a request still running */
void kvadra_net_free(int id);

/* The background network budget. Available without the "net" permission: it only reads the
 * schedule. With the station kept up it reports open = true and ms_left = -1. */
void kvadra_net_window(os_net_window_t *out);

#ifdef __cplusplus
}
#endif
