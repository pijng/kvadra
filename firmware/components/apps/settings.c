/* Settings: brightness, Wi-Fi and Bluetooth (the same settings as the quick settings shade). */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "ui_kit.h"

#define CAPTION_Y       (KIT_CONTENT_Y - 6)
#define BRIGHT_Y        (KIT_CONTENT_Y + 18)
#define RADIO_Y         (BRIGHT_Y + KIT_ROW_H + 22)
#define WIFI_Y          RADIO_Y
#define BT_Y            (RADIO_Y + KIT_ROW_H)
#define SUN_SMALL       18
#define SUN_LARGE       26
#define SLIDER_X        (KIT_MARGIN + 16 + SUN_SMALL + 12)
#define SLIDER_W        (OS_SCREEN_W - 2 * SLIDER_X)
#define BRIGHT_MIN      10
#define BRIGHT_MAX      255

static struct {
    os_node_t *bright;
    kit_switch_t wifi, bt;
} s;

static void refresh(void)
{
    os_slider_set(s.bright, os_setting_get(OS_SETTING_BRIGHTNESS, OS_BRIGHTNESS_DEFAULT));
    kit_switch_set(&s.wifi, os_setting_get(OS_SETTING_WIFI, 0), WIFI_Y);
    kit_switch_set(&s.bt, os_setting_get(OS_SETTING_BT, 0), BT_Y);
}

static void bright_changed(os_node_t *slider, int value, void *ctx)
{
    (void)slider;
    (void)ctx;
    os_setting_set(OS_SETTING_BRIGHTNESS, value);
}

static void switch_tap(os_node_t *node, void *ctx)
{
    (void)node;
    const char *key = ctx;
    os_setting_set(key, !os_setting_get(key, 0));
}

/* Whole row is the tap target, like iOS */
static void switch_row(os_node_t *root, int y, const char *label, kit_switch_t *sw, const char *key)
{
    os_node_t *row = os_node_rect(root, KIT_MARGIN, y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, 0, KIT_GROUP);
    os_node_set_opacity(row, 0);
    os_node_on_tap(row, switch_tap, (void *)key);
    kit_label(root, y, label);
    kit_switch(root, y, sw);
}

/* "About" rows: what this device is */
static void about(os_node_t *page, int y)
{
    os_status_t st;
    os_get_status(&st);
    char version[32], storage[64];
    snprintf(version, sizeof(version), OS_NAME " %s", st.firmware_version);
    snprintf(storage, sizeof(storage), "свободно %.1f из %.1f МБ", st.storage_free / 1048576.0,
             st.storage_total / 1048576.0);
    const char *const rows[][2] = {
        { "Система", version },
        { "Плата", "Waveshare AMOLED 2.16" },
        { "Экран", "480×480, AMOLED" },
        { "Процессор", "ESP32-S3, 2 × 240 МГц" },
        { "Память", "512 КБ + 8 МБ" },
        { "Флеш", "16 МБ" },
        { "Хранилище", storage },
    };
    const int n = sizeof(rows) / sizeof(rows[0]);
    os_node_text(page, KIT_MARGIN + 16, y - 24, OS_FONT_CAPTION, OS_ALIGN_LEFT, KIT_SECONDARY, "ОБ УСТРОЙСТВЕ");
    kit_group(page, y, n);
    for (int i = 0; i < n; i++) {
        kit_value_row(page, y + i * KIT_ROW_H, rows[i][0], rows[i][1]);
    }
}

static void create(os_node_t *root)
{
    os_node_t *page = kit_screen(root, "Настройки");

    /* Brightness: section caption, then dim sun — slider — bright sun */
    os_node_text(page, KIT_MARGIN + 16, CAPTION_Y, OS_FONT_CAPTION, OS_ALIGN_LEFT, KIT_SECONDARY, "ЯРКОСТЬ");
    kit_group(page, BRIGHT_Y, 1);
    const int mid = BRIGHT_Y + KIT_ROW_H / 2;
    os_node_icon(page, KIT_MARGIN + 16, mid - SUN_SMALL / 2, OS_ICON_SUN_SMALL, KIT_SECONDARY);
    os_node_icon(page, OS_SCREEN_W - KIT_MARGIN - 16 - SUN_LARGE + 4, mid - SUN_LARGE / 2, OS_ICON_SUN_LARGE,
                 KIT_SECONDARY);
    s.bright = os_node_slider(page, SLIDER_X, mid, SLIDER_W, BRIGHT_MIN, BRIGHT_MAX,
                              os_setting_get(OS_SETTING_BRIGHTNESS, OS_BRIGHTNESS_DEFAULT), bright_changed, NULL);

    kit_group(page, RADIO_Y, 2);
    switch_row(page, WIFI_Y, "Wi-Fi", &s.wifi, OS_SETTING_WIFI);
    switch_row(page, BT_Y, "Bluetooth", &s.bt, OS_SETTING_BT);

    about(page, BT_Y + KIT_ROW_H + 46);

    refresh();
}

static void destroy(void)
{
    memset(&s, 0, sizeof(s));
}

static void event(const os_event_t *e)
{
    if (e->id == OS_EVT_SETTING_CHANGED) {
        refresh();
    }
}

const os_app_t app_settings = {
    .id = "settings",
    .name = "Настройки",
    .color = OS_RGB(99, 99, 102),
    .icon = OS_ICON_GEAR,
    .create = create,
    .destroy = destroy,
    .event = event,
};
