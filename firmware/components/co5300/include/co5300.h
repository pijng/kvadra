/*
 * CO5300 AMOLED controller (480x480) over QSPI on SPI2.
 *
 * The panel is fed in horizontal bands: acquire an internal-RAM DMA buffer, fill it with
 * big-endian RGB565 pixels, submit it with its window. Submission is asynchronous; the buffer
 * returns to the pool when its DMA transfer is complete.
 *
 * Thread safety: all functions may be called from any task; band acquire/submit pairs from
 * several tasks interleave at band granularity.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CO5300_WIDTH    480
#define CO5300_HEIGHT   480

/* 8-bit components -> native RGB565 */
#define CO5300_RGB565(r, g, b) \
    ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | (((b) & 0xFF) >> 3)))
/* Native RGB565 -> buffer pixel (big-endian: high byte goes out first) */
#define CO5300_PX565(c)  ((uint16_t)((((c) & 0xFFFF) >> 8) | (((c) & 0xFF) << 8)))
/* 8-bit components -> buffer pixel */
#define CO5300_PX(r, g, b)  CO5300_PX565(CO5300_RGB565(r, g, b))

typedef struct {
    uint32_t bus_hz;        /* pixel/command write clock; 0 = 80 MHz */
    uint32_t read_hz;       /* register read clock (read cycle >= 100 ns); 0 = 10 MHz */
    int band_rows;          /* rows per band buffer; 0 = 16 */
    int buffers;            /* number of band buffers; 0 = 3 */
    uint8_t brightness;     /* initial 0x51 value */
} co5300_config_t;

#define CO5300_CONFIG_DEFAULT() \
    ((co5300_config_t){ .bus_hz = 0, .read_hz = 0, .band_rows = 0, .buffers = 0, .brightness = 0xFF })

/* Reset the panel, run the init sequence and turn the display on (takes ~1.5 s). */
esp_err_t co5300_init(const co5300_config_t *cfg);

/* Rows per band buffer (after defaults were applied). */
int co5300_band_rows(void);

/*
 * Block until a band buffer is free. It holds band_rows * CO5300_WIDTH pixels and must be
 * passed to co5300_band_submit() exactly once.
 */
uint16_t *co5300_band_acquire(void);

/*
 * Queue window (x, y, w, h) and its pixels (row-major, stride w) from a buffer returned by
 * co5300_band_acquire(). Returns immediately. x, y, w, h must be even, w * h must fit the
 * buffer and the window must lie inside the panel.
 */
void co5300_band_submit(uint16_t *buf, int x, int y, int w, int h);

/*
 * Bands the SPI cut short since the last call (the GDMA fell behind on a busy bus): the panel holds
 * a damaged band, so the caller repaints the whole screen. total (optional): count since boot.
 */
uint32_t co5300_take_underruns(uint32_t *total);

/* Give a buffer from co5300_band_acquire() back without sending it (used as scratch) */
void co5300_band_release(uint16_t *buf);

/* Block until every queued transfer has completed and all buffers are back in the pool. */
void co5300_wait_idle(void);

/* Current panel scan line (command 0x45). Waits for idle first. ESP_ERR_NOT_SUPPORTED when the panel
 * does not answer reads (the Waveshare 2.16 board). */
esp_err_t co5300_read_scanline(uint16_t *line);

/* Display ID (command 0x04, 3 bytes). Waits for idle first. ESP_ERR_NOT_SUPPORTED as above. */
esp_err_t co5300_read_id(uint8_t id[3]);

/* Write brightness (0x51). */
void co5300_set_brightness(uint8_t level);

/* Display on (0x29) / off (0x28). */
void co5300_set_power(bool on);

/* Idle mode (CO5300 39h/38h): fewer colours and, on most DDICs, a slower display oscillator.
 * A test knob for the AOD power budget: the AOD content is near-white on black, so the reduced
 * colour depth does not show. */
void co5300_set_idle(bool on);

/* Memory access control (0x36): orientation of the picture on the glass */
void co5300_set_madctl(uint8_t value);

#ifdef __cplusplus
}
#endif
