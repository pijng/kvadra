#include "board.h"

#include <stddef.h>

#include "esp_log.h"

static const char *TAG = "board";

static i2c_master_bus_handle_t s_i2c_bus;

static const struct {
    uint8_t addr;
    const char *name;
} s_i2c_devices[] = {
    { BOARD_I2C_ADDR_CST9220,  "CST9220 touch" },
    { BOARD_I2C_ADDR_AXP2101,  "AXP2101 PMU" },
    { BOARD_I2C_ADDR_PCF85063, "PCF85063 RTC" },
    { BOARD_I2C_ADDR_QMI8658,  "QMI8658 IMU" },
    { BOARD_I2C_ADDR_ES8311,   "ES8311 codec" },
    { BOARD_I2C_ADDR_ES7210,   "ES7210 ADC" },
};

esp_err_t board_init(void)
{
    if (s_i2c_bus) {
        return ESP_OK;
    }

    const i2c_master_bus_config_t cfg = {
        .i2c_port = BOARD_I2C_PORT,
        .sda_io_num = BOARD_I2C_SDA,
        .scl_io_num = BOARD_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&cfg, &s_i2c_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C bus init failed: %s", esp_err_to_name(err));
        s_i2c_bus = NULL;
        return err;
    }

    for (size_t i = 0; i < sizeof(s_i2c_devices) / sizeof(s_i2c_devices[0]); i++) {
        err = i2c_master_probe(s_i2c_bus, s_i2c_devices[i].addr, 50);
        ESP_LOGI(TAG, "i2c 0x%02x %-14s %s", s_i2c_devices[i].addr, s_i2c_devices[i].name,
                 err == ESP_OK ? "present" : "absent");
    }
    return ESP_OK;
}

i2c_master_bus_handle_t board_i2c_bus(void)
{
    return s_i2c_bus;
}
