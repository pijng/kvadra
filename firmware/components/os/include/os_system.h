/*
 * Kvadra system extension points: for system components (the WASM app host), not for apps.
 */
#pragma once

#include "os.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Add an app after the built-in ones. Only from os_config_t.storage_ready (before the home
 * screen is built). The struct must stay valid. */
esp_err_t os_app_register(const os_app_t *app);

/* Icon by its lower-case name without the prefix ("chip" -> OS_ICON_CHIP); OS_ICON_COUNT if none */
os_icon_t os_icon_by_name(const char *name);

/* Report when the node is freed (os_node_destroy of it or of an ancestor, or its app closed):
 * the callback runs before the memory is released. One callback for the whole system. */
void os_node_watch(os_node_t *node);
void os_set_node_freed_cb(void (*cb)(os_node_t *node));

#ifdef __cplusplus
}
#endif
