/*
 * CST9220 capacitive touch controller (CST92xx family), single-finger use.
 *
 * TP_INT falling edge -> reader task reads the report, acks it and publishes a sample in
 * display coordinates (0..479, origin top-left of the picture).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int16_t x;          /* display coordinates, 0..479 */
    int16_t y;
    bool down;          /* false: finger lifted (x, y = last known position) */
    int64_t t_us;       /* esp_timer time of the INT edge that produced the report */
} cst9220_sample_t;

#define CST9220_HISTORY_LEN 64

/*
 * Reset the controller, read and log its chip info and start the reader task.
 * Fails (and leaves nothing running) if the controller does not answer.
 */
esp_err_t cst9220_init(i2c_master_bus_handle_t bus);

/* Latest sample; false if no report has been received yet. */
bool cst9220_get_latest(cst9220_sample_t *out);

/*
 * Copy up to max most recent samples (touches and lifts), oldest first. Returns the count.
 */
size_t cst9220_get_history(cst9220_sample_t *out, size_t max);

/* Feed a synthetic sample (service console: remote taps and swipes), stamped now */
void cst9220_inject(int x, int y, bool down);

/*
 * Called from the reader task on every report (a touch and a lift), outside the driver's lock:
 * wakes the UI loop, which idles while the screen is asleep. NULL unregisters; the hook must be
 * cheap and safe to call from a task of any priority.
 */
void cst9220_set_report_hook(void (*hook)(void));

/* Number of valid reports read since init. */
uint32_t cst9220_report_count(void);

#ifdef __cplusplus
}
#endif
