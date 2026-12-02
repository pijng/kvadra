/* System time from the PCF85063 RTC at boot (UTC). */
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "board.h"
#include "esp_log.h"
#include "os_internal.h"

#define REG_SECONDS     0x04    /* seconds .. years, BCD */
#define SECONDS_OS      0x80    /* oscillator stopped: time not valid */

static const char *TAG = "os.clock";

static int bcd(uint8_t v)
{
    return (v >> 4) * 10 + (v & 0x0F);
}

void clock_init(void)
{
    i2c_master_dev_handle_t dev;
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BOARD_I2C_ADDR_PCF85063,
        .scl_speed_hz = BOARD_I2C_HZ,
    };
    if (!board_i2c_bus() || i2c_master_bus_add_device(board_i2c_bus(), &cfg, &dev) != ESP_OK) {
        ESP_LOGW(TAG, "no RTC");
        return;
    }
    const uint8_t reg = REG_SECONDS;
    uint8_t t[7];
    const esp_err_t err = i2c_master_transmit_receive(dev, &reg, 1, t, sizeof(t), 50);
    i2c_master_bus_rm_device(dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RTC read failed: %s", esp_err_to_name(err));
        return;
    }
    if (t[0] & SECONDS_OS) {
        ESP_LOGW(TAG, "RTC lost power: time not set");
        return;
    }
    struct tm tm = {
        .tm_sec = bcd(t[0] & 0x7F),
        .tm_min = bcd(t[1] & 0x7F),
        .tm_hour = bcd(t[2] & 0x3F),
        .tm_mday = bcd(t[3] & 0x3F),
        .tm_mon = bcd(t[5] & 0x1F) - 1,
        .tm_year = bcd(t[6]) + 100,
    };
    setenv("TZ", "UTC0", 1);
    tzset();
    const struct timeval tv = { .tv_sec = mktime(&tm) };
    settimeofday(&tv, NULL);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    ESP_LOGI(TAG, "time from RTC: %s UTC", buf);
}
