/* Battery monitor: AXP2101 fuel gauge and charger state, polled every few seconds. */
#include "board.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "os_internal.h"

#define REG_STATUS2         0x01    /* [6:5] battery current direction: 01 = charging */
#define REG_BAT_PERCENT     0xA4
#define POLL_MS             5000

static const char *TAG = "os.power";
static i2c_master_dev_handle_t s_dev;
static volatile int s_percent = -1;
static volatile bool s_charging;

static void power_task(void *arg)
{
    (void)arg;
    for (;;) {
        uint8_t reg = REG_BAT_PERCENT, pct = 0, st = 0;
        if (i2c_master_transmit_receive(s_dev, &reg, 1, &pct, 1, 50) == ESP_OK) {
            reg = REG_STATUS2;
            if (i2c_master_transmit_receive(s_dev, &reg, 1, &st, 1, 50) == ESP_OK) {
                const int percent = pct > 100 ? 100 : pct;
                const bool charging = ((st >> 5) & 3) == 1;
                if (percent != s_percent || charging != s_charging) {
                    s_percent = percent;
                    s_charging = charging;
                    const os_event_t e = { .id = OS_EVT_BATTERY, .value = percent | (charging ? OS_BATTERY_CHARGING : 0) };
                    os_publish(&e);
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

void power_start(void)
{
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BOARD_I2C_ADDR_AXP2101,
        .scl_speed_hz = BOARD_I2C_HZ,
    };
    if (!board_i2c_bus() || i2c_master_bus_add_device(board_i2c_bus(), &cfg, &s_dev) != ESP_OK ||
        xTaskCreatePinnedToCore(power_task, "power", 3072, NULL, 2, NULL, 0) != pdPASS) {
        ESP_LOGW(TAG, "no battery monitor");
    }
}

void power_get(int *percent, bool *charging)
{
    *percent = s_percent;
    *charging = s_charging;
}
