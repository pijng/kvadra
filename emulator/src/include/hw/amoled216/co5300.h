/*
 * Chipone CO5300 AMOLED driver IC with a 480x480 panel (QSPI interface).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#pragma once

#include "hw/amoled216/esp_qspi.h"

#define TYPE_CO5300        "co5300"
#define CO5300_GPIO_CS     "cs"      /* input, active low */
#define CO5300_GPIO_RESET  "reset"   /* input, active low */
#define CO5300_GPIO_TE     "te"      /* output: tearing effect */
#define CO5300_WIDTH       480
#define CO5300_HEIGHT      480

typedef struct Co5300Stats {
    uint64_t frames;            /* completed panel refresh cycles */
    uint64_t pixels_written;    /* pixels stored into GRAM */
    uint64_t transactions;      /* accepted QSPI transactions */
    uint64_t rejected;          /* transactions dropped: no CS, wrong framing, in reset */
    uint16_t scanline;          /* line being scanned now */
    bool sleeping;
    bool display_on;
    uint8_t brightness;
    uint32_t pixel_clk_hz;      /* SCLK of the last pixel write */
    uint64_t ui_updates;        /* host window refreshes that carried new rows */
    uint64_t torn;              /* scan passes in which a memory write crossed the scan line */
} Co5300Stats;

void co5300_get_stats(DeviceState *dev, Co5300Stats *out);
/* Save the picture currently shown on the panel (after brightness) as binary PPM */
bool co5300_save_ppm(DeviceState *dev, const char *path, Error **errp);
/* Resize the host window to size x size pixels (64..1920) while running */
bool co5300_set_window(DeviceState *dev, uint32_t size, Error **errp);
