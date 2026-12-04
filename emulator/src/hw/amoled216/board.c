/*
 * Waveshare ESP32-S3-Touch-AMOLED-2.16 board: machine "esp32s3-amoled216"
 *
 * Wires the board's chips to the ESP32-S3 SoC (pins from the board schematic), turns host
 * input into touches and button presses, and serves a line-based control channel for scripted
 * input and screenshots.
 *
 * Machine properties:
 *   control=<chardev id>   control channel (see "help" on it)
 *   te-gpio=<n>|none       route the panel TE output to GPIO n (not wired on the real board)
 *   window=<64..1920>      window side in host pixels/points (default 480: one panel pixel each)
 *   unit=<64..1920>        window side at scale 1 (true panel size), default 480
 *   refresh-mhz=<mHz>      panel refresh rate, default 60000
 *
 * Host keys: P = PWR short press, L = PWR long press, B = BOOT (held while the key is held),
 * 1..4 = window scale (x unit).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/boards.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/i2c/i2c.h"
#include "sysemu/reset.h"
#include "chardev/char-fe.h"
#include "ui/input.h"
#include "hw/amoled216/soc.h"
#include "hw/amoled216/co5300.h"
#include "hw/amoled216/i2c_devices.h"

/* Board pins (schematic, GPIO table) */
#define PIN_BOOT        0
#define PIN_TP_INT      11
#define PIN_LCD_CS      12
#define PIN_LCD_RESET   39
#define PIN_TP_RESET    40
#define FSPICS0_OUT_IDX 110

#define GESTURE_STEP_NS (8 * SCALE_MS)
/* A lifted finger stays lifted at least this long before the gesture counts as done: the touch
 * controller reports at its own rate, so a next touch at once would hide the lift (no finger
 * taps twice within a few milliseconds) */
#define GESTURE_LIFT_NS (40 * SCALE_MS)
#define CTL_LINE_MAX    512

typedef struct Amoled216Board {
    /* machine properties */
    char *control_id;
    int te_gpio;
    uint32_t window;
    uint32_t unit;
    uint32_t hidpi;             /* physical pixels per point of the host screen */
    uint32_t refresh_mhz;

    DeviceState *panel;
    DeviceState *spi2;                  /* the panel's SPI master (fault injection) */
    DeviceState *touch;
    DeviceState *pmu;
    qemu_irq boot_pin;

    /* host pointer */
    bool ptr_down;
    int ptr_x, ptr_y;
    bool ptr_dirty;

    /* scripted gesture: linear move from (x0,y0) to (x1,y1), then lift */
    QEMUTimer *gesture_timer;
    int64_t gesture_start_ns;
    int64_t gesture_len_ns;
    int gx0, gy0, gx1, gy1;
    bool gesture_active;
    bool gesture_lifted;       /* released, waiting GESTURE_LIFT_NS before "done" */

    CharBackend ctl;
    char line[CTL_LINE_MAX];
    size_t line_len;
} Amoled216Board;

static Amoled216Board board = {
    .te_gpio = -1, .window = CO5300_WIDTH, .unit = CO5300_WIDTH, .hidpi = 1, .refresh_mhz = 60000,
};

/* Window side in points; the picture is rendered at the screen's physical resolution */
static bool set_window_points(uint32_t points, Error **errp)
{
    if (!co5300_set_window(board.panel, points * board.hidpi, errp)) {
        return false;
    }
    board.window = points;
    return true;
}

/* Window = scale x the true-size unit */
static bool set_scale(double scale, Error **errp)
{
    return set_window_points((uint32_t)(board.unit * scale + 0.5), errp);
}

bool amoled216_is_board(MachineState *machine)
{
    return object_dynamic_cast(OBJECT(machine), TYPE_ESP32S3_AMOLED216_MACHINE) != NULL;
}

static int clamp_coord(int v)
{
    return MAX(0, MIN(v, CO5300_WIDTH - 1));
}

static void touch(bool down, int x, int y)
{
    cst9220_set_touch(board.touch, down, clamp_coord(x), clamp_coord(y));
}

/* ---------- host input ---------- */

static void input_event(DeviceState *dev, QemuConsole *src, InputEvent *evt)
{
    switch (evt->type) {
    case INPUT_EVENT_KIND_ABS: {
        InputMoveEvent *m = evt->u.abs.data;
        const int span = INPUT_EVENT_ABS_MAX - INPUT_EVENT_ABS_MIN + 1;
        const int v = (int)((int64_t)(m->value - INPUT_EVENT_ABS_MIN) * CO5300_WIDTH / span);
        if (m->axis == INPUT_AXIS_X) {
            board.ptr_x = v;
        } else if (m->axis == INPUT_AXIS_Y) {
            board.ptr_y = v;
        }
        /* A move only matters with the finger down, but must not cancel a pending button change
         * queued before it in the same batch (Cocoa sends the button, then the position) */
        board.ptr_dirty |= board.ptr_down;
        break;
    }
    case INPUT_EVENT_KIND_BTN: {
        InputBtnEvent *b = evt->u.btn.data;
        if (b->button == INPUT_BUTTON_LEFT) {
            board.ptr_down = b->down;
            board.ptr_dirty = true;
        }
        break;
    }
    case INPUT_EVENT_KIND_KEY: {
        InputKeyEvent *k = evt->u.key.data;
        const int code = qemu_input_key_value_to_qcode(k->key);
        if (code == Q_KEY_CODE_P && k->down) {
            axp2101_press_pwr(board.pmu, false);
        } else if (code == Q_KEY_CODE_L && k->down) {
            axp2101_press_pwr(board.pmu, true);
        } else if (code == Q_KEY_CODE_B) {
            qemu_set_irq(board.boot_pin, !k->down);
        } else if (code >= Q_KEY_CODE_1 && code <= Q_KEY_CODE_4 && k->down) {
            Error *err = NULL;
            if (!set_scale(code - Q_KEY_CODE_1 + 1, &err)) {
                warn_report_err(err);
            }
        }
        break;
    }
    default:
        break;
    }
}

static void input_sync(DeviceState *dev)
{
    if (board.ptr_dirty && !board.gesture_active) {
        touch(board.ptr_down, board.ptr_x, board.ptr_y);
    }
    board.ptr_dirty = false;
}

static const QemuInputHandler input_handler = {
    .name = "amoled216 touch + buttons",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS | INPUT_EVENT_MASK_KEY,
    .event = input_event,
    .sync = input_sync,
};

/* ---------- control channel ---------- */

static void ctl_reply(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void ctl_reply(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    g_autofree char *msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    g_autofree char *line = g_strdup_printf("%s\n", msg);
    qemu_chr_fe_write_all(&board.ctl, (const uint8_t *)line, strlen(line));
}

static void gesture_step(void *opaque)
{
    const int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    const int64_t t = now - board.gesture_start_ns;

    if (board.gesture_lifted) {
        board.gesture_lifted = false;
        board.gesture_active = false;
        ctl_reply("event gesture-done");
        return;
    }
    if (t >= board.gesture_len_ns) {
        touch(true, board.gx1, board.gy1);
        touch(false, board.gx1, board.gy1);
        board.gesture_lifted = true;
        timer_mod(board.gesture_timer, now + GESTURE_LIFT_NS);
        return;
    }
    const int x = board.gx0 + (int)((int64_t)(board.gx1 - board.gx0) * t / board.gesture_len_ns);
    const int y = board.gy0 + (int)((int64_t)(board.gy1 - board.gy0) * t / board.gesture_len_ns);
    touch(true, x, y);
    timer_mod(board.gesture_timer, now + GESTURE_STEP_NS);
}

static void gesture_begin(int x0, int y0, int x1, int y1, int ms)
{
    board.gx0 = x0;
    board.gy0 = y0;
    board.gx1 = x1;
    board.gy1 = y1;
    board.gesture_len_ns = (int64_t)MAX(ms, 1) * SCALE_MS;
    board.gesture_start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    board.gesture_active = true;
    touch(true, x0, y0);
    timer_mod(board.gesture_timer, board.gesture_start_ns + MIN(GESTURE_STEP_NS, board.gesture_len_ns));
}

static void ctl_command(char *line)
{
    g_auto(GStrv) argv = g_strsplit_set(g_strstrip(line), " \t", -1);
    const int argc = g_strv_length(argv);
    int v[5] = { 0 };

    if (argc == 0 || !argv[0][0]) {
        return;
    }
    for (int i = 1; i < argc && i <= 5; i++) {
        v[i - 1] = atoi(argv[i]);
    }

    if (!strcmp(argv[0], "help")) {
        ctl_reply("ok commands: touch down|move X Y; touch up; tap X Y [MS]; swipe X0 Y0 X1 Y1 MS; "
                  "key pwr|pwr-long|boot-down|boot-up; shot PATH.ppm; stats; spi-cut; scale K; window N");
    } else if ((!strcmp(argv[0], "scale") || !strcmp(argv[0], "window")) && argc >= 2) {
        Error *err = NULL;
        const bool ok = !strcmp(argv[0], "scale") ? set_scale(g_ascii_strtod(argv[1], NULL), &err)
                                                  : set_window_points(v[0], &err);
        if (ok) {
            ctl_reply("ok window=%u", board.window);
        } else {
            ctl_reply("err %s", error_get_pretty(err));
            error_free(err);
        }
    } else if (!strcmp(argv[0], "touch") && argc >= 2) {
        if (board.gesture_active) {
            ctl_reply("err gesture running");
        } else if (!strcmp(argv[1], "up")) {
            touch(false, board.ptr_x, board.ptr_y);
            ctl_reply("ok");
        } else if ((!strcmp(argv[1], "down") || !strcmp(argv[1], "move")) && argc >= 4) {
            board.ptr_x = atoi(argv[2]);
            board.ptr_y = atoi(argv[3]);
            touch(true, board.ptr_x, board.ptr_y);
            ctl_reply("ok");
        } else {
            ctl_reply("err usage: touch down|move X Y | touch up");
        }
    } else if (!strcmp(argv[0], "tap") && argc >= 3) {
        if (board.gesture_active) {
            ctl_reply("err gesture running");
        } else {
            gesture_begin(v[0], v[1], v[0], v[1], argc >= 4 ? v[2] : 80);
            ctl_reply("ok");
        }
    } else if (!strcmp(argv[0], "swipe") && argc >= 6) {
        if (board.gesture_active) {
            ctl_reply("err gesture running");
        } else {
            gesture_begin(v[0], v[1], v[2], v[3], v[4]);
            ctl_reply("ok");
        }
    } else if (!strcmp(argv[0], "key") && argc >= 2) {
        if (!strcmp(argv[1], "pwr")) {
            axp2101_press_pwr(board.pmu, false);
        } else if (!strcmp(argv[1], "pwr-long")) {
            axp2101_press_pwr(board.pmu, true);
        } else if (!strcmp(argv[1], "boot-down")) {
            qemu_set_irq(board.boot_pin, 0);
        } else if (!strcmp(argv[1], "boot-up")) {
            qemu_set_irq(board.boot_pin, 1);
        } else {
            ctl_reply("err unknown key");
            return;
        }
        ctl_reply("ok");
    } else if (!strcmp(argv[0], "shot") && argc >= 2) {
        Error *err = NULL;
        if (co5300_save_ppm(board.panel, argv[1], &err)) {
            ctl_reply("ok %s", argv[1]);
        } else {
            ctl_reply("err %s", error_get_pretty(err));
            error_free(err);
        }
    } else if (!strcmp(argv[0], "spi-cut")) {
        /* The next display band is cut short as when the GDMA falls behind on the chip */
        esp32s3_gpspi_cut_next(board.spi2);
        ctl_reply("ok");
    } else if (!strcmp(argv[0], "stats")) {
        Co5300Stats st;
        co5300_get_stats(board.panel, &st);
        ctl_reply("ok frames=%" PRIu64 " pixels=%" PRIu64 " tx=%" PRIu64 " rejected=%" PRIu64
                  " scanline=%u sleep=%d on=%d brightness=%u pixel_clk_hz=%u ui_updates=%" PRIu64
                  " torn=%" PRIu64
                  " vtime_ms=%" PRId64,
                  st.frames, st.pixels_written, st.transactions, st.rejected, st.scanline, st.sleeping,
                  st.display_on, st.brightness, st.pixel_clk_hz, st.ui_updates, st.torn,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
    } else {
        ctl_reply("err unknown command (try help)");
    }
}

static int ctl_can_read(void *opaque)
{
    return CTL_LINE_MAX;
}

static void ctl_read(void *opaque, const uint8_t *buf, int size)
{
    for (int i = 0; i < size; i++) {
        if (buf[i] == '\n' || buf[i] == '\r') {
            board.line[board.line_len] = 0;
            if (board.line_len) {
                ctl_command(board.line);
            }
            board.line_len = 0;
        } else if (board.line_len < CTL_LINE_MAX - 1) {
            board.line[board.line_len++] = buf[i];
        }
    }
}

/* ---------- wiring ---------- */

void amoled216_board_init(MachineState *machine, const Amoled216SocLinks *soc)
{
    DeviceState *gpio = soc->gpio;

    /* Display: CO5300 on GPSPI2, CS and RESET driven as GPIOs */
    board.panel = qdev_new(TYPE_CO5300);
    qdev_prop_set_uint32(board.panel, "size", board.window * board.hidpi);
    qdev_prop_set_uint32(board.panel, "refresh-mhz", board.refresh_mhz);
    qdev_realize_and_unref(board.panel, NULL, &error_fatal);
    qemu_register_resettable(OBJECT(board.panel));
    esp32s3_gpspi_attach(soc->spi2, ESP_QSPI_DEVICE(board.panel));
    board.spi2 = soc->spi2;
    qdev_connect_gpio_out_named(gpio, ESP32S3_GPIO_PIN_OUT, PIN_LCD_CS,
                                qdev_get_gpio_in_named(board.panel, CO5300_GPIO_CS, 0));
    qdev_connect_gpio_out_named(gpio, ESP32S3_GPIO_PIN_OUT, PIN_LCD_RESET,
                                qdev_get_gpio_in_named(board.panel, CO5300_GPIO_RESET, 0));
    qdev_connect_gpio_out_named(soc->spi2, ESP32S3_GPSPI_CS0, 0,
                                qdev_get_gpio_in_named(gpio, ESP32S3_GPIO_SIG_IN, FSPICS0_OUT_IDX));
    if (board.te_gpio >= 0) {
        qdev_connect_gpio_out_named(board.panel, CO5300_GPIO_TE, 0,
                                    qdev_get_gpio_in_named(gpio, ESP32S3_GPIO_PIN_IN, board.te_gpio));
    }

    /* I2C0 (SDA 15, SCL 14) */
    I2CBus *bus = I2C_BUS(qdev_get_child_bus(soc->i2c0, "i2c"));
    board.touch = DEVICE(i2c_slave_create_simple(bus, TYPE_CST9220, CST9220_ADDR));
    board.pmu = DEVICE(i2c_slave_create_simple(bus, TYPE_AXP2101, AXP2101_ADDR));
    i2c_slave_create_simple(bus, TYPE_PCF85063, PCF85063_ADDR);
    i2c_slave_create_simple(bus, TYPE_QMI8658, QMI8658_ADDR);
    i2c_slave_create_simple(bus, TYPE_ES8311, ES8311_ADDR);
    i2c_slave_create_simple(bus, TYPE_ES7210, ES7210_ADDR);
    qdev_connect_gpio_out_named(board.touch, CST9220_GPIO_INT, 0,
                                qdev_get_gpio_in_named(gpio, ESP32S3_GPIO_PIN_IN, PIN_TP_INT));
    qdev_connect_gpio_out_named(gpio, ESP32S3_GPIO_PIN_OUT, PIN_TP_RESET,
                                qdev_get_gpio_in_named(board.touch, CST9220_GPIO_RESET, 0));

    /* BOOT button: external pull-up, low while pressed */
    board.boot_pin = qdev_get_gpio_in_named(gpio, ESP32S3_GPIO_PIN_IN, PIN_BOOT);
    qemu_set_irq(board.boot_pin, 1);

    QemuInputHandlerState *ih = qemu_input_handler_register(board.panel, &input_handler);
    qemu_input_handler_activate(ih);

    board.gesture_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, gesture_step, NULL);
    if (board.control_id) {
        Chardev *chr = qemu_chr_find(board.control_id);
        if (!chr) {
            error_report("esp32s3-amoled216: no chardev '%s' for control", board.control_id);
            exit(1);
        }
        qemu_chr_fe_init(&board.ctl, chr, &error_fatal);
        qemu_chr_fe_set_handlers(&board.ctl, ctl_can_read, ctl_read, NULL, NULL, NULL, NULL, true);
    }
}

/* ---------- machine type ---------- */

static char *get_control(Object *obj, Error **errp)
{
    return g_strdup(board.control_id ? board.control_id : "");
}

static void set_control(Object *obj, const char *value, Error **errp)
{
    g_free(board.control_id);
    board.control_id = *value ? g_strdup(value) : NULL;
}

static char *get_te_gpio(Object *obj, Error **errp)
{
    return board.te_gpio < 0 ? g_strdup("none") : g_strdup_printf("%d", board.te_gpio);
}

static void set_te_gpio(Object *obj, const char *value, Error **errp)
{
    uint64_t n;

    if (!strcmp(value, "none")) {
        board.te_gpio = -1;
    } else if (!qemu_strtou64(value, NULL, 10, &n) && n < ESP32S3_GPIO_NUM) {
        board.te_gpio = n;
    } else {
        error_setg(errp, "te-gpio must be 'none' or 0..%d", ESP32S3_GPIO_NUM - 1);
    }
}

static char *get_window(Object *obj, Error **errp)
{
    return g_strdup_printf("%u", board.window);
}

static void set_window(Object *obj, const char *value, Error **errp)
{
    uint64_t n;

    if (qemu_strtou64(value, NULL, 10, &n) || n < 64 || n > 4 * CO5300_WIDTH) {
        error_setg(errp, "window must be 64..%d", 4 * CO5300_WIDTH);
        return;
    }
    board.window = n;
}

static char *get_hidpi(Object *obj, Error **errp)
{
    return g_strdup_printf("%u", board.hidpi);
}

static void set_hidpi(Object *obj, const char *value, Error **errp)
{
    uint64_t n;

    if (qemu_strtou64(value, NULL, 10, &n) || n < 1 || n > 4) {
        error_setg(errp, "hidpi must be 1..4");
        return;
    }
    board.hidpi = n;
}

static char *get_unit(Object *obj, Error **errp)
{
    return g_strdup_printf("%u", board.unit);
}

static void set_unit(Object *obj, const char *value, Error **errp)
{
    uint64_t n;

    if (qemu_strtou64(value, NULL, 10, &n) || n < 64 || n > 4 * CO5300_WIDTH) {
        error_setg(errp, "unit must be 64..%d", 4 * CO5300_WIDTH);
        return;
    }
    board.unit = n;
}

static char *get_refresh(Object *obj, Error **errp)
{
    return g_strdup_printf("%u", board.refresh_mhz);
}

static void set_refresh(Object *obj, const char *value, Error **errp)
{
    uint64_t n;

    if (qemu_strtou64(value, NULL, 10, &n) || n < 1000 || n > 240000) {
        error_setg(errp, "refresh-mhz must be 1000..240000");
        return;
    }
    board.refresh_mhz = n;
}

static GlobalProperty amoled216_compat[] = {
    { "ssi_psram", "is_octal", "true" },
};

static void amoled216_machine_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Waveshare ESP32-S3-Touch-AMOLED-2.16 (ESP32-S3R8, CO5300 480x480, CST9220)";
    /* ESP32-S3R8: 8 MB octal PSRAM in the package */
    mc->default_ram_size = 8 * MiB;
    mc->compat_props = g_ptr_array_new();    /* own array: the parent class pointer is shared */
    compat_props_add(mc->compat_props, amoled216_compat, G_N_ELEMENTS(amoled216_compat));
    object_class_property_add_str(oc, "control", get_control, set_control);
    object_class_property_set_description(oc, "control", "chardev id of the control channel");
    object_class_property_add_str(oc, "te-gpio", get_te_gpio, set_te_gpio);
    object_class_property_set_description(oc, "te-gpio", "GPIO receiving the panel TE output, or none");
    object_class_property_add_str(oc, "window", get_window, set_window);
    object_class_property_set_description(oc, "window", "window side in host pixels, 64..1920");
    object_class_property_add_str(oc, "unit", get_unit, set_unit);
    object_class_property_set_description(oc, "unit", "window side at scale 1 (true size), 64..1920");
    object_class_property_add_str(oc, "hidpi", get_hidpi, set_hidpi);
    object_class_property_set_description(oc, "hidpi", "physical pixels per window point (Retina: 2)");
    object_class_property_add_str(oc, "refresh-mhz", get_refresh, set_refresh);
    object_class_property_set_description(oc, "refresh-mhz", "panel refresh rate in milli-Hz");
}

static const TypeInfo amoled216_machine_info = {
    .name = TYPE_ESP32S3_AMOLED216_MACHINE,
    .parent = MACHINE_TYPE_NAME("esp32s3"),
    .class_init = amoled216_machine_class_init,
};

static void amoled216_register_types(void)
{
    type_register_static(&amoled216_machine_info);
}

type_init(amoled216_register_types)
