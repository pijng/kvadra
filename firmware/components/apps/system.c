/* System: frame rate, memory, storage, battery, firmware; refreshed every second. */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "esp_timer.h"
#include "ui_kit.h"

enum { LINE_FPS, LINE_RAM, LINE_PSRAM, LINE_STORAGE, LINE_BATTERY, LINE_FIRMWARE, LINE_UPTIME, LINES };

#define ROW_H   40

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
    snprintf(buf, sizeof(buf), "%u КБ своб.", (unsigned)(st.free_internal / 1024));
    os_node_set_text(s_values[LINE_RAM], buf);
    snprintf(buf, sizeof(buf), "%u КБ своб.", (unsigned)(st.free_psram / 1024));
    os_node_set_text(s_values[LINE_PSRAM], buf);
    snprintf(buf, sizeof(buf), "%u / %u КБ", (unsigned)(st.storage_free / 1024), (unsigned)(st.storage_total / 1024));
    os_node_set_text(s_values[LINE_STORAGE], buf);
    if (st.battery_percent < 0) {
        snprintf(buf, sizeof(buf), "—");
    } else {
        snprintf(buf, sizeof(buf), "%d%%%s", st.battery_percent, st.charging ? ", заряжается" : "");
    }
    os_node_set_text(s_values[LINE_BATTERY], buf);
    snprintf(buf, sizeof(buf), OS_NAME " %.12s (%.8s)", st.firmware_version, st.firmware_slot);
    os_node_set_text(s_values[LINE_FIRMWARE], buf);
    snprintf(buf, sizeof(buf), "%02u:%02u:%02u", (unsigned)(up / 3600), (unsigned)(up / 60 % 60), (unsigned)(up % 60));
    os_node_set_text(s_values[LINE_UPTIME], buf);
}

static void create(os_node_t *root)
{
    static const char *const labels[LINES] = { "Кадры/с", "RAM", "PSRAM", "Хранилище", "Батарея", "Прошивка",
                                               "Работает" };
    os_node_t *page = kit_screen(root, "Система");
    os_node_rect(page, KIT_MARGIN, KIT_CONTENT_Y, OS_SCREEN_W - 2 * KIT_MARGIN, LINES * ROW_H + 8, 14, KIT_GROUP);
    for (int i = 0; i < LINES; i++) {
        const int y = KIT_CONTENT_Y + 4 + i * ROW_H + (ROW_H - 23) / 2;
        os_node_text(page, KIT_MARGIN + 16, y, OS_FONT_BODY, OS_ALIGN_LEFT, KIT_TEXT, labels[i]);
        s_values[i] = os_node_text(page, OS_SCREEN_W - KIT_MARGIN - 16, y, OS_FONT_BODY, OS_ALIGN_RIGHT, KIT_SECONDARY, "");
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
    .color = OS_RGB(88, 86, 214),
    .icon = OS_ICON_CHIP,
    .create = create,
    .destroy = destroy,
    .event = event,
};
