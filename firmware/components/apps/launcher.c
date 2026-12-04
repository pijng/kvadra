/*
 * Home screen: app icons, four per page (2 x 2), at least two pages; a new page is added when
 * the existing ones are full. Pages are swiped sideways (os_node_pager); the wallpaper shows
 * through (the home screen draws no background).
 */
#include "apps.h"
#include "ui_kit.h"

#define PER_PAGE    4
#define MIN_PAGES   2
#define MAX_ICONS   32
#define ICON        112
#define ICON_R      OS_RADIUS_L
#define COL0_X      72
#define COL1_X      296
#define ROW0_Y      28          /* relative to the pager */
#define ROW1_Y      206
#define LABEL_DY    (ICON + 8)
#define PAGER_H     (OS_SAFE_BOTTOM - OS_SAFE_TOP)
#define DOTS_Y      (PAGER_H - 22)

static void icon_tap(os_node_t *node, void *ctx)
{
    (void)node;
    os_app_launch(((const os_app_t *)ctx)->id);
}

static void create(os_node_t *root)
{
    const os_app_t *apps[MAX_ICONS];
    const size_t n = os_app_list(apps, MAX_ICONS);
    int count = 0;
    for (size_t i = 0; i < n; i++) {
        if (apps[i] != &app_launcher && apps[i] != &app_andromeda) {   /* the assistant opens by voice */
            apps[count++] = apps[i];
        }
    }
    int pages = (count + PER_PAGE - 1) / PER_PAGE;
    pages = pages < MIN_PAGES ? MIN_PAGES : pages;
    os_node_t *pager = os_node_pager(root, OS_SAFE_TOP, PAGER_H, pages, DOTS_Y);
    for (int i = 0; i < count; i++) {
        os_node_t *page = os_pager_page(pager, i / PER_PAGE);
        const int slot = i % PER_PAGE;
        const int x = slot % 2 ? COL1_X : COL0_X, y = slot / 2 ? ROW1_Y : ROW0_Y;
        os_node_t *icon = os_node_rect(page, x, y, ICON, ICON, ICON_R, apps[i]->color);
        os_node_on_tap(icon, icon_tap, (void *)apps[i]);
        os_app_set_icon_node(apps[i], icon);
        int iw, ih;
        os_icon_size(apps[i]->icon, &iw, &ih);
        os_node_icon(page, x + (ICON - iw) / 2, y + (ICON - ih) / 2, apps[i]->icon, KIT_TEXT);
        os_node_text(page, x + ICON / 2, y + LABEL_DY, OS_FONT_CAPTION, OS_ALIGN_CENTER, KIT_TEXT, apps[i]->name);
    }
}

const os_app_t app_launcher = {
    .id = "launcher",
    .name = "Домой",
    .color = KIT_FILL,
    .icon = OS_ICON_GEAR,
    .create = create,
};
