/*
 * Counter: a large number, two round buttons and a reset row. The value is persisted in the
 * settings under "counter"; the app also follows it when it changes elsewhere.
 */
#include <stdio.h>
#include <string.h>

#include "ui_kit.h"

#define ROW_Y           (KIT_LIST_Y + 64)                   /* buttons and the value share this line */
#define BUTTON_SIZE     96
#define BUTTON_Y        (ROW_Y - BUTTON_SIZE / 2)
#define BUTTON_CX       (OS_SCREEN_W / 5)                   /* 96 */
#define VALUE_Y         (ROW_Y - os_font_height(OS_FONT_LARGE) / 2)
#define LIST_Y          (ROW_Y + BUTTON_SIZE / 2 + OS_SPACE_XL)

static kit_nav_t nav;
static os_node_t *value_text;

static void show_value(int32_t value)
{
    char text[16];
    snprintf(text, sizeof(text), "%d", (int)value);
    os_node_set_text(value_text, text);
}

static void step(int delta)
{
    const int32_t value = os_setting_get("counter", 0) + delta;
    os_setting_set("counter", value);
    show_value(value);
}

static void on_minus(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    step(-1);
}

static void on_plus(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    step(1);
}

static void on_reset(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_setting_set("counter", 0);
    show_value(0);
}

static void open_about(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_node_t *page = kit_nav_push(&nav, "О приложении", NULL);
    if (!page) {
        return;
    }
    kit_group(page, KIT_CONTENT_Y, 2);
    kit_value_row(page, KIT_CONTENT_Y, "Версия", "1.0");
    kit_value_row(page, KIT_CONTENT_Y + KIT_ROW_H, "Среда", "WebAssembly");
    kit_footer(page, KIT_CONTENT_Y + 2 * KIT_ROW_H, "Приложение собрано из C в WASM", "и работает в песочнице.");
}

static void create(os_node_t *root)
{
    os_node_t *page = kit_nav_root(&nav, root, "Счётчик");

    value_text = os_node_text(page, OS_SCREEN_W / 2, VALUE_Y, OS_FONT_LARGE, OS_ALIGN_CENTER, KIT_TEXT, "0");

    /* Round buttons on both sides of the value, halfway to the screen edges */
    os_node_t *minus = os_node_rect(page, BUTTON_CX - BUTTON_SIZE / 2, BUTTON_Y, BUTTON_SIZE, BUTTON_SIZE,
                                    BUTTON_SIZE / 2, KIT_FILL);
    os_node_on_tap(minus, on_minus, NULL);
    os_node_t *plus = os_node_rect(page, OS_SCREEN_W - BUTTON_CX - BUTTON_SIZE / 2, BUTTON_Y, BUTTON_SIZE,
                                   BUTTON_SIZE, BUTTON_SIZE / 2, KIT_FILL);
    os_node_on_tap(plus, on_plus, NULL);

    int iw, ih;
    os_icon_size(OS_ICON_MINUS, &iw, &ih);
    os_node_icon(page, BUTTON_CX - iw / 2, BUTTON_Y + (BUTTON_SIZE - ih) / 2, OS_ICON_MINUS, KIT_TEXT);
    os_icon_size(OS_ICON_PLUS, &iw, &ih);
    os_node_icon(page, OS_SCREEN_W - BUTTON_CX - iw / 2, BUTTON_Y + (BUTTON_SIZE - ih) / 2, OS_ICON_PLUS,
                 KIT_TEXT);

    /* Reset row, then a navigation row to the about screen */
    kit_group(page, LIST_Y, 2);
    os_node_t *reset = os_node_rect(page, KIT_MARGIN, LIST_Y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, 0, KIT_GROUP);
    os_node_set_opacity(reset, 0);
    os_node_on_tap(reset, on_reset, NULL);
    os_node_text(page, KIT_MARGIN + KIT_INSET, KIT_CENTER(OS_FONT_BODY, LIST_Y, KIT_ROW_H), OS_FONT_BODY,
                 OS_ALIGN_LEFT, OS_COLOR_RED, "Сбросить");
    kit_nav_row(page, LIST_Y + KIT_ROW_H, OS_ICON_COUNT, 0, "О приложении", "", open_about, NULL);

    show_value(os_setting_get("counter", 0));
}

static void destroy(void)
{
    nav = (kit_nav_t){ 0 };
    value_text = NULL;
}

static void event(const os_event_t *e)
{
    if (e->id == OS_EVT_SETTING_CHANGED && strcmp(e->key, "counter") == 0) {
        show_value(os_setting_get("counter", 0));
    }
}

static bool back_gesture(os_back_phase_t phase, int dx)
{
    return kit_nav_gesture(&nav, phase, dx);
}

const os_app_t kvadra_app = {
    .id = "counter",
    .name = "Счётчик",
    .color = OS_RGB(255, 149, 0),
    .icon = OS_ICON_HASH,
    .create = create,
    .destroy = destroy,
    .event = event,
    .back_gesture = back_gesture,
};
