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
#define KIT_LIST_Y      160             /* first group right under the large title (no caption) */
#define KIT_COMPACT_Y   (KIT_NAV_BOTTOM + OS_SPACE_L)   /* first group of a compact page (no large title) */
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

/* Taps that hit nothing else must not reach the screen below */
static inline void kit_swallow_tap(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
}

/* One screen: black background, fixed header (back link and compact title) over a scroll view.
 * With large_title the page also holds the large title, and the compact one fades in once it has
 * scrolled away; without it the title is compact only. Returns the page to build on: screen
 * coordinates when not scrolled. */
static inline os_node_t *kit_screen_build_in(os_node_t *screen, const char *title, const char *back_label,
                                             os_tap_cb_t back, void *back_ctx, bool large_title)
{
    /* The background takes the taps that hit nothing else: they must not reach the screen below */
    os_node_on_tap(os_node_rect(screen, 0, 0, OS_SCREEN_W, OS_SCREEN_H, 0, KIT_BG), kit_swallow_tap, NULL);
    os_node_t *scroll = os_node_scroll(screen, 0, KIT_NAV_BOTTOM, OS_SCREEN_W, OS_SCREEN_H - KIT_NAV_BOTTOM);
    os_node_t *page = os_node_group(os_scroll_content(scroll), 0, -KIT_NAV_BOTTOM);
    if (large_title) {
        os_node_text(page, KIT_MARGIN, KIT_TITLE_Y, OS_FONT_TITLE, OS_ALIGN_LEFT, KIT_TEXT, title);
    }

    const int nav_y = OS_SAFE_TOP + 4;
    /* iOS: the back label must end before the compact title (centred); a long one becomes
     * «Назад», and without room for that only the chevron stays */
    const int title_left = OS_SCREEN_W / 2 - os_text_width(OS_FONT_HEADLINE, title) / 2 - 12;
    if (KIT_MARGIN + 24 + os_text_width(OS_FONT_HEADLINE, back_label) > title_left) {
        back_label = KIT_MARGIN + 24 + os_text_width(OS_FONT_HEADLINE, "Назад") <= title_left ? "Назад" : "";
    }
    os_node_icon(screen, KIT_MARGIN - 6, KIT_CENTER(OS_FONT_HEADLINE, nav_y, 40) + 3, OS_ICON_BACK, KIT_ACCENT);
    os_node_text(screen, KIT_MARGIN + 24, KIT_CENTER(OS_FONT_HEADLINE, nav_y, 40), OS_FONT_HEADLINE, OS_ALIGN_LEFT,
                 KIT_ACCENT, back_label);
    /* At least 100 px wide: a chevron alone is still an easy target */
    const int tap_w = 40 + os_text_width(OS_FONT_HEADLINE, back_label);
    os_node_t *tap = os_node_rect(screen, 0, OS_SAFE_TOP - 4, tap_w > 100 ? tap_w : 100, OS_TOUCH_MIN, 0, KIT_BG);
    os_node_set_opacity(tap, 0);   /* tap area only */
    os_node_on_tap(tap, back, back_ctx);
    os_node_t *compact = os_node_group(screen, OS_SCREEN_W / 2, KIT_CENTER(OS_FONT_HEADLINE, nav_y, 40));
    os_node_text(compact, 0, 0, OS_FONT_HEADLINE, OS_ALIGN_CENTER, KIT_TEXT, title);
    if (large_title) {
        /* The large title (94..142) passes under the header bottom between offsets ~25 and ~45 */
        os_scroll_link_opacity(scroll, compact, 25, 45);
    }
    return page;
}

static inline os_node_t *kit_screen_in(os_node_t *screen, const char *title, const char *back_label,
                                       os_tap_cb_t back, void *back_ctx)
{
    return kit_screen_build_in(screen, title, back_label, back, back_ctx, true);
}

/* A single-screen app: "‹ Назад" goes home */
static inline os_node_t *kit_screen(os_node_t *root, const char *title)
{
    return kit_screen_in(os_node_group(root, 0, 0), title, "Назад", kit_back_tap, NULL);
}

/* ---- navigation inside an app (iOS push / pop) ----
 * Screens slide in from the right over the previous one, which moves a third to the left; back
 * (the header link or interactive swipe via os_app_t.back_gesture) reverses it. */

#define KIT_NAV_DEPTH   6

typedef struct {
    os_node_t *root;
    os_node_t *screen[KIT_NAV_DEPTH];
    const char *title[KIT_NAV_DEPTH];
    void (*closed[KIT_NAV_DEPTH])(void);    /* the screen's nodes are going away */
    int depth;
} kit_nav_t;

static inline void kit_nav_back_tap(os_node_t *node, void *ctx);

/* First screen of an app with navigation ("‹ Назад" goes home) */
static inline os_node_t *kit_nav_root(kit_nav_t *nav, os_node_t *root, const char *title)
{
    *nav = (kit_nav_t){ .root = root, .depth = 1 };
    nav->screen[0] = os_node_group(root, 0, 0);
    nav->title[0] = title;
    return kit_screen_in(nav->screen[0], title, "Назад", kit_back_tap, NULL);
}

/* Push a screen; its back link is labelled with the previous title. closed (optional) runs when
 * it is popped, before its nodes are freed. Returns its page. */
static inline os_node_t *kit_nav_push_in(kit_nav_t *nav, const char *title, void (*closed)(void), bool large_title)
{
    if (nav->depth >= KIT_NAV_DEPTH) {
        return NULL;
    }
    const int d = nav->depth++;
    nav->screen[d] = os_node_group(nav->root, OS_SCREEN_W, 0);
    nav->title[d] = title;
    nav->closed[d] = closed;
    os_node_t *page = kit_screen_build_in(nav->screen[d], title, nav->title[d - 1], kit_nav_back_tap, nav,
                                          large_title);
    os_node_animate_pos(nav->screen[d], 0, 0, NULL, NULL);
    os_node_animate_pos(nav->screen[d - 1], -OS_SCREEN_W / 3, 0, NULL, NULL);
    return page;
}

static inline os_node_t *kit_nav_push(kit_nav_t *nav, const char *title, void (*closed)(void))
{
    return kit_nav_push_in(nav, title, closed, true);
}

/* Push a screen without the large title: the header keeps only «‹ Назад» and the title on one
 * line, and the first group goes at KIT_COMPACT_Y, so a short screen fits on one page. The
 * animation and closed callback are those of kit_nav_push. Returns its page. */
static inline os_node_t *kit_nav_push_compact(kit_nav_t *nav, const char *title, void (*closed)(void))
{
    return kit_nav_push_in(nav, title, closed, false);
}

static inline void kit_nav_free(os_node_t *node, void *ctx)
{
    (void)ctx;
    os_node_destroy(node);
}

/* Pop the top screen; false at the first one */
static inline bool kit_nav_pop(kit_nav_t *nav)
{
    if (nav->depth <= 1) {
        return false;
    }
    const int d = --nav->depth;
    if (nav->closed[d]) {
        nav->closed[d]();
    }
    os_node_animate_pos(nav->screen[d], OS_SCREEN_W, 0, kit_nav_free, NULL);
    os_node_animate_pos(nav->screen[d - 1], 0, 0, NULL, NULL);
    return true;
}

static inline void kit_nav_back_tap(os_node_t *node, void *ctx)
{
    (void)node;
    kit_nav_pop((kit_nav_t *)ctx);
}

/* Interactive back for os_app_t.back_gesture: return kit_nav_gesture(&nav, phase, dx) */
static inline bool kit_nav_gesture(kit_nav_t *nav, os_back_phase_t phase, int dx)
{
    switch (phase) {
    case OS_BACK_BEGIN:
        return nav->depth > 1;
    case OS_BACK_MOVE: {
        if (nav->depth <= 1) {
            return false;
        }
        const int d = nav->depth - 1;
        os_node_set_pos(nav->screen[d], dx, 0);
        os_node_set_pos(nav->screen[d - 1], -OS_SCREEN_W / 3 + dx / 3, 0);
        return true;
    }
    case OS_BACK_COMMIT:
        return kit_nav_pop(nav);
    case OS_BACK_CANCEL: {
        if (nav->depth <= 1) {
            return false;
        }
        const int d = nav->depth - 1;
        os_node_animate_pos(nav->screen[d], 0, 0, NULL, NULL);
        os_node_animate_pos(nav->screen[d - 1], -OS_SCREEN_W / 3, 0, NULL, NULL);
        return true;
    }
    }
    return false;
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
    if (!sw->track) {
        return;     /* its screen is not open */
    }
    const int sy = y + (KIT_ROW_H - KIT_SWITCH_H) / 2;
    os_node_set_color(sw->track, on ? KIT_GREEN : KIT_FILL);
    os_node_set_pos(sw->knob, on ? sw->x + KIT_SWITCH_W - KIT_SWITCH_H + 3 : sw->x + 3, sy + 3);
}

/* Explanation under a group (secondary text, up to two lines) */
static inline void kit_footer(os_node_t *page, int y, const char *line1, const char *line2)
{
    os_node_text(page, KIT_MARGIN + KIT_INSET, y + OS_SPACE_S, OS_FONT_CAPTION, OS_ALIGN_LEFT, KIT_SECONDARY, line1);
    if (line2) {
        os_node_text(page, KIT_MARGIN + KIT_INSET, y + OS_SPACE_S + os_font_height(OS_FONT_CAPTION), OS_FONT_CAPTION,
                     OS_ALIGN_LEFT, KIT_SECONDARY, line2);
    }
}

#define KIT_PLAQUE      40      /* coloured icon tile at the start of a navigation row */

/* Navigation row: [icon plaque] title ......... value › ; the whole row taps. icon may be
 * OS_ICON_COUNT for none. Returns the value text node. */
static inline os_node_t *kit_nav_row(os_node_t *page, int y, os_icon_t icon, os_color_t plaque, const char *title,
                                     const char *value, os_tap_cb_t tap, void *ctx)
{
    os_node_t *row = os_node_rect(page, KIT_MARGIN, y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, 0, KIT_GROUP);
    os_node_set_opacity(row, 0);
    os_node_on_tap(row, tap, ctx);
    int x = KIT_MARGIN + KIT_INSET;
    if (icon < OS_ICON_COUNT) {
        const int py = y + (KIT_ROW_H - KIT_PLAQUE) / 2;
        int iw, ih;
        os_icon_size(icon, &iw, &ih);
        os_node_rect(page, x, py, KIT_PLAQUE, KIT_PLAQUE, OS_RADIUS_S, plaque);
        os_node_icon(page, x + (KIT_PLAQUE - iw) / 2, py + (KIT_PLAQUE - ih) / 2, icon, KIT_TEXT);
        x += KIT_PLAQUE + OS_SPACE_M;
    }
    os_node_text(page, x, KIT_CENTER(OS_FONT_BODY, y, KIT_ROW_H), OS_FONT_BODY, OS_ALIGN_LEFT, KIT_TEXT, title);
    int cw, ch;
    os_icon_size(OS_ICON_CHEVRON, &cw, &ch);
    const int cx = OS_SCREEN_W - KIT_MARGIN - KIT_INSET - cw;
    os_node_icon(page, cx, y + (KIT_ROW_H - ch) / 2, OS_ICON_CHEVRON, KIT_SECONDARY);
    return os_node_text(page, cx - OS_SPACE_S, KIT_CENTER(OS_FONT_BODY, y, KIT_ROW_H), OS_FONT_BODY, OS_ALIGN_RIGHT,
                        KIT_SECONDARY, value ? value : "");
}

/* Choice row: title, check mark when selected (os_node_set_visible on the returned check) */
static inline os_node_t *kit_choice_row(os_node_t *page, int y, const char *title, bool selected, os_tap_cb_t tap,
                                        void *ctx)
{
    os_node_t *row = os_node_rect(page, KIT_MARGIN, y, OS_SCREEN_W - 2 * KIT_MARGIN, KIT_ROW_H, 0, KIT_GROUP);
    os_node_set_opacity(row, 0);
    os_node_on_tap(row, tap, ctx);
    kit_label(page, y, title);
    int cw, ch;
    os_icon_size(OS_ICON_CHECK, &cw, &ch);
    os_node_t *check = os_node_icon(page, OS_SCREEN_W - KIT_MARGIN - KIT_INSET - cw, y + (KIT_ROW_H - ch) / 2,
                                    OS_ICON_CHECK, KIT_ACCENT);
    os_node_set_visible(check, selected);
    return check;
}
