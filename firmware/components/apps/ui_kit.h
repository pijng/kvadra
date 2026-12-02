/* Shared look of the system apps, iOS dark style (until the UI toolkit of stage 2 replaces it). */
#pragma once

#include "os.h"

#define KIT_BG          OS_RGB(0, 0, 0)
#define KIT_GROUP       OS_RGB(28, 28, 30)
#define KIT_TEXT        OS_RGB(255, 255, 255)
#define KIT_SECONDARY   OS_RGB(152, 152, 159)
#define KIT_FILL        OS_RGB(58, 58, 60)
#define KIT_ACCENT      OS_RGB(10, 132, 255)
#define KIT_GREEN       OS_RGB(48, 209, 88)

#define KIT_MARGIN      16
#define KIT_NAV_BOTTOM  84          /* the fixed header ("‹ Назад") ends here; content scrolls below */
#define KIT_CONTENT_Y   140         /* below the large title */
#define KIT_ROW_H       56
#define KIT_SWITCH_W    52
#define KIT_SWITCH_H    32

static inline void kit_back_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    os_app_home();
}

/*
 * Black screen with a fixed header ("‹ Назад", and a compact title that fades in once the large
 * one has scrolled away) over a scroll view. Returns the page to build on: its coordinates are
 * screen coordinates when not scrolled, and it already holds the large title.
 */
static inline os_node_t *kit_screen(os_node_t *root, const char *title)
{
    os_node_rect(root, 0, 0, OS_SCREEN_W, OS_SCREEN_H, 0, KIT_BG);
    os_node_t *scroll = os_node_scroll(root, 0, KIT_NAV_BOTTOM, OS_SCREEN_W, OS_SCREEN_H - KIT_NAV_BOTTOM);
    os_node_t *page = os_node_group(os_scroll_content(scroll), 0, -KIT_NAV_BOTTOM);
    os_node_text(page, KIT_MARGIN + 8, 88, OS_FONT_TITLE, OS_ALIGN_LEFT, KIT_TEXT, title);

    os_node_text(root, KIT_MARGIN, 52, OS_FONT_HEADLINE, OS_ALIGN_LEFT, KIT_ACCENT, "‹ Назад");
    os_node_t *back = os_node_rect(root, 0, 44, 140, 40, 0, KIT_BG);
    os_node_set_opacity(back, 0);   /* tap area only */
    os_node_on_tap(back, kit_back_tap, NULL);
    os_node_t *compact = os_node_group(root, OS_SCREEN_W / 2, 52);
    os_node_text(compact, 0, 0, OS_FONT_HEADLINE, OS_ALIGN_CENTER, KIT_TEXT, title);
    /* The large title (88..122) passes under the header bottom between offsets ~20 and ~40 */
    os_scroll_link_opacity(scroll, compact, 20, 40);
    return page;
}

/* Row with a label on the left and a value (secondary colour) on the right; returns the value */
static inline os_node_t *kit_value_row(os_node_t *page, int y, const char *label, const char *value)
{
    os_node_text(page, KIT_MARGIN + 16, y + (KIT_ROW_H - 23) / 2, OS_FONT_BODY, OS_ALIGN_LEFT, KIT_TEXT, label);
    return os_node_text(page, OS_SCREEN_W - KIT_MARGIN - 16, y + (KIT_ROW_H - 23) / 2, OS_FONT_BODY, OS_ALIGN_RIGHT,
                        KIT_SECONDARY, value);
}

/* Rounded group background for `rows` rows starting at y */
static inline void kit_group(os_node_t *root, int y, int rows)
{
    os_node_rect(root, KIT_MARGIN, y, OS_SCREEN_W - 2 * KIT_MARGIN, rows * KIT_ROW_H, 14, KIT_GROUP);
}

/* Row label, vertically centred in the row starting at y */
static inline os_node_t *kit_label(os_node_t *root, int y, const char *text)
{
    return os_node_text(root, KIT_MARGIN + 16, y + (KIT_ROW_H - 23) / 2, OS_FONT_BODY, OS_ALIGN_LEFT, KIT_TEXT, text);
}

typedef struct {
    os_node_t *track, *knob;
    int x;
} kit_switch_t;

/* iOS switch at the right end of the row starting at y */
static inline void kit_switch(os_node_t *root, int y, kit_switch_t *sw)
{
    sw->x = OS_SCREEN_W - KIT_MARGIN - 16 - KIT_SWITCH_W;
    const int sy = y + (KIT_ROW_H - KIT_SWITCH_H) / 2;
    sw->track = os_node_rect(root, sw->x, sy, KIT_SWITCH_W, KIT_SWITCH_H, KIT_SWITCH_H / 2, KIT_FILL);
    sw->knob = os_node_rect(root, sw->x + 2, sy + 2, KIT_SWITCH_H - 4, KIT_SWITCH_H - 4, (KIT_SWITCH_H - 4) / 2, KIT_TEXT);
}

static inline void kit_switch_set(kit_switch_t *sw, bool on, int y)
{
    const int sy = y + (KIT_ROW_H - KIT_SWITCH_H) / 2;
    os_node_set_color(sw->track, on ? KIT_GREEN : KIT_FILL);
    os_node_set_pos(sw->knob, on ? sw->x + KIT_SWITCH_W - KIT_SWITCH_H + 2 : sw->x + 2, sy + 2);
}
