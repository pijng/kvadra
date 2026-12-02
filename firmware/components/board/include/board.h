/*
 * Waveshare ESP32-S3-Touch-AMOLED-2.16: pin map and shared board resources.
 */
#pragma once

#include "esp_err.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Display: CO5300, 480x480 AMOLED over QSPI (SPI2). LCD_TE is not wired. */
#define BOARD_LCD_WIDTH         480
#define BOARD_LCD_HEIGHT        480
#define BOARD_LCD_SPI_HOST      SPI2_HOST
#define BOARD_LCD_SIO0          GPIO_NUM_4
#define BOARD_LCD_SIO1          GPIO_NUM_5
#define BOARD_LCD_SIO2          GPIO_NUM_6
#define BOARD_LCD_SIO3          GPIO_NUM_7
#define BOARD_LCD_SCLK          GPIO_NUM_38
#define BOARD_LCD_CS            GPIO_NUM_12
#define BOARD_LCD_RESET         GPIO_NUM_39

/* Shared I2C bus */
#define BOARD_I2C_PORT          I2C_NUM_0
#define BOARD_I2C_SDA           GPIO_NUM_15
#define BOARD_I2C_SCL           GPIO_NUM_14
#define BOARD_I2C_HZ            400000

/* I2C 7-bit addresses */
#define BOARD_I2C_ADDR_CST9220  0x5A    /* touch */
#define BOARD_I2C_ADDR_AXP2101  0x34    /* PMU */
#define BOARD_I2C_ADDR_PCF85063 0x51    /* RTC */
#define BOARD_I2C_ADDR_QMI8658  0x6B    /* IMU */
#define BOARD_I2C_ADDR_ES8311   0x18    /* audio codec (DAC) */
#define BOARD_I2C_ADDR_ES7210   0x40    /* audio ADC */

/* Touch: CST9220 */
#define BOARD_TP_INT            GPIO_NUM_11     /* active low */
#define BOARD_TP_RESET          GPIO_NUM_40     /* active low */

/* RTC / IMU interrupts */
#define BOARD_RTC_INT           GPIO_NUM_13
#define BOARD_IMU_INT1          GPIO_NUM_17
#define BOARD_IMU_INT2          GPIO_NUM_21

/* microSD (SPI mode) */
#define BOARD_SD_MOSI           GPIO_NUM_1
#define BOARD_SD_SCK            GPIO_NUM_2
#define BOARD_SD_MISO           GPIO_NUM_3
#define BOARD_SD_CS             GPIO_NUM_41

/* Audio (I2S) */
#define BOARD_I2S_MCLK          GPIO_NUM_42
#define BOARD_I2S_SCLK          GPIO_NUM_9
#define BOARD_I2S_LRCK          GPIO_NUM_45
#define BOARD_I2S_DSDIN         GPIO_NUM_8      /* ESP32 -> ES8311 */
#define BOARD_I2S_ASDOUT        GPIO_NUM_10     /* ES7210 -> ESP32 */
#define BOARD_PA_CTRL           GPIO_NUM_46     /* speaker amplifier enable */

/* Misc */
#define BOARD_SYS_OUT           GPIO_NUM_16
#define BOARD_BOOT_BUTTON       GPIO_NUM_0      /* active low */
#define BOARD_UART0_TX          GPIO_NUM_43
#define BOARD_UART0_RX          GPIO_NUM_44
#define BOARD_FREE_GPIO         GPIO_NUM_18

/*
 * Create the shared I2C master bus and probe the expected devices.
 * Missing devices are logged, never fatal. Idempotent.
 */
esp_err_t board_init(void);

/* Shared I2C master bus; NULL before board_init() succeeded. */
i2c_master_bus_handle_t board_i2c_bus(void);

#ifdef __cplusplus
}
#endif
