/*
 * AXP2101 PMU: battery (fuel gauge and charger state, every few seconds), the PWR key (its IRQ
 * line is not wired: the IRQ status is polled every 50 ms) and power off.
 */
#include <stdio.h>

#include "board.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "os_internal.h"

#define REG_STATUS2         0x01    /* [6:5] battery current direction: 01 = charging */
#define REG_COMMON_CFG      0x10    /* bit 0: power off */
#define REG_INTEN2          0x41
#define REG_INTSTS2         0x49    /* write 1 to clear */
#define PKEY_LONG           (1u << 2)
#define PKEY_SHORT          (1u << 3)
#define REG_BAT_PERCENT     0xA4
#define KEY_POLL_MS         50
#define BATTERY_MS          5000
#define BATTERY_FAST_MS     500     /* while the gauge has no reading yet */
#define BATTERY_FAST_TRIES  20      /* 10 s of patience before a 0 % reading is taken as real */

static const char *TAG = "os.power";
static i2c_master_dev_handle_t s_dev;
static volatile int s_percent = -1;
static volatile bool s_charging;
static volatile uint32_t s_keys;            /* PKEY_* presses not yet taken */

static bool reg_read(uint8_t reg, uint8_t *v)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, v, 1, 50) == ESP_OK;
}

static bool reg_write(uint8_t reg, uint8_t v)
{
    const uint8_t b[2] = { reg, v };
    return i2c_master_transmit(s_dev, b, 2, 50) == ESP_OK;
}

static void poll_keys(void)
{
    uint8_t st;
    if (reg_read(REG_INTSTS2, &st) && (st & (PKEY_LONG | PKEY_SHORT))) {
        reg_write(REG_INTSTS2, st & (PKEY_LONG | PKEY_SHORT));
        __atomic_or_fetch(&s_keys, st & (PKEY_LONG | PKEY_SHORT), __ATOMIC_RELAXED);
        frame_wake();       /* the UI loop idles while the screen is asleep */
    }
}

static void power_task(void *arg)
{
    (void)arg;
    uint8_t en;
    if (reg_read(REG_INTEN2, &en)) {
        reg_write(REG_INTEN2, en | PKEY_LONG | PKEY_SHORT);
    }
    int64_t last_pub_us = 0;
    bool have = false;          /* a reading has reached the UI */
    int fast_left = BATTERY_FAST_TRIES;
    int ticks = 0;              /* key polls left before the next battery read */
    for (;;) {
        poll_keys();
        if (ticks-- > 0) {
            vTaskDelay(pdMS_TO_TICKS(KEY_POLL_MS));
            continue;
        }
        ticks = BATTERY_MS / KEY_POLL_MS - 1;
        uint8_t pct = 0, st = 0;
        if (!reg_read(REG_BAT_PERCENT, &pct) || !reg_read(REG_STATUS2, &st)) {
            continue;
        }
        const int percent = pct > 100 ? 100 : pct;
        const bool charging = ((st >> 5) & 3) == 1;
        /* Right after a cold boot the gauge can answer 0 before it has a sample. A battery
         * that is not charging and reads 0 % is not really empty, so look again soon instead
         * of painting an empty icon; after 10 s take the reading at face value. */
        if (!have && !charging && percent == 0 && fast_left > 0) {
            fast_left--;
            ticks = BATTERY_FAST_MS / KEY_POLL_MS - 1;
            continue;
        }
        const int64_t now_us = esp_timer_get_time();
        const int delta = percent - s_percent;
        /* The first reading goes out at once, or the bar would stay blank until the charger
         * state changed. After that only real moves: the gauge jitters by a percent, and
         * while asleep every event wakes the UI loop. */
        if (!have || charging != s_charging || delta >= 2 || delta <= -2 || now_us - last_pub_us > 60000000) {
            have = true;
            last_pub_us = now_us;
            s_percent = percent;
            s_charging = charging;
            const os_event_t e = { .id = OS_EVT_BATTERY, .value = percent | (charging ? OS_BATTERY_CHARGING : 0) };
            os_publish(&e);
        }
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
        xTaskCreatePinnedToCoreWithCaps(power_task, "power", 3072, NULL, 2, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGW(TAG, "no battery monitor");
    }
}

void power_get(int *percent, bool *charging)
{
    *percent = s_percent;
    *charging = s_charging;
}

power_key_t power_take_key(void)
{
    const uint32_t k = __atomic_exchange_n(&s_keys, 0, __ATOMIC_RELAXED);
    return (k & PKEY_LONG) ? POWER_KEY_LONG : (k & PKEY_SHORT) ? POWER_KEY_SHORT : POWER_KEY_NONE;
}

void power_off(void)
{
    uint8_t v;
    if (s_dev && reg_read(REG_COMMON_CFG, &v)) {
        reg_write(REG_COMMON_CFG, v | 1);
    }
}

void power_dump(void)
{
    /* Charger state for bring-up: status, charge current/voltage settings, gauge, battery mV */
    static const uint8_t regs[] = { 0x00, 0x01, 0x18, 0x61, 0x62, 0x63, 0x64, 0x65, 0xA2, 0xA4 };
    for (size_t i = 0; i < sizeof(regs); i++) {
        uint8_t v = 0;
        const bool ok = s_dev && reg_read(regs[i], &v);
        printf("pmu %02x = %02x%s\n", regs[i], v, ok ? "" : " (read failed)");
    }
    uint8_t h = 0, l = 0;
    if (s_dev && reg_read(0x34, &h) && reg_read(0x35, &l)) {
        printf("pmu vbat = %d mV\n", ((h & 0x3F) << 8) | l);
    }
}
