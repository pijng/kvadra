/*
 * Kvadra SDK glue: the exports the system calls (wasm_apps.c in the firmware), forwarding to the
 * app's os_app_t — the same struct a built-in app defines. Linked into every app.
 */
#include <string.h>

#include "os.h"

/* Defined by the app */
extern const os_app_t kvadra_app;

#define EXPORT(name) __attribute__((export_name(name)))

EXPORT("kvadra_create") void kvadra_create(os_node_t *root)
{
    kvadra_app.create(root);
}

EXPORT("kvadra_destroy") void kvadra_destroy(void)
{
    if (kvadra_app.destroy) {
        kvadra_app.destroy();
    }
}

/* The system copies an event's key here before kvadra_event */
static char key_buffer[OS_KEY_MAX];

EXPORT("kvadra_key_buffer") char *kvadra_key_buffer(void)
{
    return key_buffer;
}

EXPORT("kvadra_event") void kvadra_event(uint32_t id, int32_t value, const char *key)
{
    if (kvadra_app.event) {
        os_event_t e = { .id = (uint16_t)id, .value = value };
        memcpy(e.key, key, OS_KEY_MAX);
        e.key[OS_KEY_MAX - 1] = 0;
        kvadra_app.event(&e);
    }
}

EXPORT("kvadra_back") int32_t kvadra_back(int32_t phase, int32_t dx)
{
    return kvadra_app.back_gesture ? kvadra_app.back_gesture((os_back_phase_t)phase, dx) : 0;
}
