/*
 * Transaction-level interface between an ESP32-S3 GPSPI master and the device attached to it.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#pragma once

#include "hw/qdev-core.h"

#define TYPE_ESP_QSPI_DEVICE "esp-qspi-device"
OBJECT_DECLARE_TYPE(EspQspiDevice, EspQspiDeviceClass, ESP_QSPI_DEVICE)

/*
 * One CS-framed user transaction. Phases are sent in order: command, address, dummy, data out,
 * data in. Bit fields are MSB first as on the wire: `cmd` holds cmd_bits bits right-aligned,
 * `addr` holds addr_bits bits right-aligned. Line counts are 1, 2, 4 or 8.
 */
typedef struct EspQspiXfer {
    uint32_t clk_hz;
    uint16_t cmd;
    uint8_t cmd_bits;
    uint8_t cmd_lines;
    uint32_t addr;
    uint8_t addr_bits;
    uint8_t addr_lines;
    uint32_t dummy_cycles;
    const uint8_t *mosi;
    uint32_t mosi_bits;
    uint8_t mosi_lines;
    uint8_t *miso;          /* filled by the device; pre-filled with 0xFF (floating bus) */
    uint32_t miso_bits;
    uint8_t miso_lines;
    bool three_wire;        /* data in is read on the MOSI line */
} EspQspiXfer;

struct EspQspiDevice {
    DeviceState parent_obj;
};

struct EspQspiDeviceClass {
    DeviceClass parent_class;
    void (*transfer)(EspQspiDevice *dev, const EspQspiXfer *xfer);
};

/* Attach the device that answers transactions of a TYPE_ESP32S3_GPSPI master */
void esp32s3_gpspi_attach(DeviceState *spi, EspQspiDevice *device);

/*
 * Fault injection: the next DMA TX transfer is cut short as on the chip when the GDMA falls
 * behind — the SPI stops with OUTFIFO_EMPTY_ERR, the device gets zeros and the GDMA channel is not
 * read (no TOTAL_EOF).
 */
void esp32s3_gpspi_cut_next(DeviceState *spi);
