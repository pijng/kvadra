/*
 * Text input sheet (os_text_input), iOS style.
 *
 * A full-screen sheet slides up from the bottom over a dimming scrim: the header row («Отмена»,
 * title, the done action), one rounded text field (a blinking 2 px caret, an eye button for
 * secrets) and the on-screen keyboard in the lower 270 px. Keys are built once per open sheet and
 * only relabelled when the case, language or page changes; every change of the text updates just
 * the field, the caret and the done colour, so typing never redraws the whole screen.
 *
 * While the sheet is open the shell sends every touch here (keyboard_down/move/up): the finger
 * highlights the key under it, the character is inserted on release (iOS). Backspace repeats when
 * held (0.5 s, then every 0.1 s). Closing slides the sheet down, frees its nodes and only then
 * calls the app's callback on the UI task.
 *
 * With the radio absent (emulator) nothing here depends on it; the sheet is purely local.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "os_internal.h"

#define W OS_SCREEN_W
#define H OS_SCREEN_H

/* Sheet and scrim */
#define SCRIM_MAX       150         /* black scrim opacity under the sheet */
#define SHEET_RADIUS    28          /* top corners (the bottom ones are below the screen) */
#define HEADER_TEXT_Y   56          /* «Отмена» / done line: text top, centred on y 72 */
#define HEADER_H        56
#define HEADER_TOUCH_Y  44          /* touch box 56 high around the header line */
#define TITLE_TEXT_Y    100         /* the title has its own full-width line, y 100..132 */
#define TITLE_W         440         /* screen width minus two margins */
#define CANCEL_W        120         /* touch area of «Отмена» from the left edge */

/* Text field */
#define FIELD_X         20
#define FIELD_Y         142         /* under the title line; ends at 198, panel starts at 210 */
#define FIELD_W         440
#define FIELD_H         56
#define FIELD_INSET     16
#define EYE_BOX_X       406         /* eye touch area, 54 px square inside the field */
#define EYE_BOX_W       54

/* Keyboard panel: four rows of 56 px keys, 3 px gaps */
#define PANEL_Y         210
#define KEY_H           56
#define KEY_RADIUS      7
#define KEY_GAP         3
#define KEY_MARGIN      7
#define SPAN_W          (W - 2 * KEY_MARGIN)
#define ROW_Y(r)        (222 + (r) * 64)
#define SHIFT_W         56
#define BACK_W          56
#define LETTER3_X       (KEY_MARGIN + SHIFT_W + KEY_GAP)
#define LETTER3_W       (SPAN_W - 2 * (SHIFT_W + KEY_GAP))
#define MODE_X          7
#define MODE_W          76
#define LANG_X          86
#define LANG_W          56
#define SPACE_X         145
#define SPACE_W         (W - KEY_MARGIN - SPACE_X)
#define BOTTOM_Y        414

/* Timing */
#define TOUCH_SLOP      12
#define HOLD_DELAY      0.5f
#define HOLD_REPEAT     0.1f
#define BLINK           0.5f
#define DOUBLE_TAP      0.4f

#define TEXT_MAX        64          /* including the terminator */
#define DISPLAY_MAX     192         /* 63 bullets are 189 bytes */

typedef enum { PAGE_LETTERS, PAGE_DIGITS } page_t;
typedef enum { LANG_RU, LANG_EN } lang_t;
typedef enum { SHIFT_OFF, SHIFT_ON, SHIFT_CAPS } shift_t;
typedef enum { KT_CHAR, KT_SHIFT, KT_BACK, KT_MODE, KT_LANG, KT_SPACE } key_kind_t;

typedef struct {
    key_kind_t kind;
    int x, y, w, h;
    int iw, ih;                 /* icon size */
    bool used;                  /* shown in the current layout */
    bool pressed;               /* the finger is over it */
    char ch[8];                 /* the character to insert (KT_CHAR) */
    os_node_t *box, *label, *icon;
} kb_key_t;

static const char *const RU_LOWER[3] = { "йцукенгшщзх", "фывапролджэ", "ячсмитьбю" };
static const char *const RU_UPPER[3] = { "ЙЦУКЕНГШЩЗХ", "ФЫВАПРОЛДЖЭ", "ЯЧСМИТЬБЮ" };
static const char *const EN_LOWER[3] = { "qwertyuiop", "asdfghjkl", "zxcvbnm" };
static const char *const EN_UPPER[3] = { "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM" };
static const char *const DIGITS[3] = { "1234567890", "-/:;()₽&@\"", "#=+_.,?!'" };

static struct {
    os_node_t *layer;           /* the shell's top text layer */
    os_node_t *scrim, *sheet;
    os_node_t *cancel_text, *title_text, *done_text;
    os_node_t *field, *field_clip, *field_text, *caret;
    os_node_t *eye_on, *eye_off;
    kb_key_t rows[3][12];
    kb_key_t shift_key, back_key, mode_key, lang_key, space_key;

    page_t page;
    lang_t lang;
    shift_t shift_state;
    bool secret, revealed;
    bool down, moved, closing, cancelled;
    int header;                 /* 1: cancel, 2: done, 3: eye, 0: none */
    kb_key_t *press;               /* key the finger went down on */
    kb_key_t *hover;               /* key under the finger now */
    int x0, y0;

    spring_t dim;               /* scrim opacity 0..SCRIM_MAX */
    float t;                    /* seconds since the sheet opened */
    float shift_t;              /* last shift release, for the double tap */
    float hold;                 /* backspace hold time */
    bool repeating;
    float caret_t;
    bool caret_on;

    char title[TEXT_MAX], done_label[TEXT_MAX], text[TEXT_MAX];
    char display[DISPLAY_MAX];
    char title_fit[TEXT_MAX], done_fit[TEXT_MAX];
    os_text_input_cb_t cb;
    void *ctx;
} s;

/* ---- UTF-8 helpers ---- */

static size_t utf8_len(const char *p)
{
    const unsigned char c = (unsigned char)p[0];
    if (c < 0x80) {
        return 1;
    }
    if ((c & 0xE0) == 0xC0 && p[1]) {
        return 2;
    }
    if ((c & 0xF0) == 0xE0 && p[1] && p[2]) {
        return 3;
    }
    if ((c & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
        return 4;
    }
    return 1;
}

static void copy_utf8(char *dst, size_t cap, const char *src)
{
    size_t used = 0;
    for (const char *p = src ? src : ""; *p;) {
        const size_t len = utf8_len(p);
        if (used + len >= cap) {
            break;
        }
        memcpy(dst + used, p, len);
        used += len;
        p += len;
    }
    dst[used] = 0;
}

static int text_chars(const char *t)
{
    int n = 0;
    while (*t) {
        t += utf8_len(t);
        n++;
    }
    return n;
}

static void utf8_nth(const char *t, int idx, char out[8])
{
    out[0] = 0;
    for (int i = 0; *t; i++) {
        const size_t len = utf8_len(t);
        if (i == idx) {
            memcpy(out, t, len);
            out[len] = 0;
            return;
        }
        t += len;
    }
}

/* Shorten a one-line string to maxw px with an ellipsis */
static void fit_text(char *out, size_t cap, os_font_t font, int maxw, const char *in)
{
    if (!in) {
        in = "";
    }
    if (maxw <= 0) {
        out[0] = 0;
        return;
    }
    if (os_text_width(font, in) <= maxw) {
        snprintf(out, cap, "%s", in);
        return;
    }
    const int ell = os_text_width(font, "…");
    size_t used = 0;   /* bytes of `in` copied into out; the loop keeps room for "…" */
    int w = 0;
    for (const char *p = in; *p;) {
        const size_t len = utf8_len(p);
        if (used + len + 4 > cap) {
            break;
        }
        char one[8];
        memcpy(one, p, len);
        one[len] = 0;
        const int cw = os_text_width(font, one);
        if (w + cw + ell > maxw) {
            break;
        }
        memcpy(out + used, p, len);
        used += len;
        w += cw;
        p += len;
    }
    memcpy(out + used, "…", sizeof("…"));
}

/* ---- text ---- */

static void build_display(void)
{
    if (s.secret && !s.revealed) {
        const int n = text_chars(s.text);
        size_t used = 0;
        for (int i = 0; i < n && used + 3 < sizeof(s.display); i++) {
            memcpy(s.display + used, "•", 3);
            used += 3;
        }
        s.display[used] = 0;
    } else {
        snprintf(s.display, sizeof(s.display), "%s", s.text);
    }
}

/* Width of the visible part of the field: the eye button takes room on secret fields */
static int field_avail(void)
{
    return s.secret ? FIELD_W - 2 * FIELD_INSET - 26 - 8 : FIELD_W - 2 * FIELD_INSET;
}

static void field_update(void)
{
    build_display();
    os_node_set_text(s.field_text, s.display);
    const int tw = os_text_width(OS_FONT_BODY, s.display);
    const int avail = field_avail();
    /* Short text sits at the left; long text shows its tail (the caret at the right edge) */
    const int x = tw + 7 <= avail ? 2 : avail - tw - 5;
    os_node_set_pos(s.field_text, x, 0);
    os_node_set_pos(s.caret, x + tw + 3, 4);
    os_node_set_color(s.done_text, s.text[0] ? OS_COLOR_ACCENT : OS_COLOR_SECONDARY);
}

static void text_changed(void)
{
    field_update();
    s.caret_on = true;
    s.caret_t = 0;
    os_node_set_visible(s.caret, true);
}

static void insert_text(const char *ch)
{
    const size_t len = strlen(ch);
    if (strlen(s.text) + len >= sizeof(s.text)) {
        return;
    }
    strcat(s.text, ch);
    text_changed();
}

static void delete_last(void)
{
    size_t n = strlen(s.text);
    if (!n) {
        return;
    }
    n--;
    while (n > 0 && ((unsigned char)s.text[n] & 0xC0) == 0x80) {
        n--;
    }
    s.text[n] = 0;
    text_changed();
}

/* ---- keys ---- */

static void key_paint(kb_key_t *k)
{
    if (!k) {
        return;
    }
    const bool shift_on = k->kind == KT_SHIFT && s.shift_state != SHIFT_OFF;
    if (k->pressed) {
        os_node_set_color(k->box, OS_COLOR_FILL);
    } else if (shift_on) {
        os_node_set_color(k->box, OS_COLOR_TEXT);
    } else {
        os_node_set_color(k->box, OS_COLOR_GROUP);
    }
    if (k->icon) {
        /* An active shift is white with a black arrow, like iOS */
        os_node_set_color(k->icon, shift_on && !k->pressed ? OS_COLOR_BG : OS_COLOR_TEXT);
    }
}

static void key_new(kb_key_t *k, key_kind_t kind, os_icon_t icon)
{
    memset(k, 0, sizeof(*k));
    k->kind = kind;
    k->box = os_node_rect(s.sheet, 0, 0, 0, 0, KEY_RADIUS, OS_COLOR_GROUP);
    if (kind == KT_SHIFT || kind == KT_BACK || kind == KT_LANG) {
        k->icon = os_node_icon(k->box, 0, 0, icon, OS_COLOR_TEXT);
        os_icon_size(icon, &k->iw, &k->ih);
    } else {
        k->label = os_node_text(k->box, 0, 0, OS_FONT_BODY, OS_ALIGN_CENTER, OS_COLOR_TEXT, "");
    }
    k->used = false;
    os_node_set_visible(k->box, false);
}

static void key_place(kb_key_t *k, int x, int y, int w, int h)
{
    k->used = true;
    k->x = x;
    k->y = y;
    k->w = w;
    k->h = h;
    os_node_set_pos(k->box, x, y);
    os_node_set_size(k->box, w, h);
    os_node_set_visible(k->box, true);
    if (k->label) {
        os_node_set_pos(k->label, w / 2, (h - os_font_height(OS_FONT_BODY)) / 2);
    }
    if (k->icon) {
        os_node_set_pos(k->icon, (w - k->iw) / 2, (h - k->ih) / 2);
    }
}

static void key_hide(kb_key_t *k)
{
    k->used = false;
    k->pressed = false;
    os_node_set_visible(k->box, false);
}

static kb_key_t *key_at(int x, int y)
{
    for (int r = 0; r < 3; r++) {
        for (int i = 0; i < 12; i++) {
            kb_key_t *k = &s.rows[r][i];
            if (k->used && x >= k->x && x < k->x + k->w && y >= k->y && y < k->y + k->h) {
                return k;
            }
        }
    }
    kb_key_t *special[] = { &s.shift_key, &s.back_key, &s.mode_key, &s.lang_key, &s.space_key };
    for (size_t i = 0; i < sizeof(special) / sizeof(special[0]); i++) {
        kb_key_t *k = special[i];
        if (k->used && x >= k->x && x < k->x + k->w && y >= k->y && y < k->y + k->h) {
            return k;
        }
    }
    return NULL;
}

/* Place every key for the current page and language. Nodes are reused, never rebuilt. */
static void layout(void)
{
    if (s.page == PAGE_LETTERS) {
        const int key_w = s.lang == LANG_RU ? 36 : 43;
        const int counts[3] = { s.lang == LANG_RU ? 12 : 10, s.lang == LANG_RU ? 11 : 9,
                                s.lang == LANG_RU ? 9 : 7 };
        for (int r = 0; r < 3; r++) {
            const int n = counts[r];
            const int total = n * key_w + (n - 1) * KEY_GAP;
            const int x0 = r == 2 ? LETTER3_X + (LETTER3_W - total) / 2 : KEY_MARGIN + (SPAN_W - total) / 2;
            for (int i = 0; i < 12; i++) {
                if (i < n) {
                    key_place(&s.rows[r][i], x0 + i * (key_w + KEY_GAP), ROW_Y(r), key_w, KEY_H);
                } else {
                    key_hide(&s.rows[r][i]);
                }
            }
        }
        key_place(&s.shift_key, KEY_MARGIN, ROW_Y(2), SHIFT_W, KEY_H);
        key_place(&s.back_key, W - KEY_MARGIN - BACK_W, ROW_Y(2), BACK_W, KEY_H);
    } else {
        const int counts[3] = { 10, 12, 9 };
        const int widths[3] = { 43, 36, 42 };
        for (int r = 0; r < 3; r++) {
            const int n = counts[r];
            const int kw = widths[r];
            const int total = n * kw + (n - 1) * KEY_GAP;
            const int area = r == 2 ? SPAN_W - BACK_W - KEY_GAP : SPAN_W;
            const int x0 = KEY_MARGIN + (area - total) / 2;
            for (int i = 0; i < 12; i++) {
                if (i < n) {
                    key_place(&s.rows[r][i], x0 + i * (kw + KEY_GAP), ROW_Y(r), kw, KEY_H);
                } else {
                    key_hide(&s.rows[r][i]);
                }
            }
        }
        key_hide(&s.shift_key);
        key_place(&s.back_key, W - KEY_MARGIN - BACK_W, ROW_Y(2), BACK_W, KEY_H);
    }
    key_place(&s.mode_key, MODE_X, BOTTOM_Y, MODE_W, KEY_H);
    key_place(&s.lang_key, LANG_X, BOTTOM_Y, LANG_W, KEY_H);
    key_place(&s.space_key, SPACE_X, BOTTOM_Y, SPACE_W, KEY_H);
}

/* Set key captions for the current page, language and case */
static void relabel(void)
{
    if (s.page == PAGE_LETTERS) {
        const char *const *rows = s.lang == LANG_RU ? (s.shift_state == SHIFT_OFF ? RU_LOWER : RU_UPPER)
                                                     : (s.shift_state == SHIFT_OFF ? EN_LOWER : EN_UPPER);
        for (int r = 0; r < 3; r++) {
            for (int i = 0; i < 12; i++) {
                kb_key_t *k = &s.rows[r][i];
                if (!k->used) {
                    continue;
                }
                utf8_nth(rows[r], i, k->ch);
                os_node_set_text(k->label, k->ch);
            }
        }
        os_node_set_text(s.mode_key.label, "123");
    } else {
        for (int r = 0; r < 3; r++) {
            for (int i = 0; i < 12; i++) {
                kb_key_t *k = &s.rows[r][i];
                if (!k->used) {
                    continue;
                }
                utf8_nth(DIGITS[r], i, k->ch);
                os_node_set_text(k->label, k->ch);
            }
        }
        os_node_set_text(s.mode_key.label, s.lang == LANG_RU ? "АБВ" : "ABC");
    }
    os_node_set_text(s.space_key.label, s.lang == LANG_RU ? "пробел" : "space");
    key_paint(&s.shift_key);
}

/* ---- sheet ---- */

static void header_fit(void)
{
    if (s.done_label[0]) {
        fit_text(s.done_fit, sizeof(s.done_fit), OS_FONT_HEADLINE, 240, s.done_label);
        os_node_set_text(s.done_text, s.done_fit);
        os_node_set_visible(s.done_text, true);
    } else {
        os_node_set_visible(s.done_text, false);
    }
    /* The title is a line of its own: the full content width, truncated if needed */
    fit_text(s.title_fit, sizeof(s.title_fit), OS_FONT_HEADLINE, TITLE_W, s.title);
    os_node_set_text(s.title_text, s.title_fit);
}

static void build(void)
{
    s.scrim = os_node_rect(s.layer, 0, 0, W, H, 0, OS_COLOR_BG);
    os_node_set_opacity(s.scrim, 0);

    s.sheet = os_node_group(s.layer, 0, H);
    /* Dark grey sheet; the bottom corners are below the screen, so only the top ones round */
    os_node_rect(s.sheet, 0, 0, W, H + SHEET_RADIUS, SHEET_RADIUS, OS_COLOR_GROUP);

    s.cancel_text = os_node_text(s.sheet, OS_MARGIN, HEADER_TEXT_Y, OS_FONT_BODY, OS_ALIGN_LEFT, OS_COLOR_ACCENT,
                                 "Отмена");
    s.title_text = os_node_text(s.sheet, W / 2, TITLE_TEXT_Y, OS_FONT_HEADLINE, OS_ALIGN_CENTER, OS_COLOR_TEXT,
                                "");
    s.done_text = os_node_text(s.sheet, W - OS_MARGIN, HEADER_TEXT_Y, OS_FONT_HEADLINE, OS_ALIGN_RIGHT,
                               OS_COLOR_SECONDARY, "");

    s.field = os_node_rect(s.sheet, FIELD_X, FIELD_Y, FIELD_W, FIELD_H, OS_RADIUS_S, OS_COLOR_BG);
    s.field_clip = os_node_group(s.sheet, FIELD_X + FIELD_INSET,
                                 FIELD_Y + (FIELD_H - os_font_height(OS_FONT_BODY)) / 2);
    scene_set_clip(s.field_clip, field_avail(), os_font_height(OS_FONT_BODY));
    s.field_text = os_node_text(s.field_clip, 2, 0, OS_FONT_BODY, OS_ALIGN_LEFT, OS_COLOR_TEXT, "");
    s.caret = os_node_rect(s.field_clip, 3, 4, 2, os_font_height(OS_FONT_BODY) - 8, 1, OS_COLOR_ACCENT);

    int ew, eh;
    os_icon_size(OS_ICON_EYE, &ew, &eh);
    const int ex = FIELD_X + FIELD_W - FIELD_INSET - ew;
    const int ey = FIELD_Y + (FIELD_H - eh) / 2;
    s.eye_on = os_node_icon(s.sheet, ex, ey, OS_ICON_EYE, OS_COLOR_TEXT);
    s.eye_off = os_node_icon(s.sheet, ex, ey, OS_ICON_EYE_OFF, OS_COLOR_TEXT);
    os_node_set_visible(s.eye_on, false);
    os_node_set_visible(s.eye_off, s.secret);

    os_node_rect(s.sheet, 0, PANEL_Y, W, H - PANEL_Y, 0, OS_COLOR_BG);

    for (int r = 0; r < 3; r++) {
        for (int i = 0; i < 12; i++) {
            key_new(&s.rows[r][i], KT_CHAR, 0);
        }
    }
    key_new(&s.shift_key, KT_SHIFT, OS_ICON_KEY_SHIFT);
    key_new(&s.back_key, KT_BACK, OS_ICON_KEY_BACKSPACE);
    key_new(&s.mode_key, KT_MODE, 0);
    key_new(&s.lang_key, KT_LANG, OS_ICON_KEY_LANG);
    key_new(&s.space_key, KT_SPACE, 0);

    header_fit();
    layout();
    relabel();
    field_update();

    s.dim = (spring_t){ .target = SCRIM_MAX };
    s.caret_on = true;
    s.caret_t = 0;
    os_node_set_visible(s.caret, true);
    os_node_animate_pos(s.sheet, 0, 0, NULL, NULL);
}

static void reset(void)
{
    s.layer = NULL;
    s.scrim = s.sheet = NULL;
    s.cancel_text = s.title_text = s.done_text = NULL;
    s.field = s.field_clip = s.field_text = s.caret = NULL;
    s.eye_on = s.eye_off = NULL;
    memset(s.rows, 0, sizeof(s.rows));
    memset(&s.shift_key, 0, sizeof(s.shift_key));
    memset(&s.back_key, 0, sizeof(s.back_key));
    memset(&s.mode_key, 0, sizeof(s.mode_key));
    memset(&s.lang_key, 0, sizeof(s.lang_key));
    memset(&s.space_key, 0, sizeof(s.space_key));
    s.page = PAGE_LETTERS;
    s.lang = LANG_RU;
    s.shift_state = SHIFT_OFF;
    s.secret = s.revealed = false;
    s.down = s.moved = s.closing = s.cancelled = false;
    s.repeating = false;
    s.header = 0;
    s.press = s.hover = NULL;
    s.x0 = s.y0 = 0;
    s.hold = 0;
    s.caret_t = 0;
    s.caret_on = true;
    s.title[0] = s.done_label[0] = s.text[0] = s.display[0] = 0;
    s.title_fit[0] = s.done_fit[0] = 0;
    s.cb = NULL;
    s.ctx = NULL;
}

static void sheet_hidden(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    char out[TEXT_MAX];
    const bool cancelled = s.cancelled;
    memcpy(out, s.text, sizeof(out));
    os_text_input_cb_t cb = s.cb;
    void *cbctx = s.ctx;
    os_node_destroy(s.sheet);
    os_node_destroy(s.scrim);
    reset();
    if (cb) {
        cb(cancelled ? NULL : out, cbctx);
    }
}

static void finish(bool cancelled)
{
    if (!s.sheet || s.closing) {
        return;
    }
    s.closing = true;
    s.cancelled = cancelled;
    s.dim.target = 0;
    s.down = false;
    s.press = NULL;
    if (s.hover) {
        s.hover->pressed = false;
        s.hover = NULL;
    }
    os_node_set_visible(s.caret, false);
    os_node_animate_pos(s.sheet, 0, H, sheet_hidden, NULL);
}

/* ---- key actions ---- */

static void shift_tap(void)
{
    if (s.shift_state == SHIFT_CAPS) {
        s.shift_state = SHIFT_OFF;
    } else if (s.shift_state == SHIFT_ON) {
        s.shift_state = s.t - s.shift_t <= DOUBLE_TAP ? SHIFT_CAPS : SHIFT_OFF;
    } else {
        s.shift_state = SHIFT_ON;
    }
    s.shift_t = s.t;
    relabel();
}

static void activate(kb_key_t *k)
{
    switch (k->kind) {
    case KT_CHAR:
        insert_text(k->ch);
        if (s.shift_state == SHIFT_ON) {
            s.shift_state = SHIFT_OFF;
            relabel();
        }
        break;
    case KT_SPACE:
        insert_text(" ");
        break;
    case KT_SHIFT:
        shift_tap();
        break;
    case KT_BACK:
        delete_last();
        break;
    case KT_MODE:
        s.page = s.page == PAGE_LETTERS ? PAGE_DIGITS : PAGE_LETTERS;
        s.shift_state = SHIFT_OFF;
        layout();
        relabel();
        break;
    case KT_LANG:
        s.lang = s.lang == LANG_RU ? LANG_EN : LANG_RU;
        s.shift_state = SHIFT_OFF;
        layout();
        relabel();
        break;
    }
}

static void set_hover(kb_key_t *k)
{
    if (s.hover == k) {
        return;
    }
    if (s.hover) {
        s.hover->pressed = false;
        key_paint(s.hover);
    }
    s.hover = k;
    if (k) {
        k->pressed = true;
        key_paint(k);
    }
}

/* ---- header buttons ---- */

/* 1 cancel, 2 done, 3 eye, 0 none */
static int header_at(int x, int y)
{
    if (y >= HEADER_TOUCH_Y && y < HEADER_TOUCH_Y + HEADER_H) {
        if (x < CANCEL_W) {
            return 1;
        }
        const int done_left = W - OS_MARGIN - os_text_width(OS_FONT_HEADLINE, s.done_fit);
        if (s.done_label[0] && x >= done_left - 8) {
            return 2;
        }
    }
    if (s.secret && x >= EYE_BOX_X && x < EYE_BOX_X + EYE_BOX_W && y >= FIELD_Y && y < FIELD_Y + FIELD_H) {
        return 3;
    }
    return 0;
}

static void header_activate(int h)
{
    if (h == 1) {
        finish(true);
    } else if (h == 2) {
        if (s.text[0]) {
            finish(false);
        }
    } else if (h == 3) {
        s.revealed = !s.revealed;
        os_node_set_visible(s.eye_on, s.revealed);
        os_node_set_visible(s.eye_off, !s.revealed);
        text_changed();
    }
}

/* ---- public ---- */

void os_text_input(const char *title, const char *initial, bool secret, const char *done_label,
                   os_text_input_cb_t cb, void *ctx)
{
    if (s.sheet) {
        return;     /* one sheet at a time */
    }
    if (lock_sleeping() || lock_covers() || lock_menu_open()) {
        return;
    }
    s.layer = shell_text_layer();
    if (!s.layer) {
        return;
    }
    s.page = PAGE_LETTERS;
    s.lang = secret ? LANG_EN : LANG_RU;
    s.shift_state = SHIFT_OFF;
    s.secret = secret;
    s.revealed = false;
    s.cancelled = false;
    s.closing = false;
    s.down = false;
    s.press = s.hover = NULL;
    s.header = 0;
    s.t = 0;
    s.shift_t = -10.0f;
    s.hold = 0;
    s.repeating = false;
    copy_utf8(s.title, sizeof(s.title), title);
    copy_utf8(s.done_label, sizeof(s.done_label), done_label);
    copy_utf8(s.text, sizeof(s.text), initial);
    s.cb = cb;
    s.ctx = ctx;
    build();
}

bool keyboard_open(void)
{
    return s.sheet != NULL;
}

void keyboard_down(int x, int y)
{
    if (!s.sheet || s.closing) {
        return;
    }
    s.down = true;
    s.moved = false;
    s.x0 = x;
    s.y0 = y;
    s.hold = 0;
    s.repeating = false;
    kb_key_t *k = key_at(x, y);
    s.press = k;
    s.header = k ? 0 : header_at(x, y);
    set_hover(k);
}

void keyboard_move(int x, int y)
{
    if (!s.sheet || !s.down || s.closing) {
        return;
    }
    const int dx = x > s.x0 ? x - s.x0 : s.x0 - x;
    const int dy = y > s.y0 ? y - s.y0 : s.y0 - y;
    if (dx > TOUCH_SLOP || dy > TOUCH_SLOP) {
        s.moved = true;
    }
    set_hover(key_at(x, y));
}

void keyboard_up(int x, int y)
{
    if (!s.sheet || !s.down) {
        return;
    }
    const bool on_press = s.press && key_at(x, y) == s.press;
    kb_key_t *act = on_press ? s.press : NULL;
    set_hover(NULL);
    if (act) {
        if (act->kind == KT_BACK) {
            if (!s.repeating) {
                delete_last();
            }
        } else {
            activate(act);
        }
    } else if (!s.moved) {
        const int h = s.header;
        if (h && h == header_at(x, y)) {
            header_activate(h);
        }
    }
    s.press = NULL;
    s.header = 0;
    s.down = false;
    s.repeating = false;
    s.hold = 0;
}

void keyboard_frame(float dt)
{
    s.t += dt;
    if (!s.sheet) {
        return;
    }
    spring_step(&s.dim, dt);
    const int o = (int)lroundf(s.dim.x);
    os_node_set_opacity(s.scrim, (uint8_t)(o < 0 ? 0 : o > 255 ? 255 : o));
    if (s.closing) {
        return;
    }
    /* Caret: two changes per second only, so the frame loop stays idle while nothing is typed */
    s.caret_t += dt;
    while (s.caret_t >= BLINK) {
        s.caret_t -= BLINK;
        s.caret_on = !s.caret_on;
        os_node_set_visible(s.caret, s.caret_on);
    }
    /* Backspace held: one delete after 0.5 s, then every 0.1 s */
    if (s.down && s.press && s.press == s.hover && s.press->kind == KT_BACK) {
        s.hold += dt;
        if (!s.repeating) {
            if (s.hold >= HOLD_DELAY) {
                s.repeating = true;
                s.hold -= HOLD_DELAY;
                delete_last();
            }
        }
        if (s.repeating) {
            while (s.hold >= HOLD_REPEAT) {
                s.hold -= HOLD_REPEAT;
                delete_last();
            }
        }
    }
}

void keyboard_cancel_now(void)
{
    if (!s.sheet) {
        return;
    }
    os_text_input_cb_t cb = s.cb;
    void *ctx = s.ctx;
    os_node_destroy(s.sheet);
    os_node_destroy(s.scrim);
    reset();
    if (cb) {
        cb(NULL, ctx);
    }
}
