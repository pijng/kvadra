/*
 * Andromeda: the voice assistant screen the system opens when its wake word is heard.
 *
 * A friendly face on black: two capsule eyes that blink and drift a little, a smile line and a
 * caption. Only opaque rectangles, so a frame costs no blending and only the eye rows redraw
 * while the face moves. The face springs in when the app becomes visible; every wake word while
 * it is open makes the eyes perk up briefly.
 *
 * Timing: the 1 Hz OS_EVT_TIME_TICK drives the blink/drift schedule; short animations (the
 * spring-in, the perk-up) are stepped by a one-frame chain of os_node_animate_pos completion
 * callbacks, so nothing busy-loops and no timer is owned by the app.
 */
#include <string.h>

#include "apps.h"

/* Face geometry (final, full size). The eyes are capsules: a 70 x 110 rounded rect with r 35. */
#define EYE_W           70
#define EYE_H           110
#define EYE_CY          205
#define EYE_CX_L        175
#define EYE_CX_R        305
#define EYE_TOP         (EYE_CY - EYE_H / 2)        /* 150 */
#define MOUTH_CX        OS_SCREEN_W / 2             /* 240 */
#define MOUTH_CY        312
#define MOUTH_W         140
#define MOUTH_H         26
#define CAPTION_Y       400

/* Eyelid curtains: half-eye black rects slide in from above and below. Closed, they leave a
 * 10 px sliver in the middle, so the visible eye height goes 110 -> 10 -> 110. */
#define LID_H           (EYE_H / 2 - 5)             /* 50 */
#define LID_TOP_OPEN    (-LID_H)                    /* -50 */
#define LID_TOP_CLOSED  0
#define LID_BOT_OPEN    EYE_H                       /* 110 */
#define LID_BOT_CLOSED  (EYE_H - LID_H)             /* 60 */

#define BG              OS_COLOR_BG
#define EYE_COLOR       OS_COLOR_TEXT
#define CHAIN_MAX_WAIT  120                         /* frames to wait for the foreground */

enum { MODE_IDLE, MODE_APPEAR, MODE_PERK, MODE_SPEAK };

/* Face size in percent of full: ease-out with a small overshoot, then the perk-up pulse. */
static const uint8_t APPEAR_PCT[] = { 55, 63, 71, 78, 85, 90, 95, 98, 100, 102, 103, 102, 101, 100, 100 };
static const uint8_t PERK_PCT[] = { 100, 104, 107, 109, 110, 110, 109, 107, 105, 102, 100 };

/* Seconds without speech after which the assistant leaves (Siri/Alice-like: a few seconds) */
#define QUIET_CLOSE_S       6

static struct {
    int quiet_s;                    /* seconds without speech while in front */
    os_node_t *clock;           /* hidden 1x1 node: the one-frame animation chain rides on it */
    os_node_t *eye[2];          /* eye group, the node that drifts */
    os_node_t *eye_rect[2];
    os_node_t *lid_top[2], *lid_bot[2];
    os_node_t *mouth;
    os_node_t *caption;
    int base_x[2], base_y;
    int mode, step, wait;
    bool chain, in_tick, fg_seen;
    bool blink;                 /* eyelids are closing/closing back */
    bool want_perk;             /* a wake word asked for the perk-up */
    int blink_in, drift_in;     /* seconds until the next one */
    uint32_t rng;
    /* Voice session (assistant.c) reactions */
    int ast;                    /* last os_assist_state_t */
    bool assist_ok;             /* the relay session started (configured) */
    bool sleepy;                /* connecting: the upper lids cover half the eyes */
    bool eyes_up;               /* thinking: the eyes drift up */
    bool want_speak;            /* speaking: start the mouth loop after the current animation */
    int quit_in;                /* seconds until os_app_quit (ended/error), 0 = none */
} s;

/* Mouth loop while speaking: 16 frames at ~60 fps is ~3.75 Hz; 35 +- 9 px is 26..44 px high. */
static const int8_t MOUTH_WAVE[16] = { 0, 3, 6, 8, 9, 8, 6, 3, 0, -3, -6, -8, -9, -8, -6, -3 };

/* Local LCG: the app pulls no libc rand and no extra component for the drift. */
static uint32_t rnd(void)
{
    s.rng = s.rng * 1664525u + 1013904223u;
    return s.rng >> 16;
}

static int rnd_off(void)
{
    return (int)(rnd() % 13u) - 6;      /* -6..6 px */
}

/* Resize the face to pct of full, keeping every part centred where it was. Touches only the
 * children, so a drift animation running on the eye groups is left alone. */
static void apply_shape(int pct)
{
    const int w = (EYE_W * pct + 50) / 100;
    const int h = (EYE_H * pct + 50) / 100;
    const int rx = (EYE_W - w) / 2;
    const int ry = (EYE_H - h) / 2;
    const int lh = (h * LID_H + EYE_H / 2) / EYE_H;
    for (int i = 0; i < 2; i++) {
        os_node_set_size(s.eye_rect[i], w, h);
        os_node_set_pos(s.eye_rect[i], rx, ry);
        os_node_set_size(s.lid_top[i], w, lh);
        os_node_set_pos(s.lid_top[i], rx, ry - lh);
        os_node_set_size(s.lid_bot[i], w, lh);
        os_node_set_pos(s.lid_bot[i], rx, ry + h);
    }
    const int mw = (MOUTH_W * pct + 50) / 100;
    const int mh = (MOUTH_H * pct + 50) / 100;
    os_node_set_size(s.mouth, mw, mh);
    os_node_set_pos(s.mouth, MOUTH_CX - mw / 2, MOUTH_CY - mh / 2);
    /* Connecting: the upper curtain covers half the eye. Re-applied here so the spring-in and
     * the perk-up do not open the eyes while the session is still connecting. */
    if (s.sleepy) {
        for (int i = 0; i < 2; i++) {
            os_node_set_size(s.lid_top[i], w, h / 2);
            os_node_set_pos(s.lid_top[i], rx, ry);
        }
    }
}

/* ---- eyelids ---- */

static void blink_open_done(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    s.blink = false;
    apply_shape(100);               /* restores the sleepy lids after a blink that raced a state */
}

static void blink_close_done(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    for (int i = 0; i < 2; i++) {
        os_node_animate_pos(s.lid_top[i], 0, LID_TOP_OPEN, i == 0 ? blink_open_done : NULL, NULL);
        os_node_animate_pos(s.lid_bot[i], 0, LID_BOT_OPEN, NULL, NULL);
    }
}

static void blink_start(void)
{
    s.blink = true;
    for (int i = 0; i < 2; i++) {
        os_node_animate_pos(s.lid_top[i], 0, LID_TOP_CLOSED, i == 0 ? blink_close_done : NULL, NULL);
        os_node_animate_pos(s.lid_bot[i], 0, LID_BOT_CLOSED, NULL, NULL);
    }
}

static void drift_eyes(void)
{
    for (int i = 0; i < 2; i++) {
        os_node_animate_pos(s.eye[i], s.base_x[i] + rnd_off(), s.base_y + rnd_off(), NULL, NULL);
    }
}

/* ---- voice session reactions (assistant.c → OS_EVT_ASSISTANT) ---- */

static void chain_start(void);

static void caption_set(const char *text)
{
    if (s.caption) {
        os_node_set_text(s.caption, text);
    }
}

/* Mouth height 26..44 px, centred where the smile was */
static void mouth_set(int h)
{
    os_node_set_size(s.mouth, MOUTH_W, h);
    os_node_set_pos(s.mouth, MOUTH_CX - MOUTH_W / 2, MOUTH_CY - h / 2);
}

/* Connecting: the upper lids cover half of each eye. Only while no spring animation runs;
 * apply_shape() keeps the lids like this for the rest of the animation. */
static void set_sleepy(bool on)
{
    if (s.sleepy == on) {
        return;
    }
    s.sleepy = on;
    if (s.mode == MODE_IDLE && !s.blink) {
        apply_shape(100);
    }
}

/* Thinking: the eyes drift up from their rest position (and back) */
static void set_eyes_up(bool on)
{
    if (s.eyes_up == on) {
        return;
    }
    s.eyes_up = on;
    for (int i = 0; i < 2; i++) {
        os_node_animate_pos(s.eye[i], s.base_x[i], s.base_y + (on ? -14 : 0), NULL, NULL);
    }
}

static void stop_speaking_face(void)
{
    s.want_speak = false;
    if (s.mode == MODE_SPEAK) {
        s.mode = MODE_IDLE;
    }
    mouth_set(MOUTH_H);
}

static const char *error_caption(const char *code)
{
    if (!strcmp(code, "network")) {
        return "Нет связи с relay";
    }
    if (!strcmp(code, "auth")) {
        return "Войдите в ChatGPT заново";
    }
    if (!strcmp(code, "quota")) {
        return "Закончился лимит ChatGPT";
    }
    return "Ошибка ассистента";
}

static void assistant_face(int state, const char *code)
{
    s.ast = state;
    switch (state) {
    case OS_ASSIST_CONNECTING:
        set_sleepy(true);
        set_eyes_up(false);
        stop_speaking_face();
        caption_set("Подключаюсь…");
        break;
    case OS_ASSIST_LISTENING:
        set_sleepy(false);
        set_eyes_up(false);
        stop_speaking_face();
        s.quiet_s = 0;
        caption_set("Слушаю…");
        break;
    case OS_ASSIST_THINKING:
        set_sleepy(false);
        set_eyes_up(true);
        stop_speaking_face();
        caption_set("Думаю…");
        break;
    case OS_ASSIST_SPEAKING:
        set_sleepy(false);
        set_eyes_up(false);
        caption_set("Говорю…");
        s.want_speak = true;
        chain_start();
        break;
    case OS_ASSIST_ENDED:
        set_sleepy(false);
        set_eyes_up(false);
        stop_speaking_face();
        caption_set("Готово");
        s.quit_in = 2;              /* the session is over: leave after a beat */
        break;
    case OS_ASSIST_ERROR:
        set_sleepy(false);
        set_eyes_up(false);
        stop_speaking_face();
        caption_set(error_caption(code));
        s.quit_in = 3;
        break;
    default:
        break;
    }
}

/* ---- one-frame animation chain ---- */

static bool tick_step(void)
{
    for (;;) {
        switch (s.mode) {
        case MODE_APPEAR:
            if (!s.fg_seen) {
                if (os_app_foreground() == &app_andromeda) {
                    s.fg_seen = true;
                } else if (++s.wait < CHAIN_MAX_WAIT) {
                    return true;            /* the shell is still flying the app in */
                } else {
                    s.fg_seen = true;       /* never shown: finish at full size unnoticed */
                }
                s.wait = 0;
            }
            s.step++;
            if (s.step < (int)(sizeof(APPEAR_PCT) / sizeof(APPEAR_PCT[0]))) {
                apply_shape(APPEAR_PCT[s.step]);
                return true;
            }
            apply_shape(100);
            s.mode = MODE_IDLE;
            break;

        case MODE_PERK:
            s.step++;
            if (s.step < (int)(sizeof(PERK_PCT) / sizeof(PERK_PCT[0]))) {
                apply_shape(PERK_PCT[s.step]);
                return true;
            }
            apply_shape(100);
            s.mode = MODE_IDLE;
            break;

        case MODE_SPEAK:
            if (s.ast != OS_ASSIST_SPEAKING) {
                mouth_set(MOUTH_H);
                s.mode = MODE_IDLE;
                break;
            }
            s.step = (s.step + 1) & 15;
            mouth_set(35 + MOUTH_WAVE[s.step]);
            return true;

        default:
            if (s.want_speak) {
                s.want_speak = false;
                s.step = 0;
                s.mode = MODE_SPEAK;
                break;                  /* re-enter: the speak case draws the first frame */
            }
            if (!s.want_perk) {
                return false;
            }
            if (os_app_foreground() != &app_andromeda) {
                if (++s.wait < CHAIN_MAX_WAIT) {
                    return true;            /* the wake-word launch is on its way */
                }
                s.want_perk = false;
                s.wait = 0;
                return false;
            }
            s.wait = 0;
            if (s.blink) {
                return true;                /* let the eyelids finish first */
            }
            s.want_perk = false;
            s.step = 0;
            s.mode = MODE_PERK;
            break;
        }
    }
}

static void tick_done(os_node_t *node, void *ctx);

/* Ride one more frame. When all 16 animation slots are taken, os_node_animate_pos calls the
 * done callback synchronously; in_tick turns that into "finish at the end state" instead of
 * recursing. */
static void chain_arm(void)
{
    s.chain = true;
    s.in_tick = true;
    os_node_animate_pos(s.clock, 0, 0, tick_done, NULL);
    s.in_tick = false;
}

static void tick_done(os_node_t *node, void *ctx)
{
    (void)node;
    (void)ctx;
    if (s.in_tick) {
        s.chain = false;
        s.want_perk = false;
        s.mode = MODE_IDLE;
        apply_shape(100);
        return;
    }
    s.chain = false;
    if (tick_step()) {
        chain_arm();
    }
}

static void chain_start(void)
{
    if (!s.chain) {
        chain_arm();
    }
}

/* ---- app callbacks ---- */

static void create(os_node_t *root)
{
    /* Opaque black background: the screen swallows touches and AMOLED pixels stay off. */
    os_node_rect(root, 0, 0, OS_SCREEN_W, OS_SCREEN_H, 0, BG);

    s.clock = os_node_rect(root, 0, 0, 1, 1, 0, BG);
    os_node_set_visible(s.clock, false);

    s.base_y = EYE_TOP;
    s.base_x[0] = EYE_CX_L - EYE_W / 2;
    s.base_x[1] = EYE_CX_R - EYE_W / 2;
    for (int i = 0; i < 2; i++) {
        os_node_t *eye = os_node_group(root, s.base_x[i], s.base_y);
        s.eye[i] = eye;
        s.eye_rect[i] = os_node_rect(eye, 0, 0, EYE_W, EYE_H, EYE_W / 2, EYE_COLOR);
        s.lid_top[i] = os_node_rect(eye, 0, LID_TOP_OPEN, EYE_W, LID_H, 0, BG);
        s.lid_bot[i] = os_node_rect(eye, 0, LID_BOT_OPEN, EYE_W, LID_H, 0, BG);
    }

    s.mouth = os_node_rect(root, MOUTH_CX - MOUTH_W / 2, MOUTH_CY - MOUTH_H / 2, MOUTH_W, MOUTH_H,
                           MOUTH_H / 2, EYE_COLOR);
    s.caption = os_node_text(root, MOUTH_CX, CAPTION_Y, OS_FONT_BODY, OS_ALIGN_CENTER,
                             OS_COLOR_SECONDARY, "Слушаю…");

    s.rng = 0x9E3779B9u;
    s.mode = MODE_APPEAR;
    s.step = 0;
    s.wait = 0;
    s.fg_seen = false;
    s.blink = false;
    s.want_perk = false;
    s.want_speak = false;
    s.sleepy = false;
    s.eyes_up = false;
    s.quit_in = 0;
    s.blink_in = 3 + (int)(rnd() % 3u);     /* 3..5 s */
    s.drift_in = 1 + (int)(rnd() % 2u);     /* 1..2 s */
    apply_shape(APPEAR_PCT[0]);
    chain_start();

    /* Open on the wake word: start the relay session. Without a relay the face keeps the old
     * behaviour (a tap-to-talk screen that closes after QUIET_CLOSE_S quiet seconds). */
    s.assist_ok = assistant_start() == ESP_OK;
    const int ast = assistant_state();
    if (ast != OS_ASSIST_IDLE) {
        assistant_face(ast, "internal");
    } else if (s.assist_ok) {
        assistant_face(OS_ASSIST_CONNECTING, NULL);
    }
}

static void destroy(void)
{
    assistant_stop();
    memset(&s, 0, sizeof(s));
}

static void event(const os_event_t *e)
{
    if (e->id == OS_EVT_ASSISTANT) {
        assistant_face(e->value, e->key);
        return;
    }
    if (e->id == OS_EVT_VOICE_ACTIVITY) {
        s.quiet_s = 0;
        return;
    }
    if (e->id == OS_EVT_WAKE_WORD) {
        if (!s.clock) {
            return;
        }
        s.quiet_s = 0;
        s.want_perk = true;
        chain_start();                      /* perks now, or once the launch brings us forward */
        return;
    }
    if (e->id != OS_EVT_TIME_TICK) {
        return;
    }
    /* Ended/error captions stay for a moment, then the assistant leaves (also from the back) */
    if (s.quit_in > 0 && --s.quit_in == 0) {
        s.quit_in = 0;
        os_app_quit("andromeda");
        return;
    }
    if (os_app_foreground() != &app_andromeda) {
        s.quiet_s = 0;
        return;                             /* paused in the background */
    }
    /* Nobody speaks: leave, and be gone from the switcher too. With a live session only the
     * listening state counts — connecting, thinking and a speaking answer are not silence. */
    if (s.assist_ok && assistant_state() != OS_ASSIST_LISTENING) {
        s.quiet_s = 0;
    } else if (++s.quiet_s >= QUIET_CLOSE_S) {
        s.quiet_s = 0;
        os_app_quit("andromeda");
        return;
    }

    if (s.drift_in > 0 && --s.drift_in == 0) {
        s.drift_in = 1 + (int)(rnd() % 2u);
        if (!s.eyes_up) {
            drift_eyes();
        }
    }
    if (s.blink || s.mode != MODE_IDLE || s.sleepy) {
        return;
    }
    if (s.blink_in > 0 && --s.blink_in == 0) {
        s.blink_in = 3 + (int)(rnd() % 3u);
        blink_start();
    }
}

const os_app_t app_andromeda = {
    .id = "andromeda",
    .name = "Андромеда",
    .color = OS_COLOR_ACCENT,
    .icon = OS_ICON_MIC,
    .create = create,
    .destroy = destroy,
    .event = event,
};
