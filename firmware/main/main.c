/* Board bring-up, then the system layer (components/os) with the built-in apps. */
#include <stdio.h>
#include <stdlib.h>

#include "apps.h"
#include "board.h"
#include "co5300.h"
#include "cst9220.h"
#include "esp_log.h"
#include "os.h"
#include "wasm_apps.h"

static const char *TAG = "main";

void app_main(void)
{
    const esp_err_t board_err = board_init();

    co5300_config_t lcd = CO5300_CONFIG_DEFAULT();
    /* 32-row bands: 30 KB, under the 32 KB DMA transaction limit */
    lcd.band_rows = 32;
    ESP_ERROR_CHECK(co5300_init(&lcd));
    uint8_t id[3] = { 0 };
    if (co5300_read_id(id) != ESP_OK) {
        ESP_LOGW(TAG, "panel id read failed");
    }

    const bool touch_ok = board_err == ESP_OK && cst9220_init(board_i2c_bus()) == ESP_OK;

    /* Parsed by tools/emu_smoke.py */
    printf("BOOT ok panel_id=%02x%02x%02x touch=%s\n", id[0], id[1], id[2], touch_ok ? "ok" : "missing");
    fflush(stdout);

    static const os_app_t *const apps[] = { &app_launcher, &app_settings, &app_system };
    const os_config_t os = {
        .apps = apps,
        .napps = sizeof(apps) / sizeof(apps[0]),
        .home = "launcher",
        .storage_ready = wasm_apps_load,    /* installed (WASM) apps from /storage/apps */
    };
    if (os_start(&os) != ESP_OK) {
        ESP_LOGE(TAG, "system start failed");
        abort();
    }
}
