/*
 * Hynitron CST9220 capacitive touch controller (I2C, 16-bit register addresses).
 *
 * Registers (big-endian 16-bit address written first, then data):
 *   0xD000  touch report (status, x/y, points, 0xAB marker); writing 0xAB acks it
 *   0xD101  command mode (address-only write), 0xD109 normal mode
 *   0xD1F8  resolution, 4 bytes LE (x, y)
 *   0xD1FC  checkcode, 4 bytes LE (0xCACAxxxx)
 *   0xD204  project id [1:0] LE, chip type [3:2] LE
 *
 * While a finger is down a report is produced every 1/report-hz seconds, each
 * announced by a ~100 us low pulse on the INT output; lifting the finger
 * produces one report with zero points.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/i2c/i2c.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "hw/amoled216/i2c_devices.h"

OBJECT_DECLARE_SIMPLE_TYPE(Cst9220State, CST9220)

#define CST9220_RES             480
#define CST9220_CHIP_TYPE       0x9220
#define CST9220_PROJECT_ID      0x0000
#define CST9220_CHECKCODE       0xCACA0000u

#define CST9220_REG_REPORT      0xD000
#define CST9220_REG_CMD_MODE    0xD101
#define CST9220_REG_NORMAL_MODE 0xD109
#define CST9220_REG_RESOLUTION  0xD1F8
#define CST9220_REG_CHECKCODE   0xD1FC
#define CST9220_REG_CHIP_ID     0xD204

#define CST9220_REPORT_LEN      32
#define CST9220_REPORT_ACK      0xAB
#define CST9220_STATUS_PRESSED  0x06
#define CST9220_PRESSURE        0x30

#define CST9220_INT_PULSE_NS    (100 * SCALE_US)
#define CST9220_BOOT_NS         (10 * SCALE_MS)

struct Cst9220State {
    I2CSlave parent_obj;

    qemu_irq int_out;
    QEMUTimer *report_timer;
    QEMUTimer *pulse_timer;
    QEMUTimer *boot_timer;
    uint32_t report_hz;

    bool reset_low;      /* TP_RESET held low */
    bool booted;         /* responding on the bus */
    bool cmd_mode;

    bool finger_down;    /* host-side finger state */
    uint16_t x_raw;
    uint16_t y_raw;
    bool reporting;      /* periodic reports running */
    int64_t last_report_ns;
    uint8_t report[CST9220_REPORT_LEN];

    uint16_t reg;        /* register pointer */
    uint8_t wr_count;    /* bytes received in the current write transfer */
};

static void cst9220_set_int(Cst9220State *s, bool level)
{
    qemu_set_irq(s->int_out, level);
}

static int64_t cst9220_period_ns(Cst9220State *s)
{
    return NANOSECONDS_PER_SECOND / MAX(s->report_hz, 1);
}

static void cst9220_emit_report(Cst9220State *s, bool down)
{
    memset(s->report, 0, sizeof(s->report));
    s->report[0] = down ? CST9220_STATUS_PRESSED : 0x00; /* finger id 0 in [7:4] */
    s->report[1] = s->x_raw >> 4;
    s->report[2] = s->y_raw >> 4;
    s->report[3] = ((s->x_raw & 0xf) << 4) | (s->y_raw & 0xf);
    s->report[4] = down ? CST9220_PRESSURE : 0;
    s->report[5] = down ? 1 : 0;
    s->report[6] = CST9220_REPORT_ACK;

    s->last_report_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    cst9220_set_int(s, false);
    timer_mod(s->pulse_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CST9220_INT_PULSE_NS);
}

/*
 * Reports come at the chip's scan rate: a touch starts one at the earliest one scan period
 * after the previous report, and a lift is reported at the next scan. Two reports never come
 * closer than one period, so the host always has time to read each of them, as on hardware.
 */
static void cst9220_start_reporting(Cst9220State *s)
{
    const int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    const int64_t earliest = s->last_report_ns + cst9220_period_ns(s);

    s->reporting = true;
    if (s->last_report_ns && now < earliest) {
        timer_mod(s->report_timer, earliest);
        return;
    }
    cst9220_emit_report(s, true);
    timer_mod(s->report_timer, now + cst9220_period_ns(s));
}

static void cst9220_report_tick(void *opaque)
{
    Cst9220State *s = opaque;

    if (!s->reporting) {
        return;
    }
    if (s->finger_down) {
        cst9220_emit_report(s, true);
    } else {
        /* The lift: one report with no points, then the chip goes quiet */
        s->reporting = false;
        cst9220_emit_report(s, false);
        return;
    }
    timer_mod(s->report_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + cst9220_period_ns(s));
}

static void cst9220_pulse_end(void *opaque)
{
    cst9220_set_int(opaque, true);
}

static void cst9220_boot_done(void *opaque)
{
    Cst9220State *s = opaque;

    s->booted = true;
    if (s->finger_down) {
        cst9220_start_reporting(s);
    }
}

void cst9220_set_touch(DeviceState *dev, bool down, int x, int y)
{
    Cst9220State *s = CST9220(dev);

    if (down) {
        x = MIN(MAX(x, 0), CST9220_RES - 1);
        y = MIN(MAX(y, 0), CST9220_RES - 1);
        /* Inverse of the firmware mapping (cst9220.c): with the picture turned a quarter turn
         * (MADCTL 0x00) the display coordinates are the raw ones */
        s->x_raw = x;
        s->y_raw = y;
    }
    s->finger_down = down;
    if (!s->booted) {
        return;
    }
    /* While reporting, the next scan picks the change up (a lift ends the reports) */
    if (down && !s->reporting) {
        cst9220_start_reporting(s);
    }
}

static void cst9220_reset_in(void *opaque, int n, int level)
{
    Cst9220State *s = opaque;
    bool low = !level;

    if (low == s->reset_low) {
        return;
    }
    s->reset_low = low;
    if (low) {
        s->booted = false;
        s->reporting = false;
        s->cmd_mode = false;
        timer_del(s->report_timer);
        timer_del(s->pulse_timer);
        timer_del(s->boot_timer);
        memset(s->report, 0, sizeof(s->report));
        cst9220_set_int(s, true);
    } else {
        timer_mod(s->boot_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CST9220_BOOT_NS);
    }
}

static uint8_t cst9220_reg_byte(Cst9220State *s, uint16_t reg)
{
    if (reg >= CST9220_REG_REPORT && reg < CST9220_REG_REPORT + CST9220_REPORT_LEN) {
        return s->report[reg - CST9220_REG_REPORT];
    }
    switch (reg) {
    case CST9220_REG_RESOLUTION ... CST9220_REG_RESOLUTION + 3:
        return extract32(CST9220_RES, ((reg - CST9220_REG_RESOLUTION) & 1) * 8, 8);
    case CST9220_REG_CHECKCODE ... CST9220_REG_CHECKCODE + 3:
        return extract32(CST9220_CHECKCODE, (reg - CST9220_REG_CHECKCODE) * 8, 8);
    case CST9220_REG_CHIP_ID ... CST9220_REG_CHIP_ID + 1:
        return extract32(CST9220_PROJECT_ID, (reg - CST9220_REG_CHIP_ID) * 8, 8);
    case CST9220_REG_CHIP_ID + 2 ... CST9220_REG_CHIP_ID + 3:
        return extract32(CST9220_CHIP_TYPE, (reg - CST9220_REG_CHIP_ID - 2) * 8, 8);
    default:
        qemu_log_mask(LOG_UNIMP, "cst9220: read of unmodelled register 0x%04x\n", reg);
        return 0;
    }
}

static int cst9220_event(I2CSlave *i2c, enum i2c_event event)
{
    Cst9220State *s = CST9220(i2c);

    switch (event) {
    case I2C_START_SEND:
    case I2C_START_SEND_ASYNC:
        if (!s->booted) {
            return -1;
        }
        s->wr_count = 0;
        break;
    case I2C_START_RECV:
        if (!s->booted) {
            return -1;
        }
        break;
    default:
        break;
    }
    return 0;
}

static int cst9220_send(I2CSlave *i2c, uint8_t data)
{
    Cst9220State *s = CST9220(i2c);
    uint16_t reg;

    if (s->wr_count < 2) {
        s->reg = s->wr_count == 0 ? data << 8 : (s->reg & 0xff00) | data;
        s->wr_count++;
        if (s->wr_count == 2) {
            if (s->reg == CST9220_REG_CMD_MODE) {
                s->cmd_mode = true;
            } else if (s->reg == CST9220_REG_NORMAL_MODE) {
                s->cmd_mode = false;
            }
        }
        return 0;
    }

    reg = s->reg + (s->wr_count - 2);
    s->wr_count = MIN(s->wr_count + 1, 0xff);
    if (reg == CST9220_REG_REPORT && data == CST9220_REPORT_ACK) {
        /* Host consumed the report: the ready marker goes away until the next one */
        s->report[6] = 0;
    } else {
        qemu_log_mask(LOG_UNIMP, "cst9220: write 0x%02x to register 0x%04x ignored\n",
                      data, reg);
    }
    return 0;
}

static uint8_t cst9220_recv(I2CSlave *i2c)
{
    Cst9220State *s = CST9220(i2c);

    return cst9220_reg_byte(s, s->reg++);
}

static void cst9220_reset_hold(Object *obj, ResetType type)
{
    Cst9220State *s = CST9220(obj);

    timer_del(s->report_timer);
    timer_del(s->pulse_timer);
    timer_del(s->boot_timer);
    s->reset_low = false;
    s->booted = true;
    s->cmd_mode = false;
    s->reporting = false;
    memset(s->report, 0, sizeof(s->report));
    s->reg = 0;
    s->wr_count = 0;
}

static void cst9220_reset_exit(Object *obj, ResetType type)
{
    Cst9220State *s = CST9220(obj);

    cst9220_set_int(s, true);
    if (s->finger_down) {
        cst9220_start_reporting(s);
    }
}

static void cst9220_init(Object *obj)
{
    Cst9220State *s = CST9220(obj);
    DeviceState *dev = DEVICE(obj);

    qdev_init_gpio_out_named(dev, &s->int_out, CST9220_GPIO_INT, 1);
    qdev_init_gpio_in_named(dev, cst9220_reset_in, CST9220_GPIO_RESET, 1);
    s->report_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cst9220_report_tick, s);
    s->pulse_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cst9220_pulse_end, s);
    s->boot_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cst9220_boot_done, s);
}

static void cst9220_finalize(Object *obj)
{
    Cst9220State *s = CST9220(obj);

    timer_free(s->report_timer);
    timer_free(s->pulse_timer);
    timer_free(s->boot_timer);
}

static const VMStateDescription vmstate_cst9220 = {
    .name = TYPE_CST9220,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Cst9220State),
        VMSTATE_TIMER_PTR(report_timer, Cst9220State),
        VMSTATE_TIMER_PTR(pulse_timer, Cst9220State),
        VMSTATE_TIMER_PTR(boot_timer, Cst9220State),
        VMSTATE_BOOL(reset_low, Cst9220State),
        VMSTATE_BOOL(booted, Cst9220State),
        VMSTATE_BOOL(cmd_mode, Cst9220State),
        VMSTATE_BOOL(finger_down, Cst9220State),
        VMSTATE_UINT16(x_raw, Cst9220State),
        VMSTATE_UINT16(y_raw, Cst9220State),
        VMSTATE_BOOL(reporting, Cst9220State),
        VMSTATE_UINT8_ARRAY(report, Cst9220State, CST9220_REPORT_LEN),
        VMSTATE_UINT16(reg, Cst9220State),
        VMSTATE_UINT8(wr_count, Cst9220State),
        VMSTATE_END_OF_LIST()
    }
};

static Property cst9220_properties[] = {
    DEFINE_PROP_UINT32("report-hz", Cst9220State, report_hz, 100),
    DEFINE_PROP_END_OF_LIST(),
};

static void cst9220_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = cst9220_event;
    k->send = cst9220_send;
    k->recv = cst9220_recv;
    rc->phases.hold = cst9220_reset_hold;
    rc->phases.exit = cst9220_reset_exit;
    dc->vmsd = &vmstate_cst9220;
    dc->desc = "Hynitron CST9220 touch controller";
    device_class_set_props(dc, cst9220_properties);
}

static const TypeInfo cst9220_info = {
    .name = TYPE_CST9220,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Cst9220State),
    .instance_init = cst9220_init,
    .instance_finalize = cst9220_finalize,
    .class_init = cst9220_class_init,
};

static void cst9220_register_types(void)
{
    type_register_static(&cst9220_info);
}

type_init(cst9220_register_types)
