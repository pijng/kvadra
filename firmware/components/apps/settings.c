/* Settings: display, sound, connections (the same settings as Control Center) and device info. */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "ui_kit.h"

#define DISPLAY_Y       KIT_CONTENT_Y
#define SOUND_Y         (DISPLAY_Y + KIT_ROW_H + KIT_SECTION_GAP)
#define VOLUME_Y        SOUND_Y
#define MIC_Y           (SOUND_Y + KIT_ROW_H)
#define RADIO_Y         (MIC_Y + KIT_ROW_H + KIT_SECTION_GAP)
#define WIFI_Y          RADIO_Y
#define BT_Y            (RADIO_Y + KIT_ROW_H)
#define ABOUT_Y         (BT_Y + KIT_ROW_H + KIT_SECTION_GAP)

static struct {
    os_node_t *bright, *volume;
    kit_switch_t mic, wifi, bt;
} s;

static void refresh(void)
{
    os_slider_set(s.bright, os_setting_get(OS_SETTING_BRIGHTNESS, OS_BRIGHTNESS_DEFAULT));
    os_slider_set(s.volume, os_setting_get(OS_SETTING_VOLUME, OS_VOLUME_DEFAULT));
    kit_switch_set(&s.mic, os_setting_get(OS_SETTING_MIC, 1), MIC_Y);
    kit_switch_set(&s.wifi, os_setting_get(OS_SETTING_WIFI, 0), WIFI_Y);
    kit_switch_set(&s.bt, os_setting_get(OS_SETTING_BT, 0), BT_Y);
}

static void slider_changed(os_node_t *slider, int value, void *ctx)
{
    (void)slider;
    os_setting_set((const char *)ctx, value);
}

static void switch_tap(os_node_t *node, void *ctx)
{
    (void)node;
    const char *key = ctx;
    os_setting_set(key, !os_setting_get(key, !strcmp(key, OS_SETTING_MIC)));
}

/* Whole row is the tap target, like iOS */
static void switch_row(os_node_t *page, int y, const char *label, kit_switch_t *sw, const char *key)
{
    os_node_t *row = os_node_rect(page, KIT_MARGIN, y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, 0, KIT_GROUP);
    os_node_set_opacity(row, 0);
    os_node_on_tap(row, switch_tap, (void *)key);
    kit_label(page, y, label);
    kit_switch(page, y, sw);
}

/* Slider row: small icon — slider — large icon */
static os_node_t *slider_row(os_node_t *page, int y, os_icon_t small, os_icon_t large, int min, int max, int value,
                             const char *key)
{
    const int mid = y + KIT_ROW_H / 2, x0 = KIT_MARGIN + KIT_INSET, x1 = OS_SCREEN_W - KIT_MARGIN - KIT_INSET;
    int sw, sh, lw, lh;
    os_icon_size(small, &sw, &sh);
    os_icon_size(large, &lw, &lh);
    os_node_icon(page, x0, mid - sh / 2, small, KIT_SECONDARY);
    os_node_icon(page, x1 - lw, mid - lh / 2, large, KIT_SECONDARY);
    const int sx = x0 + sw + OS_SPACE_M;
    return os_node_slider(page, sx, mid, x1 - lw - OS_SPACE_M - sx, min, max, value, slider_changed, (void *)key);
}

/* "About" rows: what this device is */
static void about(os_node_t *page, int y)
{
    os_status_t st;
    os_get_status(&st);
    char version[32], storage[64];
    snprintf(version, sizeof(version), OS_NAME " %s", st.firmware_version);
    snprintf(storage, sizeof(storage), "%.1f / %.1f МБ", st.storage_free / 1048576.0, st.storage_total / 1048576.0);
    const char *const rows[][2] = {
        { "Система", version },
        { "Экран", "480×480 AMOLED" },
        { "Процессор", "ESP32-S3" },
        { "Память", "512 КБ + 8 МБ" },
        { "Флеш", "16 МБ" },
        { "Свободно", storage },
    };
    const int n = sizeof(rows) / sizeof(rows[0]);
    kit_caption(page, y, "ОБ УСТРОЙСТВЕ");
    kit_group(page, y, n);
    for (int i = 0; i < n; i++) {
        kit_value_row(page, y + i * KIT_ROW_H, rows[i][0], rows[i][1]);
    }
}

static void create(os_node_t *root)
{
    os_node_t *page = kit_screen(root, "Настройки");

    kit_caption(page, DISPLAY_Y, "ЯРКОСТЬ");
    kit_group(page, DISPLAY_Y, 1);
    s.bright = slider_row(page, DISPLAY_Y, OS_ICON_SUN_SMALL, OS_ICON_SUN_LARGE, 10, 255,
                          os_setting_get(OS_SETTING_BRIGHTNESS, OS_BRIGHTNESS_DEFAULT), OS_SETTING_BRIGHTNESS);

    kit_caption(page, SOUND_Y, "ЗВУК");
    kit_group(page, SOUND_Y, 2);
    s.volume = slider_row(page, VOLUME_Y, OS_ICON_SPEAKER_SMALL, OS_ICON_SPEAKER_LARGE, 0, 100,
                          os_setting_get(OS_SETTING_VOLUME, OS_VOLUME_DEFAULT), OS_SETTING_VOLUME);
    switch_row(page, MIC_Y, "Микрофон", &s.mic, OS_SETTING_MIC);

    kit_caption(page, RADIO_Y, "СВЯЗЬ");
    kit_group(page, RADIO_Y, 2);
    switch_row(page, WIFI_Y, "Wi-Fi", &s.wifi, OS_SETTING_WIFI);
    switch_row(page, BT_Y, "Bluetooth", &s.bt, OS_SETTING_BT);

    about(page, ABOUT_Y);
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
    .color = OS_RGB(96, 96, 104),   /* iOS Settings grey */
    .icon = OS_ICON_GEAR,
    .create = create,
    .destroy = destroy,
    .event = event,
};
