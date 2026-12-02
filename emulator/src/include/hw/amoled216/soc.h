/*
 * ESP32-S3 peripherals added for the Waveshare ESP32-S3-Touch-AMOLED-2.16 emulator,
 * and the board hook called from the esp32s3 machine.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#pragma once

#include "hw/qdev-core.h"
#include "hw/boards.h"

/* GPIO + IO_MUX (sysbus mmio 0: GPIO at DR_REG_GPIO_BASE, mmio 1: IO_MUX at DR_REG_IO_MUX_BASE, irq 0: CPU int) */
#define TYPE_ESP32S3_GPIO_FULL "esp32s3.gpio-full"
#define ESP32S3_GPIO_NUM       49
#define ESP32S3_GPIO_SIG_COUNT 256
/* 49 inputs: pad level driven from outside the chip (board devices). Undriven pads follow the IO_MUX pull. */
#define ESP32S3_GPIO_PIN_IN    "pin-in"
/* 49 outputs: pad level driven by the chip; raised/lowered whenever it changes. Released pads read 1. */
#define ESP32S3_GPIO_PIN_OUT   "pin-out"
/* 256 inputs: peripheral output signals (gpio_sig_map.h *_OUT_IDX) routed to pads by FUNCn_OUT_SEL_CFG */
#define ESP32S3_GPIO_SIG_IN    "periph-sig"

/* GPSPI2/GPSPI3 master (sysbus mmio 0, irq 0). Link property "gdma", uint32 "gdma-periph" (GdmaPeripheral). */
#define TYPE_ESP32S3_GPSPI     "esp32s3.gpspi"
/* Output: level of the controller's CS0 signal (FSPICS0_OUT_IDX for SPI2) */
#define ESP32S3_GPSPI_CS0      "cs0"

/* I2C controller (sysbus mmio 0, irq 0, child bus "i2c") */
#define TYPE_ESP32S3_I2C       "esp32s3.i2c"
#define ESP32S3_I2C_MMIO_SIZE  0x200

#define TYPE_ESP32S3_AMOLED216_MACHINE MACHINE_TYPE_NAME("esp32s3-amoled216")

typedef struct Amoled216SocLinks {
    DeviceState *gpio;
    DeviceState *spi2;
    DeviceState *i2c0;
    DeviceState *i2c1;
} Amoled216SocLinks;

bool amoled216_is_board(MachineState *machine);
void amoled216_board_init(MachineState *machine, const Amoled216SocLinks *soc);
