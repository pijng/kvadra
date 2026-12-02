/*
 * I2C peripherals of the Waveshare ESP32-S3-Touch-AMOLED-2.16 board.
 * Create with i2c_slave_create_simple(bus, TYPE_x, address).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#pragma once

#include "hw/qdev-core.h"

/* CST9220 touch controller, 0x5A */
#define TYPE_CST9220        "cst9220"
#define CST9220_ADDR        0x5A
#define CST9220_GPIO_INT    "int"    /* output, active low, idle high */
#define CST9220_GPIO_RESET  "reset"  /* input, active low (TP_RESET) */
/* Finger state in display coordinates (0..479, origin top-left of the picture). */
void cst9220_set_touch(DeviceState *dev, bool down, int x, int y);

/* AXP2101 PMU, 0x34 */
#define TYPE_AXP2101        "axp2101"
#define AXP2101_ADDR        0x34
void axp2101_press_pwr(DeviceState *dev, bool long_press);

/* PCF85063 RTC, 0x51 */
#define TYPE_PCF85063       "pcf85063"
#define PCF85063_ADDR       0x51

/* QMI8658 IMU, 0x6B */
#define TYPE_QMI8658        "qmi8658"
#define QMI8658_ADDR        0x6B

/* Audio codecs: register files only (no I2S in the emulator) */
#define TYPE_ES8311         "es8311"
#define ES8311_ADDR         0x18
#define TYPE_ES7210         "es7210"
#define ES7210_ADDR         0x40
