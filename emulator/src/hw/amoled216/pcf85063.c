/*
 * NXP PCF85063A real-time clock. Time registers 0x04..0x0A (BCD) follow the
 * QEMU RTC (host wall clock by default) plus an offset set by guest writes.
 * The time is latched at the start of each transfer, as the chip freezes its
 * time counters during an access; a burst write of the time registers is
 * applied at the STOP. Control, offset, RAM, alarm and timer registers are
 * stored only (no alarm/timer interrupts, INT pin not driven).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/bcd.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "sysemu/rtc.h"
#include "hw/amoled216/i2c_devices.h"

OBJECT_DECLARE_SIMPLE_TYPE(Pcf85063State, PCF85063)

#define PCF85063_CTRL1          0x00
#define PCF85063_CTRL2          0x01
#define PCF85063_SECONDS        0x04
#define PCF85063_MINUTES        0x05
#define PCF85063_HOURS          0x06
#define PCF85063_DAYS           0x07
#define PCF85063_WEEKDAYS       0x08
#define PCF85063_MONTHS         0x09
#define PCF85063_YEARS          0x0A
#define PCF85063_SECOND_ALARM   0x0B
#define PCF85063_WEEKDAY_ALARM  0x0F
#define PCF85063_TIMER_MODE     0x11
#define PCF85063_NREGS          0x12

#define PCF85063_CTRL1_STOP     BIT(5)
#define PCF85063_CTRL1_12_24    BIT(1)
#define PCF85063_CTRL1_SR_CMD   0x58
#define PCF85063_SECONDS_OS     BIT(7)
#define PCF85063_HOURS_PM       BIT(5)
#define PCF85063_ALARM_DISABLE  BIT(7)

struct Pcf85063State {
    I2CSlave parent_obj;

    int64_t offset;         /* seconds relative to the QEMU RTC */
    uint8_t wday_offset;    /* guest weekday minus computed weekday, mod 7 */
    uint8_t regs[PCF85063_NREGS];   /* non-time registers; seconds keeps OS only */
    uint8_t time[7];        /* latched time registers 0x04..0x0A */
    bool time_dirty;
    uint8_t ptr;
    bool addr_byte;
};

static void pcf85063_latch_time(Pcf85063State *s)
{
    struct tm now;
    int hour;

    qemu_get_timedate(&now, s->offset);
    s->time[0] = to_bcd(now.tm_sec) | (s->regs[PCF85063_SECONDS] & PCF85063_SECONDS_OS);
    s->time[1] = to_bcd(now.tm_min);
    if (s->regs[PCF85063_CTRL1] & PCF85063_CTRL1_12_24) {
        hour = now.tm_hour % 12;
        s->time[2] = to_bcd(hour ? hour : 12) |
                     (now.tm_hour >= 12 ? PCF85063_HOURS_PM : 0);
    } else {
        s->time[2] = to_bcd(now.tm_hour);
    }
    s->time[3] = to_bcd(now.tm_mday);
    s->time[4] = (now.tm_wday + s->wday_offset) % 7;
    s->time[5] = to_bcd(now.tm_mon + 1);
    s->time[6] = to_bcd(now.tm_year % 100);
    s->time_dirty = false;
}

/* Apply the latched (guest-written) time registers as the new RTC offset */
static void pcf85063_commit_time(Pcf85063State *s)
{
    struct tm tm = {};
    struct tm now;
    int hour;

    tm.tm_sec = from_bcd(s->time[0] & 0x7f);
    tm.tm_min = from_bcd(s->time[1] & 0x7f);
    if (s->regs[PCF85063_CTRL1] & PCF85063_CTRL1_12_24) {
        hour = from_bcd(s->time[2] & 0x1f) % 12;
        tm.tm_hour = hour + ((s->time[2] & PCF85063_HOURS_PM) ? 12 : 0);
    } else {
        tm.tm_hour = from_bcd(s->time[2] & 0x3f);
    }
    tm.tm_mday = from_bcd(s->time[3] & 0x3f);
    tm.tm_mon = from_bcd(s->time[5] & 0x1f) - 1;
    tm.tm_year = from_bcd(s->time[6]) + 100;
    s->offset = qemu_timedate_diff(&tm);

    /* The weekday register is an independent counter on the chip */
    qemu_get_timedate(&now, s->offset);
    s->wday_offset = ((s->time[4] & 7) - now.tm_wday + 7) % 7;
    s->time_dirty = false;
}

static int pcf85063_event(I2CSlave *i2c, enum i2c_event event)
{
    Pcf85063State *s = PCF85063(i2c);

    switch (event) {
    case I2C_START_SEND:
        s->addr_byte = true;
        pcf85063_latch_time(s);
        break;
    case I2C_START_RECV:
        pcf85063_latch_time(s);
        break;
    case I2C_FINISH:
        if (s->time_dirty) {
            pcf85063_commit_time(s);
        }
        break;
    default:
        break;
    }
    return 0;
}

static void pcf85063_reset_regs(Pcf85063State *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    memset(&s->regs[PCF85063_SECOND_ALARM], PCF85063_ALARM_DISABLE,
           PCF85063_WEEKDAY_ALARM - PCF85063_SECOND_ALARM + 1);
    s->regs[PCF85063_TIMER_MODE] = 0x18;
}

static int pcf85063_send(I2CSlave *i2c, uint8_t data)
{
    Pcf85063State *s = PCF85063(i2c);
    uint8_t reg;

    if (s->addr_byte) {
        s->ptr = data % PCF85063_NREGS;
        s->addr_byte = false;
        return 0;
    }
    reg = s->ptr;
    s->ptr = (s->ptr + 1) % PCF85063_NREGS;

    switch (reg) {
    case PCF85063_CTRL1:
        if (data == PCF85063_CTRL1_SR_CMD) {
            pcf85063_reset_regs(s);
            return 0;
        }
        if (data & PCF85063_CTRL1_STOP) {
            qemu_log_mask(LOG_UNIMP, "pcf85063: STOP bit not modelled\n");
        }
        s->regs[reg] = data;
        break;
    case PCF85063_SECONDS ... PCF85063_YEARS:
        if (reg == PCF85063_SECONDS) {
            s->regs[PCF85063_SECONDS] = data & PCF85063_SECONDS_OS;
        }
        s->time[reg - PCF85063_SECONDS] = data;
        s->time_dirty = true;
        break;
    default:
        s->regs[reg] = data;
        break;
    }
    return 0;
}

static uint8_t pcf85063_recv(I2CSlave *i2c)
{
    Pcf85063State *s = PCF85063(i2c);
    uint8_t reg = s->ptr;

    s->ptr = (s->ptr + 1) % PCF85063_NREGS;
    if (reg >= PCF85063_SECONDS && reg <= PCF85063_YEARS) {
        return s->time[reg - PCF85063_SECONDS];
    }
    if (s->ptr == 0) {
        /* Wrapping the pointer re-latches the time on the chip */
        pcf85063_latch_time(s);
    }
    return s->regs[reg];
}

static void pcf85063_reset(DeviceState *dev)
{
    Pcf85063State *s = PCF85063(dev);

    s->offset = 0;
    s->wday_offset = 0;
    pcf85063_reset_regs(s);
    memset(s->time, 0, sizeof(s->time));
    s->time_dirty = false;
    s->ptr = 0;
    s->addr_byte = false;
}

static const VMStateDescription vmstate_pcf85063 = {
    .name = TYPE_PCF85063,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Pcf85063State),
        VMSTATE_INT64(offset, Pcf85063State),
        VMSTATE_UINT8(wday_offset, Pcf85063State),
        VMSTATE_UINT8_ARRAY(regs, Pcf85063State, PCF85063_NREGS),
        VMSTATE_UINT8_ARRAY(time, Pcf85063State, 7),
        VMSTATE_BOOL(time_dirty, Pcf85063State),
        VMSTATE_UINT8(ptr, Pcf85063State),
        VMSTATE_BOOL(addr_byte, Pcf85063State),
        VMSTATE_END_OF_LIST()
    }
};

static void pcf85063_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = pcf85063_event;
    k->send = pcf85063_send;
    k->recv = pcf85063_recv;
    device_class_set_legacy_reset(dc, pcf85063_reset);
    dc->vmsd = &vmstate_pcf85063;
    dc->desc = "NXP PCF85063A RTC";
}

static const TypeInfo pcf85063_info = {
    .name = TYPE_PCF85063,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Pcf85063State),
    .class_init = pcf85063_class_init,
};

static void pcf85063_register_types(void)
{
    type_register_static(&pcf85063_info);
}

type_init(pcf85063_register_types)
