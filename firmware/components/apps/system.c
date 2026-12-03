/* System: frame rate, memory, storage, battery, firmware; refreshed every second. */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "esp_timer.h"
#include "ui_kit.h"

enum { LINE_FPS, LINE_RAM, LINE_PSRAM, LINE_STORAGE, LINE_BATTERY, LINE_FIRMWARE, LINE_UPTIME, LINES };

/* Two groups: performance (fps, memory), device (storage, battery, firmware, uptime) */
#define PERF_ROWS   3

static os_node_t *s_values[LINES];

static void refresh(void)
{
    if (!s_values[0]) {
        return;
    }
    os_status_t st;
    os_get_status(&st);
    const uint64_t up = (uint64_t)(esp_timer_get_time() / 1000000);
    char buf[40];

    snprintf(buf, sizeof(buf), "%.1f", (double)st.fps);
    os_node_set_text(s_values[LINE_FPS], buf);
    snprintf(buf, sizeof(buf), "%u КБ", (unsigned)(st.free_internal / 1024));
    os_node_set_text(s_values[LINE_RAM], buf);
    snprintf(buf, sizeof(buf), "%.1f МБ", st.free_psram / 1048576.0);
    os_node_set_text(s_values[LINE_PSRAM], buf);
    snprintf(buf, sizeof(buf), "%.1f МБ", st.storage_free / 1048576.0);
    os_node_set_text(s_values[LINE_STORAGE], buf);
    if (st.battery_percent < 0) {
        snprintf(buf, sizeof(buf), "—");
    } else {
        snprintf(buf, sizeof(buf), "%d%%%s", st.battery_percent, st.charging ? ", заряд" : "");
    }
    os_node_set_text(s_values[LINE_BATTERY], buf);
    snprintf(buf, sizeof(buf), "%.12s (%.8s)", st.firmware_version, st.firmware_slot);
    os_node_set_text(s_values[LINE_FIRMWARE], buf);
    snprintf(buf, sizeof(buf), "%02u:%02u:%02u", (unsigned)(up / 3600), (unsigned)(up / 60 % 60), (unsigned)(up % 60));
    os_node_set_text(s_values[LINE_UPTIME], buf);
}

static void create(os_node_t *root)
{
    static const char *const labels[LINES] = { "Кадры/с", "RAM своб.", "PSRAM своб.", "Хранилище", "Батарея",
                                               "Прошивка", "Работает" };
    os_node_t *page = kit_screen(root, "Система");
    const int y1 = KIT_CONTENT_Y, y2 = y1 + PERF_ROWS * KIT_ROW_H + KIT_SECTION_GAP;
    kit_caption(page, y1, "ПРОИЗВОДИТЕЛЬНОСТЬ");
    kit_group(page, y1, PERF_ROWS);
    kit_caption(page, y2, "УСТРОЙСТВО");
    kit_group(page, y2, LINES - PERF_ROWS);
    for (int i = 0; i < LINES; i++) {
        const int y = i < PERF_ROWS ? y1 + i * KIT_ROW_H : y2 + (i - PERF_ROWS) * KIT_ROW_H;
        s_values[i] = kit_value_row(page, y, labels[i], "");
    }
    refresh();
}

static void destroy(void)
{
    memset(s_values, 0, sizeof(s_values));
}

static void event(const os_event_t *e)
{
    if (e->id == OS_EVT_TIME_TICK) {
        refresh();
    }
}

const os_app_t app_system = {
    .id = "system",
    .name = "Система",
    .color = OS_COLOR_ACCENT,
    .icon = OS_ICON_CHIP,
    .create = create,
    .destroy = destroy,
    .event = event,
};
