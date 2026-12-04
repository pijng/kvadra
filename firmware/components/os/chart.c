/*
 * Chart: the last `points` values as columns, iOS battery-chart style: newest on the right,
 * bottom-aligned in the box over a faint baseline. The values live in a ring here, so the app
 * only pushes them (os_chart_push) and keeps no storage of its own.
 */
#include "esp_attr.h"
#include "esp_log.h"
#include "os_internal.h"

#define MAX_CHARTS  8
#define MAX_POINTS  64
#define COL_GAP     2
#define COL_RADIUS  2          /* rounded top of a column */

typedef struct {
    os_node_t *node;
    os_node_t *cols[MAX_POINTS];
    int points, h, col_w, gap;
    int32_t min, max;
    int32_t values[MAX_POINTS];   /* ring of `points` samples, head is the oldest one */
    int head, count;
} chart_t;

static const char *TAG = "os.chart";
static EXT_RAM_BSS_ATTR chart_t s_charts[MAX_CHARTS];

static chart_t *chart_of(const os_node_t *node)
{
    for (int i = 0; i < MAX_CHARTS; i++) {
        if (s_charts[i].node == node) {
            return &s_charts[i];
        }
    }
    return NULL;
}

void chart_forget(const os_node_t *node)
{
    chart_t *c = chart_of(node);
    if (c) {
        *c = (chart_t){ 0 };
    }
}

/* Height of a column for a value, clamped to the chart's range */
static int column_height(const chart_t *c, int32_t value)
{
    if (value < c->min) {
        value = c->min;
    } else if (value > c->max) {
        value = c->max;
    }
    const int32_t span = c->max > c->min ? c->max - c->min : 1;   /* min == max: an empty scale */
    int32_t h = (int32_t)(((int64_t)(value - c->min) * c->h + span / 2) / span);
    if (h < 0) {
        h = 0;
    } else if (h > c->h) {
        h = c->h;
    }
    return (int)h;
}

os_node_t *os_node_chart(os_node_t *parent, int x, int y, int w, int h, int points, int32_t min, int32_t max,
                         os_color_t color)
{
    os_node_t *node = os_node_group(parent, x, y);
    if (!node) {
        return NULL;
    }
    /* The baseline keeps the chart readable when every value is at the minimum */
    os_node_rect(node, 0, h > 0 ? h - 1 : 0, w, 1, 0, OS_COLOR_SEPARATOR);

    chart_t *c = NULL;
    for (int i = 0; i < MAX_CHARTS; i++) {
        if (!s_charts[i].node) {
            c = &s_charts[i];
            break;
        }
    }
    if (!c) {
        ESP_LOGW(TAG, "more than %d charts: the chart stays empty", MAX_CHARTS);
        return node;
    }
    if (points < 1) {
        points = 1;
    } else if (points > MAX_POINTS) {
        points = MAX_POINTS;
    }
    *c = (chart_t){ .node = node, .points = points, .h = h, .min = min, .max = max };
    c->gap = COL_GAP;
    c->col_w = points > 1 ? (w - (points - 1) * c->gap) / points : w;
    if (c->col_w < 1) {
        c->gap = 0;
        c->col_w = w / points < 1 ? 1 : w / points;
    }
    for (int i = 0; i < points; i++) {
        c->cols[i] = os_node_rect(node, i * (c->col_w + c->gap), h, c->col_w, 0, COL_RADIUS, color);
    }
    return node;
}

void os_chart_push(os_node_t *chart, int32_t value)
{
    chart_t *c = chart_of(chart);
    if (!c || c->points < 1) {
        return;
    }
    if (c->count < c->points) {
        c->values[(c->head + c->count) % c->points] = value;
        c->count++;
    } else {
        c->values[c->head] = value;
        c->head = (c->head + 1) % c->points;
    }
    /* The samples move one column left; the columns before them have no data yet */
    const int first = c->points - c->count;
    for (int i = 0; i < c->count; i++) {
        os_node_t *col = c->cols[first + i];
        if (!col) {
            continue;
        }
        const int ch = column_height(c, c->values[(c->head + i) % c->points]);
        os_node_set_pos(col, (first + i) * (c->col_w + c->gap), c->h - ch);
        os_node_set_size(col, c->col_w, ch);
    }
}
