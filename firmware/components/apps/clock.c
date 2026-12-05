/*
 * Clock: the alarm list and its editor, iOS 17 «Будильник» style.
 *
 * The list shows one group of tall rows (the time is OS_FONT_TITLE, the repeat summary under it)
 * and a round «+» in the fixed header; a row opens the editor, its switch toggles the alarm
 * right there. The editor pushes over the list: two wheels for the time in a card, then Repeat,
 * Label, Sound, Snooze and Volume, plus a red Delete row when an existing alarm is edited.
 * Repeat and Sound are their own pushed screens; a sound choice plays a 2 s preview.
 *
 * Alarms live in the OS store (os_alarm_list/set/delete, os/alarm.c); the list is rebuilt when
 * the editor closes or an alarm event (a one-shot switching itself off) arrives.
 */
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "apps.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ui_kit.h"
/* A sound preview has no public API: it drives the speaker path of os/audio.c, the one the ring
 * uses (see the report). */
#include "../os/os_internal.h"

#define TEXT_MAX        96

#define ROW_H           84                  /* the list rows: the time is 44 px high + a line */
#define LIST_Y          KIT_LIST_Y
#define PLUS_SIZE       56
#define PLUS_X          (OS_SCREEN_W - KIT_MARGIN - PLUS_SIZE)
#define PLUS_Y          OS_SAFE_TOP

#define TIME_CARD_Y     KIT_LIST_Y
#define WHEEL_W         140
#define WHEEL_H         220                 /* 5 rows of 44 */
#define WHEEL_PAD       12
#define WHEEL_X0        ((OS_SCREEN_W - (2 * WHEEL_W + OS_SPACE_L)) / 2)      /* 88 */
#define WHEEL_X1        (WHEEL_X0 + WHEEL_W + OS_SPACE_L)                     /* 252 */
#define TIME_CARD_H     (WHEEL_H + 2 * WHEEL_PAD)                             /* 244 */

#define EDIT_ROWS_Y     (TIME_CARD_Y + TIME_CARD_H + OS_SPACE_L)              /* 428 */
#define EDIT_ROWS       5
#define SNOOZE_ROW      (EDIT_ROWS_Y + 3 * KIT_ROW_H)
#define VOLUME_ROW      (EDIT_ROWS_Y + 4 * KIT_ROW_H)
#define EDIT_DEL_Y      (EDIT_ROWS_Y + EDIT_ROWS * KIT_ROW_H + OS_SPACE_L)    /* 792 */

#define SUB_Y           KIT_LIST_Y
#define DAYS_Y          (SUB_Y + 3 * KIT_ROW_H + OS_SPACE_L)                  /* 388 */

#define DAYS_ALL        0x7F
#define DAYS_WEEK       0x1F
#define DAYS_WEEKEND    0x60

#define VALUE_MAX_W     280                 /* row value: from the label's end to the chevron */
#define PREVIEW_US      2000000
#define PREVIEW_BLOCK   160                 /* 10 ms at 16 kHz */
#define PREVIEW_FADE    4000                /* 0.25 s fade-in, so the preview does not click */
#define PREVIEW_STACK   4096

static const char *const DAY_NAMES[7] = { "Пн", "Вт", "Ср", "Чт", "Пт", "Сб", "Вс" };
static const char *const SOUND_NAMES[3] = { "Сигнал", "Мягкий", "Радио" };

/* The ring's sounds (components/os/CMakeLists.txt EMBED_FILES), read in place from flash */
extern const uint8_t _binary_alarm0_pcm_start[] asm("_binary_alarm0_pcm_start");
extern const uint8_t _binary_alarm0_pcm_end[] asm("_binary_alarm0_pcm_end");
extern const uint8_t _binary_alarm1_pcm_start[] asm("_binary_alarm1_pcm_start");
extern const uint8_t _binary_alarm1_pcm_end[] asm("_binary_alarm1_pcm_end");
extern const uint8_t _binary_alarm2_pcm_start[] asm("_binary_alarm2_pcm_start");
extern const uint8_t _binary_alarm2_pcm_end[] asm("_binary_alarm2_pcm_end");

typedef struct {
    os_node_t *time;
    kit_switch_t sw;
    uint8_t id;
} clock_row_t;

static struct {
    kit_nav_t nav;
    os_node_t *page;                    /* the list screen's page */
    os_node_t *list;                    /* list body (rows or the empty state), rebuilt */
    clock_row_t rows[OS_ALARM_MAX];
    int row_count;
    /* editor (pointers are NULL while it is not open) */
    bool editor_open, editor_new;
    os_alarm_t ed;                      /* the draft */
    os_node_t *w_hour, *w_min;
    os_node_t *repeat_value, *label_value, *sound_value;
    kit_switch_t snooze;
    /* Repeat screen (switches are cleared when it closes) */
    kit_switch_t day_sw[7];
    /* Sound screen */
    os_node_t *sound_check[3];
} s;

/* Preview player: one task at a time owns the speaker; a new choice is handed over through
 * s_pv_sound so that two taps never write the same PCM ring. */
static atomic_bool s_pv_active;
static atomic_bool s_pv_cancel;
static atomic_int s_pv_sound;           /* -1: nothing new */
static atomic_int s_pv_volume;
static atomic_int s_pv_restore;         /* the user's volume, back after the preview */

/* ---- text helpers ---- */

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

/* Copy at most max_bytes of UTF-8 without splitting a character (label is 24 bytes) */
static void copy_utf8(char *dst, size_t cap, const char *src, size_t max_bytes)
{
    const size_t limit = max_bytes < cap - 1 ? max_bytes : cap - 1;
    size_t n = 0;
    while (src[n] && n < limit) {
        const unsigned char c = (unsigned char)src[n];
        const size_t len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        if (n + len > limit) {
            break;
        }
        n += len;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* «Каждый день», «По будням», «По выходным», «Один раз» или «Пн, Ср, Пт» */
static void repeat_summary(uint8_t days, char *out, size_t cap)
{
    days &= DAYS_ALL;
    if (!days) {
        snprintf(out, cap, "Один раз");
        return;
    }
    if (days == DAYS_ALL) {
        snprintf(out, cap, "Каждый день");
        return;
    }
    if (days == DAYS_WEEK) {
        snprintf(out, cap, "По будням");
        return;
    }
    if (days == DAYS_WEEKEND) {
        snprintf(out, cap, "По выходным");
        return;
    }
    size_t n = 0;
    out[0] = '\0';
    for (int i = 0; i < 7; i++) {
        if (!(days & (1u << i))) {
            continue;
        }
        const int w = snprintf(out + n, cap - n, "%s%s", n ? ", " : "", DAY_NAMES[i]);
        if (w < 0) {
            break;
        }
        n += (size_t)w;
    }
}

/* The second line of a list row: «Утро · По будням», the label alone, or the repeat summary */
static void row_subtitle(const os_alarm_t *a, char *out, size_t cap)
{
    char rep[48];
    repeat_summary(a->days, rep, sizeof rep);
    if (a->label[0] && (a->days & DAYS_ALL)) {
        snprintf(out, cap, "%s · %s", a->label, rep);
    } else if (a->label[0]) {
        snprintf(out, cap, "%s", a->label);
    } else {
        snprintf(out, cap, "%s", rep);
    }
}

static const char *label_shown(void)
{
    return s.ed.label[0] ? s.ed.label : "Будильник";
}

/* ---- sound preview (the speaker path of os/audio.c; the ring's PCM) ---- */

static const uint8_t *sound_start(int sound)
{
    switch (sound) {
    case 1:
        return _binary_alarm1_pcm_start;
    case 2:
        return _binary_alarm2_pcm_start;
    default:
        return _binary_alarm0_pcm_start;
    }
}

static const uint8_t *sound_end(int sound)
{
    switch (sound) {
    case 1:
        return _binary_alarm1_pcm_end;
    case 2:
        return _binary_alarm2_pcm_end;
    default:
        return _binary_alarm0_pcm_end;
    }
}

static void preview_task(void *arg)
{
    (void)arg;
    int16_t block[PREVIEW_BLOCK];
    int sound = -1;
    const uint8_t *pcm = NULL;
    size_t total = 0, pos = 0;
    uint32_t played = 0;
    int64_t deadline = 0;

    audio_set_volume(atomic_load(&s_pv_volume));
    const esp_err_t err = audio_play_start();
    while (err == ESP_OK && !atomic_load(&s_pv_cancel)) {
        const int want = atomic_exchange(&s_pv_sound, -1);
        if (want >= 0) {
            sound = want;
            pcm = sound_start(sound);
            total = (size_t)(sound_end(sound) - pcm) / sizeof(int16_t);
            pos = 0;
            played = 0;
            deadline = esp_timer_get_time() + PREVIEW_US;
            audio_set_volume(atomic_load(&s_pv_volume));
        }
        if (!pcm || total == 0 || esp_timer_get_time() >= deadline) {
            break;
        }
        size_t n = total - pos;
        if (n > PREVIEW_BLOCK) {
            n = PREVIEW_BLOCK;
        }
        const int16_t *src = (const int16_t *)(const void *)pcm;
        for (size_t i = 0; i < n; i++) {
            int32_t v = src[pos + i];
            const uint32_t p = played + (uint32_t)i;
            if (p < PREVIEW_FADE) {
                v = v * (int32_t)p / PREVIEW_FADE;
            }
            block[i] = (int16_t)v;
        }
        if (audio_play_write(block, n, 100) != n) {
            break;
        }
        pos += n;
        played += (uint32_t)n;
        if (pos >= total) {
            pos = 0;
        }
    }
    audio_play_stop();
    if (err == ESP_OK && assistant_state() == OS_ASSIST_IDLE && os_alarm_ringing() < 0) {
        audio_set_volume(atomic_load(&s_pv_restore));
    }
    atomic_store(&s_pv_cancel, false);
    atomic_store(&s_pv_active, false);
    vTaskDelete(NULL);
}

static void preview_start(int volume)
{
    if (os_alarm_ringing() >= 0 || assistant_state() != OS_ASSIST_IDLE) {
        return;     /* the speaker is busy with the ring or a call */
    }
    atomic_store(&s_pv_volume, volume);
    atomic_store(&s_pv_restore, (int)os_setting_get(OS_SETTING_VOLUME, OS_VOLUME_DEFAULT));
    atomic_store(&s_pv_sound, (int)s.ed.sound);
    if (atomic_exchange(&s_pv_active, true)) {
        return;     /* the running task picks the new choice up */
    }
    atomic_store(&s_pv_cancel, false);
    if (xTaskCreatePinnedToCoreWithCaps(preview_task, "clock.pv", PREVIEW_STACK, NULL, 2, NULL, 0,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        atomic_store(&s_pv_active, false);
    }
}

/* ---- the list ---- */

static void list_rebuild(void);

static int row_index(uint8_t id)
{
    for (int i = 0; i < s.row_count; i++) {
        if (s.rows[i].id == id) {
            return i;
        }
    }
    return -1;
}

static void row_color(int i, bool enabled)
{
    os_node_set_color(s.rows[i].time, enabled ? KIT_TEXT : KIT_SECONDARY);
}

static void switch_tap(os_node_t *node, void *ctx)
{
    (void)node;
    const uint8_t id = (uint8_t)(uintptr_t)ctx;
    os_alarm_t list[OS_ALARM_MAX];
    const size_t n = os_alarm_list(list, OS_ALARM_MAX);
    for (size_t i = 0; i < n; i++) {
        if (list[i].id != id) {
            continue;
        }
        list[i].enabled = !list[i].enabled;
        if (os_alarm_set(&list[i]) == ESP_OK) {
            const int row = row_index(id);
            if (row >= 0) {
                kit_switch_set(&s.rows[row].sw, list[i].enabled, LIST_Y + row * ROW_H + (ROW_H - KIT_ROW_H) / 2);
                row_color(row, list[i].enabled);
            }
        }
        return;
    }
}

static void open_editor(uint8_t id);

static void row_tap(os_node_t *node, void *ctx)
{
    (void)node;
    open_editor((uint8_t)(uintptr_t)ctx);
}

/* A group of tall rows: 84 high, so kit_group (68) does not fit here */
static void tall_group(os_node_t *parent, int y, int rows)
{
    os_node_rect(parent, KIT_MARGIN, y, OS_SCREEN_W - 2 * KIT_MARGIN, rows * ROW_H, OS_RADIUS_M, KIT_GROUP);
    for (int i = 1; i < rows; i++) {
        os_node_rect(parent, KIT_MARGIN + KIT_INSET, y + i * ROW_H, OS_SCREEN_W - 2 * KIT_MARGIN - KIT_INSET, 1, 0,
                     OS_COLOR_SEPARATOR);
    }
}

static void list_row(const os_alarm_t *a, size_t i)
{
    const int y = LIST_Y + (int)i * ROW_H;
    const int x = KIT_MARGIN + KIT_INSET;
    os_node_t *row = os_node_rect(s.list, KIT_MARGIN, y, OS_SCREEN_W - 2 * KIT_MARGIN, ROW_H, 0, KIT_GROUP);
    os_node_set_opacity(row, 0);
    os_node_on_tap(row, row_tap, (void *)(uintptr_t)a->id);

    char time[TEXT_MAX];
    snprintf(time, sizeof(time), "%02u:%02u", (unsigned)a->hour, (unsigned)a->minute);
    s.rows[i].time = os_node_text(s.list, x, y + 4, OS_FONT_TITLE, OS_ALIGN_LEFT,
                                  a->enabled ? KIT_TEXT : KIT_SECONDARY, time);

    char desc[TEXT_MAX], fit[TEXT_MAX];
    row_subtitle(a, desc, sizeof(desc));
    fit_text(fit, sizeof(fit), desc, OS_FONT_BODY,
             OS_SCREEN_W - KIT_MARGIN - KIT_INSET - KIT_SWITCH_W - OS_SPACE_S - x);
    os_node_text(s.list, x, y + 50, OS_FONT_BODY, OS_ALIGN_LEFT, KIT_SECONDARY, fit);

    const int sw_y = y + (ROW_H - KIT_ROW_H) / 2;
    kit_switch(s.list, sw_y, &s.rows[i].sw);
    kit_switch_set(&s.rows[i].sw, a->enabled, sw_y);
    os_node_t *tap = os_node_rect(s.list, s.rows[i].sw.x - 12, y + (ROW_H - OS_TOUCH_MIN) / 2, KIT_SWITCH_W + 24,
                                  OS_TOUCH_MIN, 0, KIT_BG);
    os_node_set_opacity(tap, 0);
    os_node_on_tap(tap, switch_tap, (void *)(uintptr_t)a->id);

    s.rows[i].id = a->id;
    s.row_count = (int)i + 1;
}

static void list_rebuild(void)
{
    if (!s.page) {
        return;
    }
    if (s.list) {
        os_node_destroy(s.list);
    }
    memset(s.rows, 0, sizeof(s.rows));
    s.row_count = 0;
    s.list = os_node_group(s.page, 0, 0);

    os_alarm_t list[OS_ALARM_MAX];
    const size_t n = os_alarm_list(list, OS_ALARM_MAX);
    if (!n) {
        os_node_text(s.list, OS_SCREEN_W / 2, 240, OS_FONT_BODY, OS_ALIGN_CENTER, KIT_SECONDARY, "Нет будильников");
        os_node_text(s.list, OS_SCREEN_W / 2, 280, OS_FONT_CAPTION, OS_ALIGN_CENTER, KIT_SECONDARY,
                     "Нажмите +, чтобы добавить");
        return;
    }
    tall_group(s.list, LIST_Y, (int)n);
    for (size_t i = 0; i < n; i++) {
        list_row(&list[i], i);
    }
}

/* ---- the editor ---- */

static void hour_changed(os_node_t *wheel, int value, void *ctx)
{
    (void)wheel;
    (void)ctx;
    s.ed.hour = (uint8_t)value;
}

static void minute_changed(os_node_t *wheel, int value, void *ctx)
{
    (void)wheel;
    (void)ctx;
    s.ed.minute = (uint8_t)value;
}

static void snooze_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    s.ed.snooze = !s.ed.snooze;
    kit_switch_set(&s.snooze, s.ed.snooze, SNOOZE_ROW);
}

static void volume_changed(os_node_t *slider, int value, void *ctx)
{
    (void)slider;
    (void)ctx;
    s.ed.volume = (uint8_t)value;
}

static void save_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    if (!s.editor_open) {
        return;
    }
    if (s.editor_new) {
        s.ed.enabled = true;        /* a new alarm starts on */
    }
    if (s.w_hour) {
        s.ed.hour = (uint8_t)os_wheel_value(s.w_hour);
    }
    if (s.w_min) {
        s.ed.minute = (uint8_t)os_wheel_value(s.w_min);
    }
    if (os_alarm_set(&s.ed) != ESP_OK) {
        os_log("alarm: could not save");
    }
    kit_nav_pop(&s.nav);
}

static void delete_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    if (!s.editor_open) {
        return;
    }
    os_alarm_delete(s.ed.id);
    kit_nav_pop(&s.nav);
}

static void editor_closed(void)
{
    s.editor_open = false;
    s.editor_new = false;
    s.w_hour = s.w_min = NULL;
    s.repeat_value = s.label_value = s.sound_value = NULL;
    s.snooze = (kit_switch_t){ 0 };
    memset(s.day_sw, 0, sizeof(s.day_sw));
    memset(s.sound_check, 0, sizeof(s.sound_check));
    list_rebuild();
}

/* A tappable row of a pushed screen (Repeat's quick choices): accent label, whole row taps */
static void action_row(os_node_t *page, int y, const char *label, os_tap_cb_t cb, void *ctx)
{
    os_node_t *row = os_node_rect(page, KIT_MARGIN, y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, 0, KIT_GROUP);
    os_node_set_opacity(row, 0);
    os_node_on_tap(row, cb, ctx);
    os_node_text(page, KIT_MARGIN + KIT_INSET, KIT_CENTER(OS_FONT_BODY, y, KIT_ROW_H), OS_FONT_BODY, OS_ALIGN_LEFT,
                 KIT_ACCENT, label);
}

/* A switch row: the whole row toggles, like iOS */
static void switch_row(os_node_t *page, int y, const char *label, kit_switch_t *sw, os_tap_cb_t cb, void *ctx)
{
    os_node_t *row = os_node_rect(page, KIT_MARGIN, y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, 0, KIT_GROUP);
    os_node_set_opacity(row, 0);
    os_node_on_tap(row, cb, ctx);
    kit_label(page, y, label);
    kit_switch(page, y, sw);
}

/* Volume row: small speaker — slider — large speaker (the same look as Settings) */
static void volume_row(os_node_t *page, int y, int value)
{
    const int mid = y + KIT_ROW_H / 2, x0 = KIT_MARGIN + KIT_INSET, x1 = OS_SCREEN_W - KIT_MARGIN - KIT_INSET;
    int sw, sh, lw, lh;
    os_icon_size(OS_ICON_SPEAKER_SMALL, &sw, &sh);
    os_icon_size(OS_ICON_SPEAKER_LARGE, &lw, &lh);
    os_node_icon(page, x0, mid - sh / 2, OS_ICON_SPEAKER_SMALL, KIT_SECONDARY);
    os_node_icon(page, x1 - lw, mid - lh / 2, OS_ICON_SPEAKER_LARGE, KIT_SECONDARY);
    const int sx = x0 + sw + OS_SPACE_M;
    (void)os_node_slider(page, sx, mid, x1 - lw - OS_SPACE_M - sx, 0, 100, value, volume_changed, NULL);
}

/* ---- Repeat screen ---- */

static void repeat_closed(void)
{
    memset(s.day_sw, 0, sizeof(s.day_sw));
    if (s.repeat_value) {
        char rep[48];
        repeat_summary(s.ed.days, rep, sizeof rep);
        os_node_set_text(s.repeat_value, rep);
    }
}

static void day_tap(os_node_t *node, void *ctx)
{
    (void)node;
    const int i = (int)(intptr_t)ctx;
    s.ed.days ^= (uint8_t)(1u << i);
    kit_switch_set(&s.day_sw[i], (s.ed.days >> i) & 1u, DAYS_Y + i * KIT_ROW_H);
}

static void quick_tap(os_node_t *node, void *ctx)
{
    (void)node;
    s.ed.days = (uint8_t)(uintptr_t)ctx & DAYS_ALL;
    for (int i = 0; i < 7; i++) {
        kit_switch_set(&s.day_sw[i], (s.ed.days >> i) & 1u, DAYS_Y + i * KIT_ROW_H);
    }
}

static void open_repeat(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_node_t *page = kit_nav_push(&s.nav, "Повтор", repeat_closed);
    if (!page) {
        return;
    }
    kit_group(page, SUB_Y, 3);
    action_row(page, SUB_Y, "Каждый день", quick_tap, (void *)(uintptr_t)DAYS_ALL);
    action_row(page, SUB_Y + KIT_ROW_H, "По будням", quick_tap, (void *)(uintptr_t)DAYS_WEEK);
    action_row(page, SUB_Y + 2 * KIT_ROW_H, "Выходные", quick_tap, (void *)(uintptr_t)DAYS_WEEKEND);

    kit_group(page, DAYS_Y, 7);
    for (int i = 0; i < 7; i++) {
        const int y = DAYS_Y + i * KIT_ROW_H;
        s.day_sw[i] = (kit_switch_t){ 0 };
        switch_row(page, y, DAY_NAMES[i], &s.day_sw[i], day_tap, (void *)(intptr_t)i);
        kit_switch_set(&s.day_sw[i], (s.ed.days >> i) & 1u, y);
    }
}

/* ---- Sound screen ---- */

static void sound_closed(void)
{
    memset(s.sound_check, 0, sizeof(s.sound_check));
}

static void sound_choice_tap(os_node_t *node, void *ctx)
{
    (void)node;
    const int idx = (int)(intptr_t)ctx;
    s.ed.sound = (uint8_t)idx;
    for (int i = 0; i < 3; i++) {
        if (s.sound_check[i]) {
            os_node_set_visible(s.sound_check[i], i == idx);
        }
    }
    if (s.sound_value) {
        os_node_set_text(s.sound_value, SOUND_NAMES[idx]);
    }
    preview_start(s.ed.volume);
}

static void open_sound(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_node_t *page = kit_nav_push(&s.nav, "Звук", sound_closed);
    if (!page) {
        return;
    }
    kit_group(page, SUB_Y, 3);
    for (int i = 0; i < 3; i++) {
        s.sound_check[i] = kit_choice_row(page, SUB_Y + i * KIT_ROW_H, SOUND_NAMES[i], s.ed.sound == i,
                                          sound_choice_tap, (void *)(intptr_t)i);
    }
}

/* ---- Label ---- */

static void label_done(const char *text, void *ctx)
{
    (void)ctx;
    if (!text || !s.label_value) {
        return;     /* cancelled, or the editor is gone */
    }
    copy_utf8(s.ed.label, sizeof(s.ed.label), text, sizeof(s.ed.label) - 1);
    char fit[TEXT_MAX];
    fit_text(fit, sizeof(fit), label_shown(), OS_FONT_BODY, VALUE_MAX_W);
    os_node_set_text(s.label_value, fit);
}

static void open_label(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_text_input("Метка", s.ed.label, false, "Готово", label_done, NULL);
}

/* ---- building the editor ---- */

static void editor_content(os_node_t *page)
{
    os_node_rect(page, KIT_MARGIN, TIME_CARD_Y, OS_SCREEN_W - 2 * KIT_MARGIN, TIME_CARD_H, OS_RADIUS_M, KIT_GROUP);
    const int wy = TIME_CARD_Y + WHEEL_PAD;
    s.w_hour = os_node_wheel(page, WHEEL_X0, wy, WHEEL_W, WHEEL_H, 0, 23, s.ed.hour, 2, hour_changed, NULL);
    s.w_min = os_node_wheel(page, WHEEL_X1, wy, WHEEL_W, WHEEL_H, 0, 59, s.ed.minute, 2, minute_changed, NULL);
    os_node_text(page, OS_SCREEN_W / 2, wy + (WHEEL_H - os_font_height(OS_FONT_TITLE)) / 2, OS_FONT_TITLE,
                 OS_ALIGN_CENTER, KIT_TEXT, ":");

    kit_group(page, EDIT_ROWS_Y, EDIT_ROWS);
    char value[TEXT_MAX], rep[48];
    repeat_summary(s.ed.days, rep, sizeof rep);
    fit_text(value, sizeof value, rep, OS_FONT_BODY, VALUE_MAX_W);
    s.repeat_value = kit_nav_row(page, EDIT_ROWS_Y, OS_ICON_COUNT, 0, "Повтор", value, open_repeat, NULL);

    fit_text(value, sizeof value, label_shown(), OS_FONT_BODY, VALUE_MAX_W);
    s.label_value = kit_nav_row(page, EDIT_ROWS_Y + KIT_ROW_H, OS_ICON_COUNT, 0, "Метка", value, open_label, NULL);

    s.sound_value = kit_nav_row(page, EDIT_ROWS_Y + 2 * KIT_ROW_H, OS_ICON_COUNT, 0, "Звук",
                                SOUND_NAMES[s.ed.sound], open_sound, NULL);

    s.snooze = (kit_switch_t){ 0 };
    switch_row(page, SNOOZE_ROW, "Отложить", &s.snooze, snooze_tap, NULL);
    kit_switch_set(&s.snooze, s.ed.snooze, SNOOZE_ROW);

    volume_row(page, VOLUME_ROW, s.ed.volume);

    if (!s.editor_new) {
        kit_group(page, EDIT_DEL_Y, 1);
        os_node_t *row = os_node_rect(page, KIT_MARGIN, EDIT_DEL_Y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, 0,
                                      KIT_GROUP);
        os_node_set_opacity(row, 0);
        os_node_on_tap(row, delete_tap, NULL);
        os_node_text(page, OS_SCREEN_W / 2, KIT_CENTER(OS_FONT_BODY, EDIT_DEL_Y, KIT_ROW_H), OS_FONT_BODY,
                     OS_ALIGN_CENTER, OS_COLOR_RED, "Удалить будильник");
    }
}

static void push_editor(void)
{
    /* The kit labels the back link with the previous screen's title: «Отмена» while the editor
     * is open, and it pops (discarding the draft) like the design's Cancel. The compact title is
     * the short form; the full one is drawn as the large title below. */
    const char *full = s.editor_new ? "Добавить будильник" : "Изменить будильник";
    const char *short_title = s.editor_new ? "Добавить" : "Изменить";
    const char *root_title = s.nav.title[0];
    s.nav.title[0] = "Отмена";
    os_node_t *page = kit_nav_push(&s.nav, short_title, editor_closed);
    s.nav.title[0] = root_title;
    if (!page) {
        return;
    }
    s.editor_open = true;
    os_node_t *screen = s.nav.screen[s.nav.depth - 1];

    /* The large title of the design, in place of the short one the kit drew */
    os_node_rect(page, 0, KIT_TITLE_Y, OS_SCREEN_W, os_font_height(OS_FONT_TITLE), 0, KIT_BG);
    os_node_text(page, KIT_MARGIN, KIT_TITLE_Y, OS_FONT_TITLE, OS_ALIGN_LEFT, KIT_TEXT, full);
    /* «Готово» next to the header's right edge */
    os_node_text(screen, OS_SCREEN_W - KIT_MARGIN, KIT_CENTER(OS_FONT_HEADLINE, OS_SAFE_TOP + 4, 40),
                 OS_FONT_HEADLINE, OS_ALIGN_RIGHT, KIT_ACCENT, "Готово");
    os_node_t *tap = os_node_rect(screen, OS_SCREEN_W - 120, OS_SAFE_TOP - 4, 120, OS_TOUCH_MIN, 0, KIT_BG);
    os_node_set_opacity(tap, 0);
    os_node_on_tap(tap, save_tap, NULL);

    editor_content(page);
}

static void open_editor(uint8_t id)
{
    if (s.nav.depth != 1) {
        return;     /* already on the list: a pushed screen owns the screen */
    }
    os_alarm_t list[OS_ALARM_MAX];
    const size_t n = os_alarm_list(list, OS_ALARM_MAX);
    for (size_t i = 0; i < n; i++) {
        if (list[i].id == id) {
            s.ed = list[i];
            s.editor_new = false;
            push_editor();
            return;
        }
    }
}

static void add_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    if (s.nav.depth != 1) {
        return;
    }
    os_alarm_t list[OS_ALARM_MAX];
    const size_t n = os_alarm_list(list, OS_ALARM_MAX);
    if (n >= OS_ALARM_MAX) {
        return;     /* all eight are taken */
    }
    uint8_t used = 0;
    for (size_t i = 0; i < n; i++) {
        used |= (uint8_t)(1u << list[i].id);
    }
    int id = 0;
    while (id < OS_ALARM_MAX && (used & (1u << id))) {
        id++;
    }
    if (id >= OS_ALARM_MAX) {
        return;
    }
    memset(&s.ed, 0, sizeof(s.ed));
    s.ed.id = (uint8_t)id;
    s.ed.enabled = true;
    s.ed.snooze = true;
    /* Inherit the system volume, but never start muffled: a silent alarm is useless without a
     * vibration motor (the slider can still be set lower on purpose) */
    const int vol = os_setting_get(OS_SETTING_VOLUME, OS_VOLUME_DEFAULT);
    s.ed.volume = (uint8_t)(vol < 40 ? 40 : vol);
    const time_t now = time(NULL);
    struct tm tm;
    if (now > 0 && localtime_r(&now, &tm)) {
        s.ed.hour = (uint8_t)tm.tm_hour;
        s.ed.minute = (uint8_t)tm.tm_min;
    }
    s.editor_new = true;
    push_editor();
}

/* ---- app lifecycle ---- */

static void create(os_node_t *root)
{
    memset(&s, 0, sizeof(s));
    os_node_t *page = kit_nav_root(&s.nav, root, "Будильник");
    s.page = page;

    /* The round «+» in the fixed header, top-right like iOS */
    os_node_t *plus = os_node_rect(s.nav.screen[0], PLUS_X, PLUS_Y, PLUS_SIZE, PLUS_SIZE, OS_RADIUS_L, KIT_ACCENT);
    os_node_on_tap(plus, add_tap, NULL);
    int iw, ih;
    os_icon_size(OS_ICON_PLUS, &iw, &ih);
    os_node_icon(s.nav.screen[0], PLUS_X + (PLUS_SIZE - iw) / 2, PLUS_Y + (PLUS_SIZE - ih) / 2, OS_ICON_PLUS,
                 KIT_TEXT);

    list_rebuild();
}

static void destroy(void)
{
    atomic_store(&s_pv_cancel, true);
    memset(&s, 0, sizeof(s));
}

static void event(const os_event_t *e)
{
    if (e->id == OS_EVT_ALARM) {
        list_rebuild();     /* a one-shot alarm may have switched itself off */
    }
}

static bool back_gesture(os_back_phase_t phase, int dx)
{
    return kit_nav_gesture(&s.nav, phase, dx);
}

const os_app_t app_clock = {
    .id = "clock",
    .name = "Часы",
    .color = OS_RGB(32, 32, 32),    /* the iOS Clock tile: black with the white face */
    .icon = OS_ICON_CLOCK,
    .create = create,
    .destroy = destroy,
    .event = event,
    .back_gesture = back_gesture,
};
