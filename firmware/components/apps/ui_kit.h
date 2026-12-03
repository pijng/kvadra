/*
 * Shared look of the system apps: iOS 18 dark style on the design tokens of os.h, sized for a
 * desk gadget seen from 50–70 cm (docs/GUIDELINES.md).
 */
#pragma once

#include "os.h"

#define KIT_BG          OS_COLOR_BG
#define KIT_GROUP       OS_COLOR_GROUP
#define KIT_TEXT        OS_COLOR_TEXT
#define KIT_SECONDARY   OS_COLOR_SECONDARY
#define KIT_FILL        OS_COLOR_FILL
#define KIT_ACCENT      OS_COLOR_ACCENT
#define KIT_GREEN       OS_COLOR_GREEN

#define KIT_MARGIN      OS_MARGIN
#define KIT_INSET       OS_SPACE_M      /* group edge to row content */
#define KIT_NAV_BOTTOM  96              /* the fixed header ("‹ Назад") ends here; content scrolls below */
#define KIT_TITLE_Y     94              /* large title (OS_FONT_TITLE, 38 px) */
#define KIT_CONTENT_Y   192             /* first group: below the large title and a section caption */
#define KIT_ROW_H       68
#define KIT_SECTION_GAP 52              /* from the end of a group to the next group (with caption) */
#define KIT_SWITCH_W    64
#define KIT_SWITCH_H    40

/* Text of font f vertically centred in a box of height h starting at y */
#define KIT_CENTER(f, y, h) ((y) + ((h) - os_font_height(f)) / 2)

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
    os_node_text(page, KIT_MARGIN, KIT_TITLE_Y, OS_FONT_TITLE, OS_ALIGN_LEFT, KIT_TEXT, title);

    const int nav_y = OS_SAFE_TOP + 4;
    os_node_icon(root, KIT_MARGIN - 6, KIT_CENTER(OS_FONT_HEADLINE, nav_y, 40) + 3, OS_ICON_BACK, KIT_ACCENT);
    os_node_text(root, KIT_MARGIN + 24, KIT_CENTER(OS_FONT_HEADLINE, nav_y, 40), OS_FONT_HEADLINE, OS_ALIGN_LEFT,
                 KIT_ACCENT, "Назад");
    os_node_t *back = os_node_rect(root, 0, OS_SAFE_TOP - 4, 150, OS_TOUCH_MIN, 0, KIT_BG);
    os_node_set_opacity(back, 0);   /* tap area only */
    os_node_on_tap(back, kit_back_tap, NULL);
    os_node_t *compact = os_node_group(root, OS_SCREEN_W / 2, KIT_CENTER(OS_FONT_HEADLINE, nav_y, 40));
    os_node_text(compact, 0, 0, OS_FONT_HEADLINE, OS_ALIGN_CENTER, KIT_TEXT, title);
    /* The large title (94..142) passes under the header bottom between offsets ~25 and ~45 */
    os_scroll_link_opacity(scroll, compact, 25, 45);
    return page;
}

/* Section caption (CAPS) above a group that starts at y */
static inline void kit_caption(os_node_t *page, int y, const char *text)
{
    os_node_text(page, KIT_MARGIN + KIT_INSET, y - 32, OS_FONT_CAPTION, OS_ALIGN_LEFT, KIT_SECONDARY, text);
}

/* Rounded group background for `rows` rows starting at y, with separators between rows */
static inline void kit_group(os_node_t *page, int y, int rows)
{
    os_node_rect(page, KIT_MARGIN, y, OS_SCREEN_W - 2 * KIT_MARGIN, rows * KIT_ROW_H, OS_RADIUS_M, KIT_GROUP);
    for (int i = 1; i < rows; i++) {
        os_node_rect(page, KIT_MARGIN + KIT_INSET, y + i * KIT_ROW_H, OS_SCREEN_W - 2 * KIT_MARGIN - KIT_INSET, 1, 0,
                     OS_COLOR_SEPARATOR);
    }
}

/* Row label, vertically centred in the row starting at y */
static inline os_node_t *kit_label(os_node_t *page, int y, const char *text)
{
    return os_node_text(page, KIT_MARGIN + KIT_INSET, KIT_CENTER(OS_FONT_BODY, y, KIT_ROW_H), OS_FONT_BODY,
                        OS_ALIGN_LEFT, KIT_TEXT, text);
}

/* Row with a label on the left and a value (secondary colour) on the right; returns the value */
static inline os_node_t *kit_value_row(os_node_t *page, int y, const char *label, const char *value)
{
    kit_label(page, y, label);
    return os_node_text(page, OS_SCREEN_W - KIT_MARGIN - KIT_INSET, KIT_CENTER(OS_FONT_BODY, y, KIT_ROW_H),
                        OS_FONT_BODY, OS_ALIGN_RIGHT, KIT_SECONDARY, value);
}

typedef struct {
    os_node_t *track, *knob;
    int x;
} kit_switch_t;

/* iOS switch at the right end of the row starting at y */
static inline void kit_switch(os_node_t *page, int y, kit_switch_t *sw)
{
    sw->x = OS_SCREEN_W - KIT_MARGIN - KIT_INSET - KIT_SWITCH_W;
    const int sy = y + (KIT_ROW_H - KIT_SWITCH_H) / 2;
    sw->track = os_node_rect(page, sw->x, sy, KIT_SWITCH_W, KIT_SWITCH_H, KIT_SWITCH_H / 2, KIT_FILL);
    sw->knob = os_node_rect(page, sw->x + 3, sy + 3, KIT_SWITCH_H - 6, KIT_SWITCH_H - 6, (KIT_SWITCH_H - 6) / 2, KIT_TEXT);
}

static inline void kit_switch_set(kit_switch_t *sw, bool on, int y)
{
    const int sy = y + (KIT_ROW_H - KIT_SWITCH_H) / 2;
    os_node_set_color(sw->track, on ? KIT_GREEN : KIT_FILL);
    os_node_set_pos(sw->knob, on ? sw->x + KIT_SWITCH_W - KIT_SWITCH_H + 3 : sw->x + 3, sy + 3);
}
