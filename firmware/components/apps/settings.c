/*
 * Settings, iOS style: a list of sections, each opens its own screen (kit_nav). The values on the
 * list follow the settings (also when changed in Control Center).
 */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "ui_kit.h"

#define Y0              KIT_CONTENT_Y
#define ROW(i)          (Y0 + (i) * KIT_ROW_H)
/* Экран: brightness, auto-lock (with a two-line footer), always-on display */
#define AUTOLOCK_Y      (ROW(1) + KIT_SECTION_GAP)
#define AOD_Y           (AUTOLOCK_Y + KIT_ROW_H + KIT_SECTION_GAP + 48)   /* + the footer */

/* iOS settings plaque colours (exact in RGB565) */
#define PLAQUE_BLUE     OS_RGB(0, 120, 248)
#define PLAQUE_INDIGO   OS_COLOR_ACCENT
#define PLAQUE_GREY     OS_RGB(136, 136, 144)
#define PLAQUE_RED      OS_RGB(248, 56, 80)
#define PLAQUE_ORANGE   OS_RGB(248, 152, 8)

static const struct {
    int seconds;
    const char *name;
} AUTOLOCK[] = { { 30, "30 секунд" }, { 60, "1 минута" }, { 120, "2 минуты" }, { 300, "5 минут" }, { 0, "Никогда" } };
#define AUTOLOCK_N      (int)(sizeof(AUTOLOCK) / sizeof(AUTOLOCK[0]))

static struct {
    kit_nav_t nav;
    /* list values */
    os_node_t *wifi_value, *bt_value;
    /* open subscreens (NULL when closed) */
    kit_switch_t wifi, bt, mic, aod;
    os_node_t *bright, *volume, *autolock_value;
    os_node_t *check[AUTOLOCK_N];
} s;

static const char *autolock_name(void)
{
    const int v = os_setting_get(OS_SETTING_AUTOLOCK, OS_AUTOLOCK_DEFAULT);
    for (int i = 0; i < AUTOLOCK_N; i++) {
        if (AUTOLOCK[i].seconds == v) {
            return AUTOLOCK[i].name;
        }
    }
    return "";
}

static void refresh(void)
{
    const bool wifi = os_setting_get(OS_SETTING_WIFI, 0), bt = os_setting_get(OS_SETTING_BT, 0);
    os_node_set_text(s.wifi_value, wifi ? "Вкл." : "Выкл.");
    os_node_set_text(s.bt_value, bt ? "Вкл." : "Выкл.");
    kit_switch_set(&s.wifi, wifi, Y0);
    kit_switch_set(&s.bt, bt, Y0);
    kit_switch_set(&s.mic, os_setting_get(OS_SETTING_MIC, 1), ROW(1));
    kit_switch_set(&s.aod, os_setting_get(OS_SETTING_AOD, 1), AOD_Y);
    os_slider_set(s.bright, os_setting_get(OS_SETTING_BRIGHTNESS, OS_BRIGHTNESS_DEFAULT));
    os_slider_set(s.volume, os_setting_get(OS_SETTING_VOLUME, OS_VOLUME_DEFAULT));
    if (s.autolock_value) {
        os_node_set_text(s.autolock_value, autolock_name());
    }
    const int v = os_setting_get(OS_SETTING_AUTOLOCK, OS_AUTOLOCK_DEFAULT);
    for (int i = 0; i < AUTOLOCK_N; i++) {
        if (s.check[i]) {
            os_node_set_visible(s.check[i], AUTOLOCK[i].seconds == v);
        }
    }
}

/* ---- rows ---- */

static void slider_changed(os_node_t *slider, int value, void *ctx)
{
    (void)slider;
    os_setting_set((const char *)ctx, value);
}

static void switch_tap(os_node_t *node, void *ctx)
{
    (void)node;
    const char *key = ctx;
    os_setting_set(key, !os_setting_get(key, !strcmp(key, OS_SETTING_MIC) || !strcmp(key, OS_SETTING_AOD)));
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

/* ---- screens ---- */

static void wifi_closed(void)
{
    s.wifi = (kit_switch_t){ 0 };
}

static void open_wifi(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_node_t *page = kit_nav_push(&s.nav, "Wi-Fi", wifi_closed);
    kit_group(page, Y0, 1);
    switch_row(page, Y0, "Wi-Fi", &s.wifi, OS_SETTING_WIFI);
    kit_footer(page, ROW(1), "Список сетей и подключение", "появятся вместе со связью.");
    refresh();
}

static void bt_closed(void)
{
    s.bt = (kit_switch_t){ 0 };
}

static void open_bt(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_node_t *page = kit_nav_push(&s.nav, "Bluetooth", bt_closed);
    kit_group(page, Y0, 1);
    switch_row(page, Y0, "Bluetooth", &s.bt, OS_SETTING_BT);
    kit_footer(page, ROW(1), "Устройство видно другим как Kvadra.", NULL);
    refresh();
}

static void autolock_closed(void)
{
    memset(s.check, 0, sizeof(s.check));
}

static void autolock_tap(os_node_t *node, void *ctx)
{
    (void)node;
    os_setting_set(OS_SETTING_AUTOLOCK, (int32_t)(intptr_t)ctx);
}

static void open_autolock(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_node_t *page = kit_nav_push(&s.nav, "Автоблокировка", autolock_closed);
    kit_group(page, Y0, AUTOLOCK_N);
    for (int i = 0; i < AUTOLOCK_N; i++) {
        s.check[i] = kit_choice_row(page, ROW(i), AUTOLOCK[i].name, false, autolock_tap,
                                    (void *)(intptr_t)AUTOLOCK[i].seconds);
    }
    refresh();
}

static void display_closed(void)
{
    s.bright = s.autolock_value = NULL;
    s.aod = (kit_switch_t){ 0 };
}

static void open_display(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_node_t *page = kit_nav_push(&s.nav, "Экран", display_closed);
    kit_caption(page, Y0, "ЯРКОСТЬ");
    kit_group(page, Y0, 1);
    s.bright = slider_row(page, Y0, OS_ICON_SUN_SMALL, OS_ICON_SUN_LARGE, 10, 255,
                          os_setting_get(OS_SETTING_BRIGHTNESS, OS_BRIGHTNESS_DEFAULT), OS_SETTING_BRIGHTNESS);
    kit_group(page, AUTOLOCK_Y, 1);
    s.autolock_value = kit_nav_row(page, AUTOLOCK_Y, OS_ICON_COUNT, 0, "Автоблокировка", autolock_name(), open_autolock,
                                   NULL);
    kit_footer(page, AUTOLOCK_Y + KIT_ROW_H, "Экран блокируется, если его", "не трогать столько времени.");
    kit_group(page, AOD_Y, 1);
    switch_row(page, AOD_Y, "Всегда вкл. экран", &s.aod, OS_SETTING_AOD);
    kit_footer(page, AOD_Y + KIT_ROW_H, "Заблокированный экран показывает", "время тусклым серым, а не гаснет.");
    refresh();
}

static void sound_closed(void)
{
    s.volume = NULL;
    s.mic = (kit_switch_t){ 0 };
}

static void open_sound(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_node_t *page = kit_nav_push(&s.nav, "Звук", sound_closed);
    kit_group(page, Y0, 2);
    s.volume = slider_row(page, Y0, OS_ICON_SPEAKER_SMALL, OS_ICON_SPEAKER_LARGE, 0, 100,
                          os_setting_get(OS_SETTING_VOLUME, OS_VOLUME_DEFAULT), OS_SETTING_VOLUME);
    switch_row(page, ROW(1), "Микрофон", &s.mic, OS_SETTING_MIC);
    kit_footer(page, ROW(2), "Без микрофона голосовой помощник", "не слышит команды.");
    refresh();
}

static void open_about(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_node_t *page = kit_nav_push(&s.nav, "Об устройстве", NULL);
    os_status_t st;
    os_get_status(&st);
    char version[32], storage[64];
    snprintf(version, sizeof(version), OS_NAME " %s", st.firmware_version);
    snprintf(storage, sizeof(storage), "%.1f / %.1f МБ", st.storage_free / 1048576.0, st.storage_total / 1048576.0);
    const char *const rows[][2] = {
        { "Система", version }, { "Экран", "480×480 AMOLED" }, { "Процессор", "ESP32-S3" },
        { "Память", "512 КБ + 8 МБ" }, { "Флеш", "16 МБ" }, { "Свободно", storage },
    };
    const int n = sizeof(rows) / sizeof(rows[0]);
    kit_group(page, Y0, n);
    for (int i = 0; i < n; i++) {
        kit_value_row(page, ROW(i), rows[i][0], rows[i][1]);
    }
}

static void create(os_node_t *root)
{
    os_node_t *page = kit_nav_root(&s.nav, root, "Настройки");
    /* The section list starts right under the large title (no captions on it) */
    const int y1 = KIT_LIST_Y;
    kit_group(page, y1, 2);
    s.wifi_value = kit_nav_row(page, y1, OS_ICON_ROW_WIFI, PLAQUE_BLUE, "Wi-Fi", "", open_wifi, NULL);
    s.bt_value = kit_nav_row(page, y1 + KIT_ROW_H, OS_ICON_ROW_BT, PLAQUE_BLUE, "Bluetooth", "", open_bt, NULL);
    const int y2 = y1 + 2 * KIT_ROW_H + OS_SPACE_L;
    kit_group(page, y2, 2);
    kit_nav_row(page, y2, OS_ICON_ROW_DISPLAY, PLAQUE_INDIGO, "Экран", "", open_display, NULL);
    kit_nav_row(page, y2 + KIT_ROW_H, OS_ICON_ROW_SOUND, PLAQUE_RED, "Звук", "", open_sound, NULL);
    const int y3 = y2 + 2 * KIT_ROW_H + OS_SPACE_L;
    kit_group(page, y3, 1);
    kit_nav_row(page, y3, OS_ICON_ROW_INFO, PLAQUE_GREY, "Об устройстве", "", open_about, NULL);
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

static bool back_gesture(os_back_phase_t phase, int dx)
{
    return kit_nav_gesture(&s.nav, phase, dx);
}

const os_app_t app_settings = {
    .id = "settings",
    .name = "Настройки",
    .color = OS_RGB(96, 96, 104),   /* iOS Settings grey */
    .icon = OS_ICON_GEAR,
    .create = create,
    .destroy = destroy,
    .event = event,
    .back_gesture = back_gesture,
};
