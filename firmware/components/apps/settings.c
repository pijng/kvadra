/*
 * Settings, iOS style: a list of sections, each opens its own screen (kit_nav). The values on the
 * list follow the settings (also when changed in Control Center).
 */
#include <stdio.h>
#include <string.h>

#include "apps.h"
#include "esp_timer.h"
#include "ui_kit.h"

#define Y0              KIT_CONTENT_Y
#define ROW(i)          (Y0 + (i) * KIT_ROW_H)
/* Экран: brightness, auto-lock (with a two-line footer), always-on display */
#define AUTOLOCK_Y      (ROW(1) + KIT_SECTION_GAP)
#define AOD_Y           (AUTOLOCK_Y + KIT_ROW_H + KIT_SECTION_GAP + 48)   /* + the footer */
/* The AOD footer is two lines: the next group starts like the one above (section gap + footer) */
#define SAVER_Y         (AOD_Y + KIT_ROW_H + KIT_SECTION_GAP + 48)

/* Wi-Fi and Bluetooth screens: the radio services own the lists; the app only draws them */
#define WIFI_NETS_MAX       12
#define WIFI_SCAN_MAX       24          /* scan buffer; the list shows 12 without the current net */
#define WIFI_SCAN_EVERY_S   10
#define WIFI_SCAN_TIMEOUT_S 8
#define BT_DEV_MAX          16
#define BT_SCAN_S           8
#define BT_SCAN_TIMEOUT_S   10
#define BT_WAIT_S           2           /* address still empty this long after opening: no radio */
#define TEXT_MAX            96

enum { WIFI_D_SSID, WIFI_D_IP, WIFI_D_SIGNAL, WIFI_D_MAC, WIFI_D_LINES };

/* Экран «Система»: версия и обновление, затем две карточки с графиками за последние 60 с */
#define SYS_VER_ROWS    2               /* версия, обновление */
#define SYS_PERF_ROWS   3               /* fps, RAM, PSRAM */
#define SYS_DEV_ROWS    4               /* storage, battery, firmware, uptime */
#define MEM_POINTS      60
#define CHART_H         96
#define CHART_INSET     12
#define CHART_TOP       10
#define CHART_CAPTION   25              /* OS_FONT_CAPTION line height */
#define CHART_GAP       7
#define CHART_BOTTOM    12
#define CHART_CARD_H    (CHART_TOP + CHART_CAPTION + CHART_GAP + CHART_H + CHART_BOTTOM)
#define CHART_GAP_Y     20

/* Экран «Обновление»: две строки версий, превью заметок к релизу, строка «Что нового»,
 * кнопка и полоса загрузки */
#define OTA_NOTES_LINES 3               /* preview lines on the screen; the rest is on «Что нового» */
#define OTA_NOTES_TEXT_MAX 2048         /* the body ota.c keeps as-is (OTA_NOTES_MAX) */
#define OTA_LINE_EXTRA  8               /* «• » instead of «- »: a couple of bytes per line */
#define OTA_BAR_H       8

/* Экран «Ассистент»: карточка адреса и PIN, пока сервер настройки запущен */
#define ASSIST_CARD_H   254
#define ASSIST_ROWS     3               /* Состояние: Relay, ChatGPT, Сертификат — one rounded group */
/* Переключатель и его пояснение сверху, затем состояние и настройка с компьютера */
#define ASSIST_Y        KIT_CONTENT_Y
#define ASSIST_FOOTER_H 72              /* two-line footer + the gap the next caption needs */
#define ASSIST_STATE_Y  (ASSIST_Y + KIT_ROW_H + ASSIST_FOOTER_H + KIT_SECTION_GAP)

enum { SYS_FPS, SYS_RAM, SYS_PSRAM, SYS_STORAGE, SYS_BATTERY, SYS_FIRMWARE, SYS_UPTIME, SYS_LINES };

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
    os_node_t *wifi_value, *bt_value, *assist_value, *weather_value;
    /* «Погода» screen (NULL when it is not open) */
    os_node_t *wx_city_value, *wx_now_value, *wx_footer;
    int64_t wx_error_until_us;
    /* open subscreens (NULL when closed) */
    kit_switch_t wifi, bt, mic, aod, saver, assist;
    os_node_t *bright, *volume, *autolock_value;
    os_node_t *check[AUTOLOCK_N];
    /* Wi-Fi screen (pointers are NULL while it is not open) */
    os_node_t *wifi_page, *wifi_body;
    os_node_t *wifi_detail_values[WIFI_D_LINES];
    char wifi_detail_ssid[33];
    os_wifi_ap_t wifi_scan_all[WIFI_SCAN_MAX];
    size_t wifi_scan_count;
    os_wifi_ap_t wifi_nets[WIFI_NETS_MAX];
    size_t wifi_nets_count;
    bool wifi_scanning, wifi_failed;
    int wifi_scan_ticks, wifi_scan_in;
    char wifi_error_ssid[33];
    char wifi_pw_title[TEXT_MAX], wifi_pw_ssid[33];
    /* Bluetooth screen (pointers are NULL while it is not open) */
    os_node_t *bt_page, *bt_body, *bt_addr_value;
    bool bt_scanning, bt_unavailable;
    int bt_ticks, bt_scan_ticks;
    os_bt_device_t bt_devs[BT_DEV_MAX];
    size_t bt_dev_count;
    /* «Система» screen (NULL when it is not open) */
    os_node_t *sys_page;
    os_node_t *sys_values[SYS_LINES];
    os_node_t *sys_update_value;
    os_node_t *sys_ram_caption, *sys_psram_caption;
    os_node_t *sys_ram_chart, *sys_psram_chart;
    /* «Обновление» screen (NULL when it is not open) */
    os_node_t *ota_page, *ota_body;
    os_node_t *ota_new_value;
    os_node_t *ota_notes[OTA_NOTES_LINES];
    os_node_t *ota_button, *ota_button_label;
    os_node_t *ota_bar_track, *ota_bar_fill;
    os_node_t *ota_footer1, *ota_footer2;
    bool ota_has_notes;                 /* the body has the «Что нового» row */
    char ota_text[OTA_NOTES_TEXT_MAX];  /* the release body, valid UTF-8 */
    char ota_line[OTA_NOTES_TEXT_MAX + OTA_LINE_EXTRA];  /* one wrapped line while walking */
    char ota_error[OS_KEY_MAX];
    /* «Ассистент» screen (NULL when it is not open) */
    os_node_t *assist_page, *assist_body;
    bool assist_running, assist_error;
    char assist_url[64], assist_pin[8];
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

/* Shorten src with a trailing ellipsis until it fits max_w px in font */
static void fit_text(char *out, size_t cap, const char *src, os_font_t font, int max_w)
{
    snprintf(out, cap, "%s", src ? src : "");
    if (os_text_width(font, out) <= max_w) {
        return;
    }
    size_t n = strlen(out);
    char tmp[TEXT_MAX];
    while (n > 0) {
        do {
            n--;
        } while (n > 0 && ((unsigned char)out[n] & 0xC0) == 0x80);
        out[n] = '\0';
        snprintf(tmp, sizeof(tmp), "%s…", out);
        if (os_text_width(font, tmp) <= max_w || n == 0) {
            snprintf(out, cap, "%s", tmp);
            return;
        }
    }
}

/* Signal bars icon: the 1/2/3-bar icons cover the whole range (weakest network included) */
static os_icon_t wifi_bar_icon(int rssi)
{
    const int bars = os_wifi_bars(rssi);
    return bars >= 3 ? OS_ICON_WIFI_3 : bars == 2 ? OS_ICON_WIFI_2 : OS_ICON_WIFI_1;
}

/* The city on the «Погода» row of the list (refreshed with the settings) */
static void weather_list_value(void)
{
    if (!s.weather_value) {
        return;
    }
    os_weather_t w;
    char value[TEXT_MAX];
    if (os_weather_get(&w) && w.city[0]) {
        fit_text(value, sizeof(value), w.city, OS_FONT_BODY, 160);
    } else {
        value[0] = '\0';
    }
    os_node_set_text(s.weather_value, value);
}

/* Secure flag of a scanned network; known is false when it was not in the last scan */
static bool wifi_secure(const char *ssid, bool *known)
{
    for (size_t i = 0; i < s.wifi_scan_count; i++) {
        if (!strcmp(s.wifi_scan_all[i].ssid, ssid)) {
            *known = true;
            return s.wifi_scan_all[i].secure;
        }
    }
    *known = false;
    return false;
}

static void refresh(void)
{
    const bool wifi = os_setting_get(OS_SETTING_WIFI, 0), bt = os_setting_get(OS_SETTING_BT, 0);
    char value[TEXT_MAX];
    if (!wifi) {
        snprintf(value, sizeof(value), "Выкл.");
    } else {
        os_wifi_status_t st;
        os_wifi_get_status(&st);
        if (st.state == OS_WIFI_CONNECTED && st.ssid[0]) {
            fit_text(value, sizeof(value), st.ssid, OS_FONT_BODY, 150);
        } else {
            snprintf(value, sizeof(value), "Не подключено");
        }
    }
    os_node_set_text(s.wifi_value, value);
    os_node_set_text(s.bt_value, bt ? "Вкл." : "Выкл.");
    os_node_set_text(s.assist_value, os_setting_get(OS_SETTING_ASSISTANT, 1) ? "Вкл." : "Выкл.");
    kit_switch_set(&s.wifi, wifi, Y0);
    kit_switch_set(&s.bt, bt, Y0);
    kit_switch_set(&s.mic, os_setting_get(OS_SETTING_MIC, 1), ROW(1));
    kit_switch_set(&s.assist, os_setting_get(OS_SETTING_ASSISTANT, 1), ASSIST_Y);
    kit_switch_set(&s.aod, os_setting_get(OS_SETTING_AOD, 1), AOD_Y);
    kit_switch_set(&s.saver, os_setting_get(OS_SETTING_AOD_SAVER, 1), SAVER_Y);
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
    weather_list_value();
}

/* 0..100 for the row and the bar; the download is complete while the signature is checked */
static int ota_percent(void)
{
    const int state = ota_state();
    if (state == OS_OTA_DONE) {
        return 100;
    }
    const int pct = ota_progress();
    return state == OS_OTA_VERIFYING && pct < 100 ? 100 : pct;
}

/* «Обновление» row: Проверить / Доступна X.Y.Z / Обновление… N % / Ошибка */
static void sys_update_text(char *buf, size_t cap)
{
    switch (ota_state()) {
    case OS_OTA_AVAILABLE: {
        char version[32];
        ota_available(version, sizeof(version));
        snprintf(buf, cap, "Доступна %s", version);
        break;
    }
    case OS_OTA_DOWNLOADING:
    case OS_OTA_VERIFYING:
        snprintf(buf, cap, "Обновление… %d %%", ota_percent());
        break;
    case OS_OTA_DONE:
        snprintf(buf, cap, "Обновление… 100 %%");
        break;
    case OS_OTA_ERROR:
        snprintf(buf, cap, "Ошибка");
        break;
    default:
        snprintf(buf, cap, "Проверить");
        break;
    }
}

/* «Система»: values, the update row and the two memory charts, once per second while open */
static void refresh_system(void)
{
    if (!s.sys_page) {
        return;
    }
    if (s.sys_update_value) {
        char value[TEXT_MAX];
        sys_update_text(value, sizeof(value));
        os_node_set_text(s.sys_update_value, value);
    }
    os_status_t st;
    os_get_status(&st);
    const uint64_t up = (uint64_t)(esp_timer_get_time() / 1000000);
    char buf[80];   /* Cyrillic captions are 2 bytes per letter */

    snprintf(buf, sizeof(buf), "%.1f", (double)st.fps);
    os_node_set_text(s.sys_values[SYS_FPS], buf);
    snprintf(buf, sizeof(buf), "%u КБ", (unsigned)(st.free_internal / 1024));
    os_node_set_text(s.sys_values[SYS_RAM], buf);
    snprintf(buf, sizeof(buf), "%.1f МБ", st.free_psram / 1048576.0);
    os_node_set_text(s.sys_values[SYS_PSRAM], buf);
    snprintf(buf, sizeof(buf), "%.1f МБ", st.storage_free / 1048576.0);
    os_node_set_text(s.sys_values[SYS_STORAGE], buf);
    if (st.battery_percent < 0) {
        snprintf(buf, sizeof(buf), "—");
    } else {
        snprintf(buf, sizeof(buf), "%d%%%s", st.battery_percent, st.charging ? ", заряд" : "");
    }
    os_node_set_text(s.sys_values[SYS_BATTERY], buf);
    snprintf(buf, sizeof(buf), "%.12s (%.8s)", st.firmware_version, st.firmware_slot);
    os_node_set_text(s.sys_values[SYS_FIRMWARE], buf);
    snprintf(buf, sizeof(buf), "%02u:%02u:%02u", (unsigned)(up / 3600), (unsigned)(up / 60 % 60), (unsigned)(up % 60));
    os_node_set_text(s.sys_values[SYS_UPTIME], buf);

    const size_t used_int = st.total_internal - st.free_internal, used_ps = st.total_psram - st.free_psram;
    if (s.sys_ram_caption) {
        snprintf(buf, sizeof(buf), "Внутренняя: свободно %u из %u КБ", (unsigned)(st.free_internal / 1024),
                 (unsigned)(st.total_internal / 1024));
        os_node_set_text(s.sys_ram_caption, buf);
    }
    if (s.sys_psram_caption) {
        snprintf(buf, sizeof(buf), "PSRAM: свободно %.1f из %.1f МБ", st.free_psram / 1048576.0, st.total_psram / 1048576.0);
        os_node_set_text(s.sys_psram_caption, buf);
    }
    /* 60 s of history, used KB */
    if (s.sys_ram_chart) {
        os_chart_push(s.sys_ram_chart, (int32_t)(used_int / 1024));
    }
    if (s.sys_psram_chart) {
        os_chart_push(s.sys_psram_chart, (int32_t)(used_ps / 1024));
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
    os_setting_set(key, !os_setting_get(key, !strcmp(key, OS_SETTING_MIC) || !strcmp(key, OS_SETTING_AOD) ||
                                              !strcmp(key, OS_SETTING_AOD_SAVER) ||
                                              !strcmp(key, OS_SETTING_ASSISTANT)));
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

/* A rounded card with a caption on top and a full-width chart under it; returns the chart */
/* limit > 0: the scale goes 10 % above it and a red line marks it */
static os_node_t *chart_card(os_node_t *page, int y, os_node_t **caption, const char *label, int min, int max,
                             os_color_t color, int limit)
{
    os_node_rect(page, KIT_MARGIN, y, OS_SCREEN_W - 2 * KIT_MARGIN, CHART_CARD_H, OS_RADIUS_M, KIT_GROUP);
    *caption = os_node_text(page, KIT_MARGIN + KIT_INSET, y + CHART_TOP, OS_FONT_CAPTION, OS_ALIGN_LEFT,
                            KIT_SECONDARY, label);
    const int cy = y + CHART_TOP + CHART_CAPTION + CHART_GAP, cw = OS_SCREEN_W - 2 * KIT_MARGIN - 2 * CHART_INSET;
    if (limit > 0) {
        max = limit + limit / 10;
    }
    os_node_t *chart = os_node_chart(page, KIT_MARGIN + CHART_INSET, cy, cw, CHART_H, MEM_POINTS, min, max, color);
    if (limit > 0) {
        const int ly = cy + CHART_H - (int)((int64_t)CHART_H * (limit - min) / (max - min));
        /* Dashed, Grafana-style threshold: 8 px dashes, 6 px gaps */
        for (int dx = 0; dx < cw; dx += 14) {
            os_node_rect(page, KIT_MARGIN + CHART_INSET + dx, ly - 1, dx + 8 <= cw ? 8 : cw - dx, 2, 0, OS_COLOR_RED);
        }
    }
    return chart;
}

/* ---- screens ---- */

/* A caption with a trailing «Поиск…» while a scan runs (both share the caption line) */
static void search_caption(os_node_t *page, int y, const char *caption, bool scanning)
{
    kit_caption(page, y, caption);
    if (scanning) {
        os_node_text(page, OS_SCREEN_W - KIT_MARGIN - KIT_INSET, y - 32, OS_FONT_CAPTION, OS_ALIGN_RIGHT,
                     KIT_SECONDARY, "Поиск…");
    }
}

/* One grey row for an empty list */
static void empty_row(os_node_t *page, int y, const char *text)
{
    os_node_text(page, OS_SCREEN_W / 2, KIT_CENTER(OS_FONT_BODY, y, KIT_ROW_H), OS_FONT_BODY, OS_ALIGN_CENTER,
                 KIT_SECONDARY, text);
}

/* ---- Wi-Fi ---- */

static void wifi_detail_closed(void)
{
    memset(s.wifi_detail_values, 0, sizeof(s.wifi_detail_values));
    s.wifi_detail_ssid[0] = '\0';
}

/* Values on the network details screen, from the current status of that network */
static void wifi_detail_refresh(void)
{
    if (!s.wifi_detail_values[WIFI_D_SSID]) {
        return;
    }
    os_wifi_status_t st;
    os_wifi_get_status(&st);
    const bool same = st.state == OS_WIFI_CONNECTED && !strcmp(st.ssid, s.wifi_detail_ssid);
    char buf[TEXT_MAX];
    fit_text(buf, sizeof(buf), s.wifi_detail_ssid, OS_FONT_BODY, 300);
    os_node_set_text(s.wifi_detail_values[WIFI_D_SSID], buf);
    os_node_set_text(s.wifi_detail_values[WIFI_D_IP], same && st.ip[0] ? st.ip : "—");
    if (same) {
        snprintf(buf, sizeof(buf), "%d дБм", st.rssi);
        os_node_set_text(s.wifi_detail_values[WIFI_D_SIGNAL], buf);
    } else {
        os_node_set_text(s.wifi_detail_values[WIFI_D_SIGNAL], "—");
    }
    os_node_set_text(s.wifi_detail_values[WIFI_D_MAC], st.mac[0] ? st.mac : "—");
}

static void wifi_forget_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    if (s.wifi_detail_ssid[0]) {
        os_wifi_forget(s.wifi_detail_ssid);
    }
    kit_nav_pop(&s.nav);
}

static void wifi_details_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_wifi_status_t st;
    os_wifi_get_status(&st);
    if (st.state != OS_WIFI_CONNECTED || !st.ssid[0]) {
        return;
    }
    os_node_t *page = kit_nav_push(&s.nav, "Сеть", wifi_detail_closed);
    if (!page) {
        return;
    }
    snprintf(s.wifi_detail_ssid, sizeof(s.wifi_detail_ssid), "%s", st.ssid);
    kit_group(page, Y0, WIFI_D_LINES);
    s.wifi_detail_values[WIFI_D_SSID] = kit_value_row(page, ROW(0), "Сеть", "");
    s.wifi_detail_values[WIFI_D_IP] = kit_value_row(page, ROW(1), "IP-адрес", "");
    s.wifi_detail_values[WIFI_D_SIGNAL] = kit_value_row(page, ROW(2), "Сигнал", "");
    s.wifi_detail_values[WIFI_D_MAC] = kit_value_row(page, ROW(3), "MAC-адрес", "");
    const int forget_y = Y0 + WIFI_D_LINES * KIT_ROW_H + KIT_SECTION_GAP;
    kit_group(page, forget_y, 1);
    os_node_t *row = os_node_rect(page, KIT_MARGIN, forget_y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, 0, KIT_GROUP);
    os_node_set_opacity(row, 0);
    os_node_on_tap(row, wifi_forget_tap, NULL);
    os_node_text(page, OS_SCREEN_W / 2, KIT_CENTER(OS_FONT_BODY, forget_y, KIT_ROW_H), OS_FONT_BODY,
                 OS_ALIGN_CENTER, OS_COLOR_RED, "Забыть эту сеть");
    wifi_detail_refresh();
}

static void wifi_password_done(const char *text, void *ctx)
{
    (void)ctx;
    if (!text || !text[0]) {
        return;
    }
    os_wifi_connect(s.wifi_pw_ssid, text);
}

/* A network row was tapped: ask for the password unless it is open or already saved */
static void wifi_net_tap(os_node_t *node, void *ctx)
{
    (void)node;
    const size_t idx = (size_t)(intptr_t)ctx;
    if (idx >= s.wifi_nets_count) {
        return;
    }
    const os_wifi_ap_t *ap = &s.wifi_nets[idx];
    s.wifi_failed = false;
    if (ap->secure && !ap->saved) {
        snprintf(s.wifi_pw_ssid, sizeof(s.wifi_pw_ssid), "%s", ap->ssid);
        snprintf(s.wifi_pw_title, sizeof(s.wifi_pw_title), "Пароль для «%s»", ap->ssid);
        os_text_input(s.wifi_pw_title, "", true, "Подключиться", wifi_password_done, NULL);
    } else {
        os_wifi_connect(ap->ssid, NULL);
    }
}

/* Second row of the switch group: the current network, or the one being connected to */
static void wifi_current_row(os_node_t *page, int y, const os_wifi_status_t *st)
{
    os_node_t *row = os_node_rect(page, KIT_MARGIN, y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, 0, KIT_GROUP);
    os_node_set_opacity(row, 0);
    const int ty = KIT_CENTER(OS_FONT_BODY, y, KIT_ROW_H);
    int x = KIT_MARGIN + KIT_INSET;
    char text[TEXT_MAX];
    if (st->state == OS_WIFI_CONNECTED) {
        os_node_on_tap(row, wifi_details_tap, NULL);
        int cw, ch;
        os_icon_size(OS_ICON_CHECK, &cw, &ch);
        os_node_icon(page, x, y + (KIT_ROW_H - ch) / 2, OS_ICON_CHECK, KIT_ACCENT);
        x += cw + OS_SPACE_S;
        int right = OS_SCREEN_W - KIT_MARGIN - KIT_INSET;
        const os_icon_t bars = wifi_bar_icon(st->rssi);
        int bw, bh;
        os_icon_size(bars, &bw, &bh);
        os_node_icon(page, right - bw, y + (KIT_ROW_H - bh) / 2, bars, KIT_SECONDARY);
        right -= bw + OS_SPACE_S;
        bool known = false;
        if (wifi_secure(st->ssid, &known) && known) {
            int lw, lh;
            os_icon_size(OS_ICON_LOCK_SMALL, &lw, &lh);
            os_node_icon(page, right - lw, y + (KIT_ROW_H - lh) / 2, OS_ICON_LOCK_SMALL, KIT_SECONDARY);
            right -= lw + OS_SPACE_S;
        }
        fit_text(text, sizeof(text), st->ssid, OS_FONT_BODY, right - x);
        os_node_text(page, x, ty, OS_FONT_BODY, OS_ALIGN_LEFT, KIT_TEXT, text);
    } else {
        const char *state = "Подключение…";
        const int right = OS_SCREEN_W - KIT_MARGIN - KIT_INSET;
        fit_text(text, sizeof(text), st->ssid, OS_FONT_BODY,
                 right - os_text_width(OS_FONT_BODY, state) - OS_SPACE_S - x);
        os_node_text(page, x, ty, OS_FONT_BODY, OS_ALIGN_LEFT, KIT_TEXT, text);
        os_node_text(page, right, ty, OS_FONT_BODY, OS_ALIGN_RIGHT, KIT_SECONDARY, state);
    }
}

static void wifi_net_row(os_node_t *page, int y, size_t idx)
{
    const os_wifi_ap_t *ap = &s.wifi_nets[idx];
    os_node_t *row = os_node_rect(page, KIT_MARGIN, y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, 0, KIT_GROUP);
    os_node_set_opacity(row, 0);
    os_node_on_tap(row, wifi_net_tap, (void *)(intptr_t)idx);
    int right = OS_SCREEN_W - KIT_MARGIN - KIT_INSET;
    const os_icon_t bars = wifi_bar_icon(ap->rssi);
    int bw, bh;
    os_icon_size(bars, &bw, &bh);
    os_node_icon(page, right - bw, y + (KIT_ROW_H - bh) / 2, bars, KIT_SECONDARY);
    right -= bw + OS_SPACE_S;
    if (ap->secure) {
        int lw, lh;
        os_icon_size(OS_ICON_LOCK_SMALL, &lw, &lh);
        os_node_icon(page, right - lw, y + (KIT_ROW_H - lh) / 2, OS_ICON_LOCK_SMALL, KIT_SECONDARY);
        right -= lw + OS_SPACE_S;
    }
    char text[TEXT_MAX];
    fit_text(text, sizeof(text), ap->ssid, OS_FONT_BODY, right - KIT_MARGIN - KIT_INSET);
    os_node_text(page, KIT_MARGIN + KIT_INSET, KIT_CENTER(OS_FONT_BODY, y, KIT_ROW_H), OS_FONT_BODY, OS_ALIGN_LEFT,
                 KIT_TEXT, text);
}

/* Rebuild the whole Wi-Fi page body: the rows depend on the Wi-Fi state and the last scan */
static void wifi_rebuild(void)
{
    if (!s.wifi_page) {
        return;
    }
    if (s.wifi_body) {
        os_node_destroy(s.wifi_body);
        s.wifi_body = NULL;
    }
    os_node_t *page = s.wifi_body = os_node_group(s.wifi_page, 0, 0);
    const bool on = os_setting_get(OS_SETTING_WIFI, 0);
    os_wifi_status_t st;
    os_wifi_get_status(&st);
    const bool linked = on && (st.state == OS_WIFI_CONNECTED || st.state == OS_WIFI_CONNECTING);
    const bool unavailable = on && st.state == OS_WIFI_OFF;

    s.wifi_scan_count = os_wifi_scan_results(s.wifi_scan_all, WIFI_SCAN_MAX);
    s.wifi_nets_count = 0;
    for (size_t i = 0; i < s.wifi_scan_count && s.wifi_nets_count < WIFI_NETS_MAX; i++) {
        if (linked && !strcmp(s.wifi_scan_all[i].ssid, st.ssid)) {
            continue;
        }
        s.wifi_nets[s.wifi_nets_count++] = s.wifi_scan_all[i];
    }

    const int rows = linked ? 2 : 1;
    kit_group(page, Y0, rows);
    switch_row(page, Y0, "Wi-Fi", &s.wifi, OS_SETTING_WIFI);
    kit_switch_set(&s.wifi, on, Y0);
    if (linked) {
        wifi_current_row(page, ROW(1), &st);
    }
    const int y = Y0 + rows * KIT_ROW_H;
    if (unavailable) {
        kit_footer(page, y, "Wi-Fi недоступен на этом устройстве", NULL);
        return;
    }
    if (!on) {
        kit_footer(page, y, "Список сетей и подключение", "появятся вместе со связью.");
        return;
    }

    const int cap_y = y + KIT_SECTION_GAP;
    search_caption(page, cap_y, "СЕТИ", s.wifi_scanning);
    const int list_rows = s.wifi_nets_count ? (int)s.wifi_nets_count : (s.wifi_scanning ? 0 : 1);
    if (list_rows) {
        kit_group(page, cap_y, list_rows);
    }
    for (size_t i = 0; i < s.wifi_nets_count; i++) {
        wifi_net_row(page, cap_y + (int)i * KIT_ROW_H, i);
    }
    if (!s.wifi_nets_count && !s.wifi_scanning) {
        empty_row(page, cap_y, "Нет сетей");
    }
    if (s.wifi_failed && st.state == OS_WIFI_FAILED && s.wifi_error_ssid[0]) {
        char raw[TEXT_MAX], line[TEXT_MAX];
        snprintf(raw, sizeof(raw), "Не удалось подключиться к «%s».", s.wifi_error_ssid);
        fit_text(line, sizeof(line), raw, OS_FONT_CAPTION, 400);
        kit_footer(page, cap_y + list_rows * KIT_ROW_H, line, "Проверьте пароль.");
    }
}

static void wifi_closed(void)
{
    s.wifi = (kit_switch_t){ 0 };
    s.wifi_page = s.wifi_body = NULL;
    s.wifi_scanning = false;
    s.wifi_failed = false;
    s.wifi_nets_count = 0;
}

static void wifi_start_scan(void)
{
    s.wifi_scanning = true;
    s.wifi_scan_ticks = 0;
    s.wifi_scan_in = WIFI_SCAN_EVERY_S;
    os_wifi_scan();
}

static void open_wifi(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_node_t *page = kit_nav_push(&s.nav, "Wi-Fi", wifi_closed);
    if (!page) {
        return;
    }
    s.wifi_page = page;
    s.wifi_scanning = false;
    s.wifi_failed = false;
    s.wifi_scan_in = WIFI_SCAN_EVERY_S;
    s.wifi_nets_count = 0;
    if (os_setting_get(OS_SETTING_WIFI, 0)) {
        wifi_start_scan();
    }
    wifi_rebuild();
    refresh();
}

/* ---- Bluetooth ---- */

static void bt_rebuild(void);

static void bt_dev_row(os_node_t *page, int y, const os_bt_device_t *dev)
{
    char value[32], name[TEXT_MAX];
    snprintf(value, sizeof(value), "%d дБм", dev->rssi);
    const int x = KIT_MARGIN + KIT_INSET, right = OS_SCREEN_W - KIT_MARGIN - KIT_INSET;
    fit_text(name, sizeof(name), dev->name[0] ? dev->name : "Без имени", OS_FONT_BODY,
             right - os_text_width(OS_FONT_BODY, value) - OS_SPACE_S - x);
    const int ty = KIT_CENTER(OS_FONT_BODY, y, KIT_ROW_H);
    os_node_text(page, x, ty, OS_FONT_BODY, OS_ALIGN_LEFT, KIT_TEXT, name);
    os_node_text(page, right, ty, OS_FONT_BODY, OS_ALIGN_RIGHT, KIT_SECONDARY, value);
}

static void bt_rescan_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    if (s.bt_scanning || !os_setting_get(OS_SETTING_BT, 0)) {
        return;
    }
    s.bt_scanning = true;
    s.bt_scan_ticks = 0;
    os_bt_scan(BT_SCAN_S);
    bt_rebuild();
}

/* Rebuild the whole Bluetooth page body: address, the last scan and the scan controls */
static void bt_rebuild(void)
{
    if (!s.bt_page) {
        return;
    }
    if (s.bt_body) {
        os_node_destroy(s.bt_body);
        s.bt_body = NULL;
    }
    os_node_t *page = s.bt_body = os_node_group(s.bt_page, 0, 0);
    const bool on = os_setting_get(OS_SETTING_BT, 0);
    kit_group(page, Y0, 2);
    switch_row(page, Y0, "Bluetooth", &s.bt, OS_SETTING_BT);
    kit_switch_set(&s.bt, on, Y0);
    char addr[18];
    os_bt_get_address(addr);
    s.bt_addr_value = kit_value_row(page, ROW(1), "Адрес", addr[0] ? addr : "—");
    const int y = Y0 + 2 * KIT_ROW_H;
    if (!on) {
        kit_footer(page, y, "Включите, чтобы искать", "устройства поблизости.");
        return;
    }
    if (s.bt_unavailable) {
        kit_footer(page, y, "Bluetooth недоступен", NULL);
        return;
    }

    s.bt_dev_count = os_bt_scan_results(s.bt_devs, BT_DEV_MAX);
    const int cap_y = y + KIT_SECTION_GAP;
    search_caption(page, cap_y, "УСТРОЙСТВА ПОБЛИЗОСТИ", s.bt_scanning);
    const int dev_rows = s.bt_dev_count ? (int)s.bt_dev_count : (s.bt_scanning ? 0 : 1);
    kit_group(page, cap_y, dev_rows + 1);
    for (size_t i = 0; i < s.bt_dev_count; i++) {
        bt_dev_row(page, cap_y + (int)i * KIT_ROW_H, &s.bt_devs[i]);
    }
    if (!s.bt_dev_count && !s.bt_scanning) {
        empty_row(page, cap_y, "Нет устройств");
    }
    const int rescan_y = cap_y + dev_rows * KIT_ROW_H;
    os_node_t *row = os_node_rect(page, KIT_MARGIN, rescan_y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, 0, KIT_GROUP);
    os_node_set_opacity(row, 0);
    os_node_on_tap(row, bt_rescan_tap, NULL);
    os_node_text(page, OS_SCREEN_W / 2, KIT_CENTER(OS_FONT_BODY, rescan_y, KIT_ROW_H), OS_FONT_BODY,
                 OS_ALIGN_CENTER, s.bt_scanning ? KIT_SECONDARY : KIT_ACCENT, "Искать снова");
}

static void bt_closed(void)
{
    s.bt = (kit_switch_t){ 0 };
    s.bt_page = s.bt_body = s.bt_addr_value = NULL;
    s.bt_scanning = false;
    s.bt_unavailable = false;
}

static void open_bt(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_node_t *page = kit_nav_push(&s.nav, "Bluetooth", bt_closed);
    if (!page) {
        return;
    }
    s.bt_page = page;
    s.bt_ticks = 0;
    s.bt_scan_ticks = 0;
    s.bt_unavailable = false;
    s.bt_scanning = os_setting_get(OS_SETTING_BT, 0);
    if (s.bt_scanning) {
        os_bt_scan(BT_SCAN_S);
    }
    bt_rebuild();
    refresh();
}

/* ---- Ассистент ---- */

static void assistant_rebuild(void);

static bool assist_online(void)
{
    os_wifi_status_t st;
    os_wifi_get_status(&st);
    return os_setting_get(OS_SETTING_WIFI, 0) && st.state == OS_WIFI_CONNECTED && st.ip[0];
}

static void assistant_start_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    s.assist_error = false;
    if (assist_setup_start(s.assist_url, s.assist_pin) != ESP_OK) {
        s.assist_url[0] = s.assist_pin[0] = '\0';
        s.assist_running = false;
        s.assist_error = true;
    } else {
        s.assist_running = true;
    }
    assistant_rebuild();
}

static void assistant_stop_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    assist_setup_stop();
    s.assist_running = false;
    s.assist_error = false;
    assistant_rebuild();
}

/* The whole body is rebuilt: idle (state rows, the big button) or running (address and PIN) */
static void assistant_rebuild(void)
{
    if (!s.assist_page) {
        return;
    }
    if (s.assist_body) {
        os_node_destroy(s.assist_body);
        s.assist_body = NULL;
    }
    s.assist = (kit_switch_t){ 0 };     /* its nodes live in the body that was just destroyed */
    os_node_t *page = s.assist_body = os_node_group(s.assist_page, 0, 0);
    if (s.assist_running && !assist_setup_running()) {
        s.assist_running = false;       /* the idle timer stopped it while the screen was open */
    }

    if (s.assist_running) {
        os_node_rect(page, KIT_MARGIN, Y0, OS_SCREEN_W - 2 * KIT_MARGIN, ASSIST_CARD_H, OS_RADIUS_M, KIT_GROUP);
        os_node_text(page, KIT_MARGIN + KIT_INSET, Y0 + 10, OS_FONT_CAPTION, OS_ALIGN_LEFT, KIT_SECONDARY, "АДРЕС");
        os_node_t *stop = os_node_rect(page, OS_SCREEN_W - KIT_MARGIN - 160, Y0 + 4, 160, 56, 0, KIT_GROUP);
        os_node_set_opacity(stop, 0);
        os_node_on_tap(stop, assistant_stop_tap, NULL);
        os_node_text(page, OS_SCREEN_W - KIT_MARGIN - KIT_INSET, Y0 + 14, OS_FONT_CAPTION, OS_ALIGN_RIGHT, KIT_ACCENT,
                     "Остановить");
        char url[TEXT_MAX];
        fit_text(url, sizeof(url), s.assist_url, OS_FONT_BODY, OS_SCREEN_W - 2 * KIT_MARGIN - 2 * KIT_INSET);
        os_node_text(page, OS_SCREEN_W / 2, Y0 + 40, OS_FONT_BODY, OS_ALIGN_CENTER, KIT_TEXT, url);
        kit_footer(page, Y0 + 64, "Откройте адрес в браузере", "в той же сети.");
        os_node_rect(page, KIT_MARGIN + KIT_INSET, Y0 + 136, OS_SCREEN_W - 2 * KIT_MARGIN - 2 * KIT_INSET, 1, 0,
                     OS_COLOR_SEPARATOR);
        os_node_text(page, KIT_MARGIN + KIT_INSET, Y0 + 144, OS_FONT_CAPTION, OS_ALIGN_LEFT, KIT_SECONDARY, "PIN");
        os_node_text(page, OS_SCREEN_W / 2, Y0 + 172, OS_FONT_LARGE, OS_ALIGN_CENTER, KIT_ACCENT, s.assist_pin);
        return;
    }

    kit_group(page, ASSIST_Y, 1);
    switch_row(page, ASSIST_Y, "Ассистент", &s.assist, OS_SETTING_ASSISTANT);
    kit_switch_set(&s.assist, os_setting_get(OS_SETTING_ASSISTANT, 1), ASSIST_Y);
    if (os_setting_get(OS_SETTING_MIC, 1)) {
        kit_footer(page, ASSIST_Y + KIT_ROW_H, "Слушает «Андромеда», пока", "включён микрофон.");
    } else {
        kit_footer(page, ASSIST_Y + KIT_ROW_H, "Микрофон выключен.", NULL);
    }

    kit_caption(page, ASSIST_STATE_Y, "СОСТОЯНИЕ");
    kit_group(page, ASSIST_STATE_Y, ASSIST_ROWS);
    kit_value_row(page, ASSIST_STATE_Y, "Relay", assist_cfg_get_str("relay_url", NULL, 0) ? "Настроен" : "Не настроен");
    kit_value_row(page, ASSIST_STATE_Y + KIT_ROW_H, "ChatGPT",
                  assist_cfg_get_str("chatgpt_cookie", NULL, 0) ? "Настроен" : "Не настроен");
    kit_value_row(page, ASSIST_STATE_Y + 2 * KIT_ROW_H, "Сертификат",
                  assist_cfg_get_str("relay_cert", NULL, 0) ? "Задан" : "Нет");
    if (!assist_online()) {
        kit_footer(page, ASSIST_STATE_Y + ASSIST_ROWS * KIT_ROW_H, "Подключите Wi-Fi, чтобы настроить",
                   "ассистента с компьютера.");
        return;
    }
    const int setup_y = ASSIST_STATE_Y + ASSIST_ROWS * KIT_ROW_H + KIT_SECTION_GAP;
    kit_caption(page, setup_y, "НАСТРОЙКА С КОМПЬЮТЕРА");
    os_node_t *button = os_node_rect(page, KIT_MARGIN, setup_y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, OS_RADIUS_M,
                                     KIT_ACCENT);
    os_node_on_tap(button, assistant_start_tap, NULL);
    os_node_text(page, OS_SCREEN_W / 2, KIT_CENTER(OS_FONT_HEADLINE, setup_y, KIT_ROW_H), OS_FONT_HEADLINE,
                 OS_ALIGN_CENTER, KIT_TEXT, "Настроить с компьютера");
    if (s.assist_error) {
        kit_footer(page, setup_y + KIT_ROW_H, "Не удалось запустить сервер.", "Проверьте Wi-Fi и свободную память.");
    } else {
        kit_footer(page, setup_y + KIT_ROW_H, "Откройте адрес в браузере", "в той же сети.");
    }
}

static void assistant_closed(void)
{
    assist_setup_stop();
    s.assist_page = s.assist_body = NULL;
    s.assist = (kit_switch_t){ 0 };
    s.assist_running = s.assist_error = false;
    s.assist_url[0] = s.assist_pin[0] = '\0';
}

static void open_assistant(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_node_t *page = kit_nav_push(&s.nav, "Ассистент", assistant_closed);
    if (!page) {
        return;
    }
    s.assist_page = page;
    s.assist_error = false;
    s.assist_url[0] = s.assist_pin[0] = '\0';
    s.assist_running = assist_setup_running();
    if (s.assist_running && assist_setup_start(s.assist_url, s.assist_pin) != ESP_OK) {
        s.assist_running = false;
    }
    assistant_rebuild();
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
    s.saver = (kit_switch_t){ 0 };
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
    kit_group(page, SAVER_Y, 1);
    switch_row(page, SAVER_Y, "Экономия в AOD", &s.saver, OS_SETTING_AOD_SAVER);
    kit_footer(page, SAVER_Y + KIT_ROW_H, "Реже обновляет экран, ниже частота",
               "процессора. Wi-Fi остаётся подключён.");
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

static void system_closed(void)
{
    s.sys_page = NULL;
    s.sys_update_value = NULL;
    memset(s.sys_values, 0, sizeof(s.sys_values));
    s.sys_ram_caption = s.sys_psram_caption = NULL;
    s.sys_ram_chart = s.sys_psram_chart = NULL;
}

static void open_ota(void);

/* The «Обновление» row: check, or open the install screen once an update is known */
static void sys_update_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    switch (ota_state()) {
    case OS_OTA_AVAILABLE:
    case OS_OTA_DOWNLOADING:
    case OS_OTA_VERIFYING:
    case OS_OTA_DONE:
        open_ota();
        break;
    default:
        ota_check();
        break;
    }
    refresh_system();
}

static void open_system(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    static const char *const labels[SYS_LINES] = { "Кадры/с", "RAM своб.", "PSRAM своб.", "Хранилище", "Батарея",
                                                   "Прошивка", "Работает" };
    os_node_t *page = kit_nav_push(&s.nav, "Система", system_closed);
    if (!page) {
        return;
    }
    s.sys_page = page;
    os_status_t st;
    os_get_status(&st);
    const int ver_y = KIT_CONTENT_Y;
    kit_caption(page, ver_y, "ВЕРСИЯ");
    kit_group(page, ver_y, SYS_VER_ROWS);
    kit_value_row(page, ver_y, "Версия", st.firmware_version);
    s.sys_update_value = kit_value_row(page, ver_y + KIT_ROW_H, "Обновление", "");
    os_node_t *update_row = os_node_rect(page, KIT_MARGIN, ver_y + KIT_ROW_H, OS_SCREEN_W - 2 * KIT_MARGIN,
                                          KIT_ROW_H, 0, KIT_GROUP);
    os_node_set_opacity(update_row, 0);
    os_node_on_tap(update_row, sys_update_tap, NULL);
    const int perf_y = ver_y + SYS_VER_ROWS * KIT_ROW_H + KIT_SECTION_GAP;
    kit_caption(page, perf_y, "ПРОИЗВОДИТЕЛЬНОСТЬ");
    kit_group(page, perf_y, SYS_PERF_ROWS);
    for (int i = 0; i < SYS_PERF_ROWS; i++) {
        s.sys_values[i] = kit_value_row(page, perf_y + i * KIT_ROW_H, labels[i], "");
    }
    const int dev_y = perf_y + SYS_PERF_ROWS * KIT_ROW_H + KIT_SECTION_GAP;
    kit_caption(page, dev_y, "УСТРОЙСТВО");
    kit_group(page, dev_y, SYS_DEV_ROWS);
    for (int i = 0; i < SYS_DEV_ROWS; i++) {
        s.sys_values[SYS_PERF_ROWS + i] = kit_value_row(page, dev_y + i * KIT_ROW_H, labels[SYS_PERF_ROWS + i], "");
    }
    const int mem_y = dev_y + SYS_DEV_ROWS * KIT_ROW_H + KIT_SECTION_GAP;
    kit_caption(page, mem_y, "ПАМЯТЬ");
    /* Used memory on the full scale (0 .. heap size, KB): the heights read as "how full" */
    s.sys_ram_chart = chart_card(page, mem_y, &s.sys_ram_caption, "", 0, 0, KIT_ACCENT, (int)(st.total_internal / 1024));
    s.sys_psram_chart = chart_card(page, mem_y + CHART_CARD_H + CHART_GAP_Y, &s.sys_psram_caption, "", 0, 0,
                                   KIT_GREEN, (int)(st.total_psram / 1024));
    refresh_system();
}

/* ---- «Обновление» ---- */

static void ota_install_tap(os_node_t *node, void *ctx);

/* First max_bytes of src, cut on a UTF-8 code-point boundary. ota.c stores the GitHub body by
 * bytes, so an incomplete code point at the end is dropped too. */
static void utf8_prefix(char *out, size_t cap, const char *src, size_t max_bytes)
{
    size_t n = strlen(src);
    if (n > max_bytes) {
        n = max_bytes;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    size_t start = n;
    while (start > 0 && ((unsigned char)src[start - 1] & 0xC0) == 0x80) {
        start--;
    }
    if (start > 0) {
        const unsigned char lead = (unsigned char)src[start - 1];
        const int need = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 :
                         (lead & 0xF8) == 0xF0 ? 4 : 0;
        if (need == 0 || start - 1 + (size_t)need > n) {
            n = start - 1;      /* a stray byte or half a code point: leave it out */
        }
    }
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, src, n);
    out[n] = '\0';
}

/* The release body as ota.c keeps it, cut to what fits and made valid UTF-8 */
static const char *ota_notes_text(void)
{
    utf8_prefix(s.ota_text, sizeof(s.ota_text), ota_notes(), OTA_NOTES_TEXT_MAX - 1);
    return s.ota_text;
}

/* Is there a word left from p? (spaces and line breaks do not count) */
static bool ota_notes_more(const char *p)
{
    for (; *p; p++) {
        if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
            return true;
        }
    }
    return false;
}

/* The notes have something the wrap would show */
static bool ota_notes_present(void)
{
    return ota_notes_more(ota_notes_text());
}

/* One wrapped line: gap = a blank source line (text is NULL), more = the notes go on */
typedef bool (*ota_line_cb)(void *ctx, const char *text, bool gap, bool more);

/* Wrap the release notes to max_w px: one paragraph per source line, «- »/«* »/«• » become «• »,
 * a leading «#» heading mark is dropped, blank lines become one half-line gap, words are never
 * broken. Calls cb for each line and stops when it returns false. */
static void ota_notes_walk(int max_w, ota_line_cb cb, void *ctx)
{
    const char *p = ota_notes_text();
    char *line = s.ota_line;
    bool emitted = false, gap = false;
    while (*p) {
        const char *end = p;
        while (*end && *end != '\n') {
            end++;
        }
        const char *b = p, *e = end;
        while (b < e && (*b == ' ' || *b == '\t' || *b == '\r')) {
            b++;
        }
        while (e > b && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) {
            e--;
        }
        if (b == e) {
            if (emitted && !gap && ota_notes_more(end)) {
                if (!cb(ctx, NULL, true, true)) {
                    return;
                }
                gap = true;
            }
        } else {
            const char *q = b;
            const char *bullet = "";
            if (e - q >= 2 && (q[0] == '-' || q[0] == '*') && q[1] == ' ') {
                bullet = "•";    /* the space comes with the word separator */
                q += 2;
            } else if (e - q >= 4 && (unsigned char)q[0] == 0xE2 && (unsigned char)q[1] == 0x80 &&
                       (unsigned char)q[2] == 0xA2 && q[3] == ' ') {
                bullet = "•";    /* the space comes with the word separator */
                q += 4;
            } else if (*q == '#') {
                while (q < e && *q == '#') {
                    q++;
                }
                while (q < e && (*q == ' ' || *q == '\t')) {
                    q++;
                }
            }
            const size_t blen = strlen(bullet);
            size_t len = 0;
            bool first = true;
            line[0] = '\0';
            while (q < e) {
                while (q < e && (*q == ' ' || *q == '\t')) {
                    q++;
                }
                if (q == e) {
                    break;
                }
                const char *word = q;
                while (q < e && *q != ' ' && *q != '\t') {
                    q++;
                }
                const size_t wlen = (size_t)(q - word);
                size_t at = len;
                if (at == 0 && first && blen) {
                    memcpy(line, bullet, blen);
                    at = blen;
                }
                if (at) {
                    line[at++] = ' ';
                }
                memcpy(line + at, word, wlen);
                at += wlen;
                line[at] = '\0';
                if (len && os_text_width(OS_FONT_CAPTION, line) > max_w) {
                    line[len] = '\0';
                    if (!cb(ctx, line, false, true)) {
                        return;
                    }
                    emitted = true;
                    gap = false;
                    first = false;
                    memcpy(line, word, wlen);   /* the word starts the next line */
                    line[wlen] = '\0';
                    len = wlen;
                } else {
                    len = at;
                }
            }
            if (len) {
                if (!cb(ctx, line, false, ota_notes_more(end))) {
                    return;
                }
                emitted = true;
                gap = false;
            }
        }
        p = *end ? end + 1 : end;
    }
}

/* Preview on the screen: the first OTA_NOTES_LINES wrapped lines (gaps skipped), the last one
 * ending with «…» when the notes go on and the ellipsis fits after the last word */
typedef struct {
    os_node_t **nodes;
    int count;
} ota_preview_t;

static bool ota_preview_line(void *ctx, const char *text, bool gap, bool more)
{
    ota_preview_t *pv = ctx;
    if (gap) {
        return true;
    }
    if (pv->count >= OTA_NOTES_LINES) {
        return false;
    }
    if (pv->count == OTA_NOTES_LINES - 1 && more) {
        const int max_w = OS_SCREEN_W - 2 * KIT_MARGIN - 2 * KIT_INSET;
        /* text is s.ota_line, the walker's buffer: append inside it, never cut a word */
        if (os_text_width(OS_FONT_CAPTION, s.ota_line) + os_text_width(OS_FONT_CAPTION, "…") <= max_w) {
            strcat(s.ota_line, "…");
            text = s.ota_line;
        }
    }
    if (pv->nodes[pv->count]) {
        os_node_set_text(pv->nodes[pv->count], text);
    }
    pv->count++;
    return pv->count < OTA_NOTES_LINES;
}

/* Release notes on the «Обновление» screen: a short preview, the rest is on «Что нового» */
static void ota_notes_fill(void)
{
    if (!s.ota_notes[0]) {
        return;
    }
    ota_preview_t pv = { s.ota_notes, 0 };
    ota_notes_walk(OS_SCREEN_W - 2 * KIT_MARGIN - 2 * KIT_INSET, ota_preview_line, &pv);
    for (int i = pv.count; i < OTA_NOTES_LINES; i++) {
        if (s.ota_notes[i]) {
            os_node_set_text(s.ota_notes[i], "");
        }
    }
}

/* «Что нового»: the whole release body, one text node per wrapped line, the page scrolls */
typedef struct {
    os_node_t *page;
    int y;
} ota_notes_view_t;

static bool ota_notes_view_line(void *ctx, const char *text, bool gap, bool more)
{
    ota_notes_view_t *view = ctx;
    const int line_h = os_font_height(OS_FONT_CAPTION);
    (void)more;
    if (gap) {
        view->y += line_h / 2;      /* a blank line is a half-line gap */
    } else {
        os_node_text(view->page, KIT_MARGIN + KIT_INSET, view->y, OS_FONT_CAPTION, OS_ALIGN_LEFT, KIT_SECONDARY,
                     text);
        view->y += line_h;
    }
    return true;
}

static void ota_whats_new_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_node_t *page = kit_nav_push(&s.nav, "Что нового", NULL);
    if (!page) {
        return;
    }
    ota_notes_view_t view = { page, KIT_CONTENT_Y };
    ota_notes_walk(OS_SCREEN_W - 2 * KIT_MARGIN - 2 * KIT_INSET, ota_notes_view_line, &view);
}

/* Why the last OTA attempt failed (the event key), in words */
static const char *ota_error_text(const char *reason, bool online)
{
    if (!online) {
        return "Нет подключения к Wi-Fi";
    }
    if (!strcmp(reason, "release")) {
        return "Релиз не найден или без образа.";
    }
    if (!strcmp(reason, "download")) {
        return "Не удалось скачать образ.";
    }
    if (!strcmp(reason, "signature")) {
        return "Подпись не совпала, образ отклонён.";
    }
    if (!strcmp(reason, "space")) {
        return "Образ больше раздела обновления.";
    }
    if (!strcmp(reason, "flash")) {
        return "Не удалось записать образ.";
    }
    if (!strcmp(reason, "memory")) {
        return "Не хватает памяти для обновления.";
    }
    return "Не удалось связаться с GitHub.";
}

static bool ota_online(void)
{
    os_wifi_status_t st;
    os_wifi_get_status(&st);
    return os_setting_get(OS_SETTING_WIFI, 0) && st.state == OS_WIFI_CONNECTED;
}

/* Screen body: versions, the notes preview, «Что нового» when the notes are there, the install
 * button, the download bar and the footer. Rebuilt when the notes appear or go away. */
static void ota_layout(void)
{
    if (s.ota_body) {
        os_node_destroy(s.ota_body);
        s.ota_body = NULL;
    }
    s.ota_new_value = NULL;
    s.ota_button = s.ota_button_label = NULL;
    s.ota_bar_track = s.ota_bar_fill = NULL;
    s.ota_footer1 = s.ota_footer2 = NULL;
    memset(s.ota_notes, 0, sizeof(s.ota_notes));
    os_node_t *page = s.ota_body = os_node_group(s.ota_page, 0, 0);
    if (!page) {
        s.ota_has_notes = false;
        return;
    }
    os_status_t st;
    os_get_status(&st);
    const int row2_y = KIT_LIST_Y + KIT_ROW_H;
    kit_group(page, KIT_LIST_Y, SYS_VER_ROWS);
    kit_value_row(page, KIT_LIST_Y, "Сейчас", st.firmware_version);
    s.ota_new_value = kit_value_row(page, row2_y, "Новая версия", "—");

    const int line_h = os_font_height(OS_FONT_CAPTION);
    const int notes_y = row2_y + KIT_ROW_H + OS_SPACE_XS;
    for (int i = 0; i < OTA_NOTES_LINES; i++) {
        s.ota_notes[i] = os_node_text(page, KIT_MARGIN + KIT_INSET, notes_y + i * line_h, OS_FONT_CAPTION,
                                      OS_ALIGN_LEFT, KIT_SECONDARY, "");
    }
    int y = notes_y + OTA_NOTES_LINES * line_h;
    if (s.ota_has_notes) {
        y += OS_SPACE_S;
        kit_group(page, y, 1);
        kit_nav_row(page, y, OS_ICON_COUNT, 0, "Что нового", NULL, ota_whats_new_tap, NULL);
        y += KIT_ROW_H;
    }
    const int button_y = y + OS_SPACE_S;
    s.ota_button = os_node_rect(page, KIT_MARGIN, button_y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, OS_RADIUS_M,
                                KIT_ACCENT);
    os_node_on_tap(s.ota_button, ota_install_tap, NULL);
    s.ota_button_label = os_node_text(page, OS_SCREEN_W / 2, KIT_CENTER(OS_FONT_HEADLINE, button_y, KIT_ROW_H),
                                      OS_FONT_HEADLINE, OS_ALIGN_CENTER, KIT_TEXT, "Скачать и установить");
    const int bar_y = button_y + KIT_ROW_H + OS_SPACE_S;
    const int track_w = OS_SCREEN_W - 2 * KIT_MARGIN - 2 * KIT_INSET;
    s.ota_bar_track = os_node_rect(page, KIT_MARGIN + KIT_INSET, bar_y, track_w, OTA_BAR_H, OTA_BAR_H / 2, KIT_FILL);
    s.ota_bar_fill = os_node_rect(page, KIT_MARGIN + KIT_INSET, bar_y, 0, OTA_BAR_H, OTA_BAR_H / 2, KIT_ACCENT);
    const int footer_y = bar_y + OTA_BAR_H + OS_SPACE_S;
    s.ota_footer1 = os_node_text(page, KIT_MARGIN + KIT_INSET, footer_y, OS_FONT_CAPTION, OS_ALIGN_LEFT,
                                 KIT_SECONDARY, "");
    s.ota_footer2 = os_node_text(page, KIT_MARGIN + KIT_INSET, footer_y + line_h, OS_FONT_CAPTION, OS_ALIGN_LEFT,
                                 KIT_SECONDARY, "");
}

/* «Обновление» screen: versions, notes, the install button, the download bar and the footer */
static void ota_refresh(void)
{
    if (!s.ota_page) {
        return;
    }
    const bool has_notes = ota_notes_present();
    if (!s.ota_body || has_notes != s.ota_has_notes) {
        s.ota_has_notes = has_notes;
        ota_layout();
    }
    const int state = ota_state();
    char version[32];
    ota_available(version, sizeof(version));
    if (s.ota_new_value) {
        os_node_set_text(s.ota_new_value, version[0] ? version : "—");
    }
    ota_notes_fill();

    const bool online = ota_online();
    const int pct = ota_percent();
    const int track_w = OS_SCREEN_W - 2 * KIT_MARGIN - 2 * KIT_INSET;
    if (s.ota_bar_fill) {
        os_node_set_size(s.ota_bar_fill, track_w * pct / 100, OTA_BAR_H);
    }
    const bool bar = state == OS_OTA_DOWNLOADING || state == OS_OTA_VERIFYING || state == OS_OTA_DONE;
    if (s.ota_bar_track) {
        os_node_set_visible(s.ota_bar_track, bar);
    }
    if (s.ota_bar_fill) {
        os_node_set_visible(s.ota_bar_fill, bar);
    }
    const bool button = state == OS_OTA_AVAILABLE || state == OS_OTA_ERROR;
    if (s.ota_button) {
        os_node_set_visible(s.ota_button, button);
    }
    if (s.ota_button_label) {
        os_node_set_visible(s.ota_button_label, button);
    }

    const char *line1 = "", *line2 = "";
    if (!online && (state == OS_OTA_IDLE || state == OS_OTA_CHECKING || state == OS_OTA_AVAILABLE)) {
        line1 = "Нет подключения к Wi-Fi";
    } else {
        switch (state) {
        case OS_OTA_CHECKING:
            line1 = "Проверка обновлений…";
            break;
        case OS_OTA_DOWNLOADING:
            line1 = "Скачивание образа…";
            line2 = "Планшет перезагрузится сам.";
            break;
        case OS_OTA_VERIFYING:
            line1 = "Проверка подписи…";
            break;
        case OS_OTA_DONE:
            line1 = "Готово. Планшет перезагрузится.";
            break;
        case OS_OTA_ERROR:
            line1 = ota_error_text(s.ota_error, online);
            break;
        default:
            line1 = "Планшет перезагрузится";
            break;
        }
    }
    if (s.ota_footer1) {
        os_node_set_text(s.ota_footer1, line1);
        os_node_set_text(s.ota_footer2, line2);
    }
}

static void ota_closed(void)
{
    s.ota_page = NULL;
    s.ota_body = NULL;
    s.ota_has_notes = false;
    s.ota_new_value = NULL;
    s.ota_button = s.ota_button_label = NULL;
    s.ota_bar_track = s.ota_bar_fill = NULL;
    s.ota_footer1 = s.ota_footer2 = NULL;
    memset(s.ota_notes, 0, sizeof(s.ota_notes));
    s.ota_text[0] = '\0';
}

static void ota_install_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    if (ota_state() == OS_OTA_AVAILABLE) {
        ota_install();
    } else if (ota_state() == OS_OTA_ERROR) {
        ota_check();
    }
    ota_refresh();
}

static void open_ota(void)
{
    if (s.ota_page) {
        ota_refresh();
        return;
    }
    os_node_t *page = kit_nav_push(&s.nav, "Обновление", ota_closed);
    if (!page) {
        return;
    }
    s.ota_page = page;
    s.ota_body = NULL;
    s.ota_has_notes = false;
    if (ota_state() != OS_OTA_AVAILABLE && ota_state() != OS_OTA_DOWNLOADING && ota_state() != OS_OTA_VERIFYING &&
        ota_state() != OS_OTA_DONE) {
        ota_check();        /* opened from «Система» before the update was found */
    }
    ota_refresh();
}

/* ---- Погода ---- */

/* «+2° Ясно» / «−5° Снег», or «Нет данных» */
static void weather_condition(char *buf, size_t cap, const os_weather_t *w)
{
    if (!w->valid) {
        snprintf(buf, cap, "Нет данных");
        return;
    }
    const int t = w->temp_c;
    snprintf(buf, cap, "%s%d° %s", t > 0 ? "+" : t < 0 ? "−" : "", t < 0 ? -t : t, os_weather_text(w->code));
}

static void weather_age(char *buf, size_t cap, uint32_t age_s)
{
    if (age_s == UINT32_MAX) {
        buf[0] = '\0';
    } else if (age_s < 60) {
        snprintf(buf, cap, "обновлено только что");
    } else if (age_s < 3600) {
        snprintf(buf, cap, "обновлено %u мин назад", (unsigned)(age_s / 60));
    } else if (age_s < 86400) {
        snprintf(buf, cap, "обновлено %u ч назад", (unsigned)(age_s / 3600));
    } else {
        snprintf(buf, cap, "обновлено %u дн назад", (unsigned)(age_s / 86400));
    }
}

static void weather_refresh_view(void)
{
    if (!s.wx_city_value) {
        return;
    }
    os_weather_t w;
    const bool ok = os_weather_get(&w);
    char buf[TEXT_MAX];
    if (ok && w.city[0]) {
        fit_text(buf, sizeof(buf), w.city, OS_FONT_BODY, 300);
    } else {
        snprintf(buf, sizeof(buf), "Не выбран");
    }
    os_node_set_text(s.wx_city_value, buf);
    weather_condition(buf, sizeof(buf), &w);
    os_node_set_text(s.wx_now_value, buf);
    if (s.wx_error_until_us && esp_timer_get_time() < s.wx_error_until_us) {
        os_node_set_text(s.wx_footer, "Город не найден");
    } else {
        s.wx_error_until_us = 0;
        char age[64];
        weather_age(age, sizeof(age), ok ? w.updated_s : UINT32_MAX);
        os_node_set_text(s.wx_footer, age);
    }
    weather_list_value();
}

static void weather_closed(void)
{
    s.wx_city_value = s.wx_now_value = s.wx_footer = NULL;
    s.wx_error_until_us = 0;
}

static void weather_city_done(const char *text, void *ctx)
{
    (void)ctx;
    if (!text || !text[0] || !s.wx_city_value) {
        return;
    }
    const esp_err_t err = os_weather_set_city(text);
    if (err == ESP_ERR_NOT_FOUND) {
        s.wx_error_until_us = esp_timer_get_time() + 10 * 1000000;
    } else if (err == ESP_OK) {
        s.wx_error_until_us = 0;
    }
    weather_refresh_view();
}

static void weather_city_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_weather_t w;
    char initial[TEXT_MAX] = "";
    if (os_weather_get(&w) && w.city[0]) {
        snprintf(initial, sizeof(initial), "%s", w.city);
    }
    os_text_input("Город", initial, false, "Готово", weather_city_done, NULL);
}

static void weather_refresh_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_weather_refresh();
    weather_refresh_view();
}

static void open_weather(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_node_t *page = kit_nav_push(&s.nav, "Погода", weather_closed);
    if (!page) {
        return;
    }
    kit_group(page, KIT_LIST_Y, 2);
    s.wx_city_value = kit_value_row(page, KIT_LIST_Y, "Город", "");
    s.wx_now_value = kit_value_row(page, KIT_LIST_Y + KIT_ROW_H, "Сейчас", "");
    os_node_t *city_row = os_node_rect(page, KIT_MARGIN, KIT_LIST_Y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, 0,
                                       KIT_GROUP);
    os_node_set_opacity(city_row, 0);
    os_node_on_tap(city_row, weather_city_tap, NULL);
    s.wx_footer = os_node_text(page, KIT_MARGIN + KIT_INSET, KIT_LIST_Y + 2 * KIT_ROW_H + OS_SPACE_S,
                               OS_FONT_CAPTION, OS_ALIGN_LEFT, KIT_SECONDARY, "");
    const int refresh_y = KIT_LIST_Y + 2 * KIT_ROW_H + KIT_SECTION_GAP;
    kit_group(page, refresh_y, 1);
    os_node_t *row = os_node_rect(page, KIT_MARGIN, refresh_y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, 0, KIT_GROUP);
    os_node_set_opacity(row, 0);
    os_node_on_tap(row, weather_refresh_tap, NULL);
    os_node_text(page, OS_SCREEN_W / 2, KIT_CENTER(OS_FONT_BODY, refresh_y, KIT_ROW_H), OS_FONT_BODY,
                 OS_ALIGN_CENTER, KIT_ACCENT, "Обновить сейчас");
    weather_refresh_view();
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
    s.assist_value = kit_nav_row(page, y2, OS_ICON_MIC, PLAQUE_INDIGO, "Ассистент", "", open_assistant, NULL);
    s.weather_value = kit_nav_row(page, y2 + KIT_ROW_H, OS_ICON_W_SUN, PLAQUE_BLUE, "Погода", "", open_weather, NULL);
    const int y3 = y2 + 2 * KIT_ROW_H + OS_SPACE_L;
    kit_group(page, y3, 2);
    kit_nav_row(page, y3, OS_ICON_ROW_DISPLAY, PLAQUE_INDIGO, "Экран", "", open_display, NULL);
    kit_nav_row(page, y3 + KIT_ROW_H, OS_ICON_ROW_SOUND, PLAQUE_RED, "Звук", "", open_sound, NULL);
    const int y4 = y3 + 2 * KIT_ROW_H + OS_SPACE_L;
    kit_group(page, y4, 2);
    kit_nav_row(page, y4, OS_ICON_ROW_INFO, PLAQUE_INDIGO, "Система", "", open_system, NULL);
    kit_nav_row(page, y4 + KIT_ROW_H, OS_ICON_ROW_INFO, PLAQUE_GREY, "Об устройстве", "", open_about, NULL);
    refresh();
}

static void destroy(void)
{
    assist_setup_stop();
    memset(&s, 0, sizeof(s));
}

/* Once per second while the Wi-Fi screen is open: the 10 s scan cadence and scan timeout */
static void wifi_tick(void)
{
    if (!s.wifi_page) {
        return;
    }
    if (s.wifi_scanning && ++s.wifi_scan_ticks > WIFI_SCAN_TIMEOUT_S) {
        s.wifi_scanning = false;
        wifi_rebuild();
    }
    os_wifi_status_t st;
    os_wifi_get_status(&st);
    if (!os_setting_get(OS_SETTING_WIFI, 0) || st.state == OS_WIFI_OFF) {
        return;
    }
    if (!s.wifi_scanning && --s.wifi_scan_in <= 0) {
        wifi_start_scan();
        wifi_rebuild();
    }
}

/* Once per second while the «Ассистент» screen is open: the server may have stopped by itself */
static void assistant_tick(void)
{
    if (s.assist_page && s.assist_running && !assist_setup_running()) {
        s.assist_running = false;
        assistant_rebuild();
    }
}

/* Once per second while the Bluetooth screen is open: address, availability, scan timeout */
static void bt_tick(void)
{
    if (!s.bt_page) {
        return;
    }
    char addr[18];
    os_bt_get_address(addr);
    if (s.bt_addr_value) {
        os_node_set_text(s.bt_addr_value, addr[0] ? addr : "—");
    }
    const bool on = os_setting_get(OS_SETTING_BT, 0);
    if (s.bt_ticks < 1000) {
        s.bt_ticks++;
    }
    if (on && !addr[0] && !s.bt_unavailable && s.bt_ticks >= BT_WAIT_S) {
        s.bt_unavailable = true;
        s.bt_scanning = false;
        bt_rebuild();
        return;
    }
    if (s.bt_unavailable && addr[0]) {
        /* The controller came up late: the screen becomes usable without reopening it */
        s.bt_unavailable = false;
        s.bt_scanning = true;
        s.bt_scan_ticks = 0;
        os_bt_scan(BT_SCAN_S);
        bt_rebuild();
        return;
    }
    if (s.bt_scanning && ++s.bt_scan_ticks > BT_SCAN_TIMEOUT_S) {
        s.bt_scanning = false;
        bt_rebuild();
    }
}

/* Once per second while the «Погода» screen is open: the age and the «Город не найден» footer */
static void weather_tick(void)
{
    if (s.wx_city_value) {
        weather_refresh_view();
    }
}

static void event(const os_event_t *e)
{
    if (e->id == OS_EVT_SETTING_CHANGED) {
        refresh();
        if (s.assist_page && (!strcmp(e->key, OS_SETTING_MIC) || !strcmp(e->key, OS_SETTING_ASSISTANT))) {
            assistant_rebuild();        /* the footer text and the switch state follow the setting */
        }
        if (s.wifi_page && !strcmp(e->key, OS_SETTING_WIFI)) {
            if (e->value) {
                wifi_start_scan();
            } else {
                s.wifi_scanning = false;
                s.wifi_failed = false;
            }
            wifi_rebuild();
        }
        if (s.bt_page && !strcmp(e->key, OS_SETTING_BT)) {
            s.bt_ticks = 0;
            s.bt_scan_ticks = 0;
            s.bt_unavailable = false;
            s.bt_scanning = e->value != 0;
            if (s.bt_scanning) {
                os_bt_scan(BT_SCAN_S);
            }
            bt_rebuild();
        }
    } else if (e->id == OS_EVT_TIME_TICK) {
        refresh_system();
        wifi_tick();
        bt_tick();
        assistant_tick();
        weather_tick();
    } else if (e->id == OS_EVT_WEATHER) {
        refresh();
        weather_tick();
    } else if (e->id == OS_EVT_WIFI) {
        refresh();
        if (s.wifi_page) {
            os_wifi_status_t st;
            os_wifi_get_status(&st);
            s.wifi_failed = st.state == OS_WIFI_FAILED;
            if (s.wifi_failed) {
                snprintf(s.wifi_error_ssid, sizeof(s.wifi_error_ssid), "%s", st.ssid);
            }
            wifi_rebuild();
        }
        if (s.assist_page) {
            if (s.assist_running && !assist_online()) {
                assist_setup_stop();
                s.assist_running = false;
            }
            assistant_rebuild();
        }
        if (s.wifi_detail_values[WIFI_D_SSID]) {
            wifi_detail_refresh();
        }
        if (s.ota_page) {
            ota_refresh();      /* the footer follows «Нет подключения к Wi-Fi» */
        }
    } else if (e->id == OS_EVT_OTA) {
        if (e->value == OS_OTA_ERROR) {
            snprintf(s.ota_error, sizeof(s.ota_error), "%s", e->key);
        } else {
            s.ota_error[0] = '\0';
        }
        refresh_system();
        if (e->value == OS_OTA_AVAILABLE && s.sys_page && !s.ota_page) {
            const os_app_t *fg = os_app_foreground();
            if (fg && !strcmp(fg->id, "settings")) {
                open_ota();
            }
        }
        if (s.ota_page) {
            ota_refresh();
        }
    } else if (e->id == OS_EVT_WIFI_SCAN_DONE) {
        if (s.wifi_page) {
            s.wifi_scanning = false;
            s.wifi_scan_ticks = 0;
            s.wifi_scan_in = WIFI_SCAN_EVERY_S;
            wifi_rebuild();
        }
    } else if (e->id == OS_EVT_BT_SCAN_DONE) {
        if (s.bt_page) {
            s.bt_scanning = false;
            s.bt_scan_ticks = 0;
            bt_rebuild();
        }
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
