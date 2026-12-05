/*
 * The ring screen: a full-screen overlay over the lock screen, the AOD cover and the power menu.
 *
 * Shown on OS_EVT_ALARM "fired": wakes the panel (lock_alarm_wake) to at least 90/255 and slides
 * in from the bottom. «Отложить» (only when the alarm offers it) is above «Стоп»; both are big
 * pills. Any other touch does nothing. On "stopped"/"snoozed" the screen slides out and the panel
 * goes back to sleep when it was asleep before the ring.
 *
 * Layout (480x480): time y 124 (OS_FONT_LARGE, 78 px high), label y 214, snooze 268..344,
 * stop 360..436 (76 px tall, both over OS_TOUCH_MIN), home indicator at 460.
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "os_internal.h"

#define W OS_SCREEN_W
#define H OS_SCREEN_H

#define TIME_Y          124
#define LABEL_Y         214
#define BTN_X           40
#define BTN_W           (W - 2 * BTN_X)
#define BTN_H           76
#define SNOOZE_Y        268
#define STOP_Y          360

#define ALARM_MIN_BRIGHTNESS 90     /* the ring never wakes the panel dimmer than this */

static struct {
    os_node_t *group;
    os_node_t *time, *label, *snooze_btn, *stop_btn;
    bool shown;
} S;

static os_node_t *button(const char *text, int y, os_color_t bg, os_tap_cb_t cb)
{
    os_node_t *btn = os_node_rect(S.group, BTN_X, y, BTN_W, BTN_H, BTN_H / 2, bg);
    os_node_text(btn, BTN_W / 2, (BTN_H - os_font_height(OS_FONT_HEADLINE)) / 2, OS_FONT_HEADLINE,
                 OS_ALIGN_CENTER, OS_COLOR_TEXT, text);
    os_node_on_tap(btn, cb, NULL);
    return btn;
}

static void snooze_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_alarm_snooze();
}

static void stop_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_alarm_stop();
}

void alarm_ui_create(os_node_t *parent)
{
    S.group = os_node_group(parent, 0, 0);
    os_node_rect(S.group, 0, 0, W, H, 0, OS_COLOR_BG);
    S.time = os_node_text(S.group, W / 2, TIME_Y, OS_FONT_LARGE, OS_ALIGN_CENTER, OS_COLOR_TEXT, "");
    S.label = os_node_text(S.group, W / 2, LABEL_Y, OS_FONT_BODY, OS_ALIGN_CENTER, OS_COLOR_SECONDARY, "Будильник");
    S.snooze_btn = button("Отложить", SNOOZE_Y, OS_COLOR_GROUP, snooze_tap);
    S.stop_btn = button("Стоп", STOP_Y, OS_COLOR_ACCENT, stop_tap);
    /* The overlay covers the shell's home indicator: draw it, opaque, no fades on it */
    os_node_rect(S.group, HOME_BAR_X(HOME_BAR_W), HOME_BAR_Y, HOME_BAR_W, HOME_BAR_H, HOME_BAR_R,
                 OS_COLOR_TEXT);
    os_node_set_visible(S.group, false);
    S.shown = false;
}

static void hidden_done(os_node_t *node, void *ctx)
{
    (void)ctx;
    if (!S.shown) {
        os_node_set_visible(node, false);
        lock_alarm_sleep_if_was();
    }
}

static void hide(void)
{
    if (!S.group) {
        return;
    }
    if (!S.shown) {
        lock_alarm_sleep_if_was();
        return;
    }
    S.shown = false;
    os_node_animate_pos(S.group, 0, H, hidden_done, NULL);
}

static void show(int id)
{
    if (!S.group) {
        return;
    }
    os_alarm_t list[OS_ALARM_MAX];
    const size_t n = os_alarm_list(list, OS_ALARM_MAX);
    const os_alarm_t *a = NULL;
    for (size_t i = 0; i < n; i++) {
        if (list[i].id == (uint8_t)id) {
            a = &list[i];
        }
    }

    char time[8] = "--:--";
    char label[24] = "Будильник";
    bool snooze = false;
    if (a) {
        snprintf(time, sizeof(time), "%02u:%02u", (unsigned)a->hour, (unsigned)a->minute);
        if (a->label[0]) {
            memcpy(label, a->label, sizeof(label));
            label[sizeof(label) - 1] = 0;
        }
        snooze = a->snooze;
    }

    int brightness = (int)os_setting_get(OS_SETTING_BRIGHTNESS, OS_BRIGHTNESS_DEFAULT);
    if (brightness < ALARM_MIN_BRIGHTNESS) {
        brightness = ALARM_MIN_BRIGHTNESS;
    }
    lock_alarm_wake(brightness);

    os_node_set_text(S.time, time);
    os_node_set_text(S.label, label);
    os_node_set_visible(S.snooze_btn, snooze);
    S.shown = true;
    os_node_set_visible(S.group, true);
    os_node_set_pos(S.group, 0, H);
    os_node_animate_pos(S.group, 0, 0, NULL, NULL);
}

void alarm_ui_event(const os_event_t *e)
{
    if (!e || e->id != OS_EVT_ALARM) {
        return;
    }
    if (!strcmp(e->key, "fired")) {
        show((int)e->value);
    } else if (!strcmp(e->key, "stopped") || !strcmp(e->key, "snoozed")) {
        hide();
    }
}

bool alarm_ui_covers(void)
{
    return S.shown;
}

void alarm_ui_tap(int x, int y)
{
    if (!S.group || !S.shown) {
        return;
    }
    scene_tap(scene_hit(S.group, x, y));
}
