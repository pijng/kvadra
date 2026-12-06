/*
 * X-Powers AXP2101 PMU: 256-byte register file with an auto-incrementing
 * 8-bit register pointer. Reports a battery-powered board with VBUS present
 * and the battery at 80 %. IRQ status registers 0x48..0x4A are
 * write-1-to-clear; the PMU IRQ line is not wired on this board. Setting bit 0 of
 * COMMON_CFG (0x10) powers the board off: the emulator shuts down.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "sysemu/runstate.h"
#include "hw/amoled216/i2c_devices.h"

OBJECT_DECLARE_SIMPLE_TYPE(Axp2101State, AXP2101)

#define AXP2101_STATUS1         0x00
#define AXP2101_STATUS2         0x01
#define AXP2101_CHIP_ID         0x03
#define AXP2101_COMMON_CFG      0x10
#define AXP2101_COMMON_PWROFF   BIT(0)
#define AXP2101_ADC_VBAT_H      0x34
#define AXP2101_ADC_TS_H        0x36
#define AXP2101_ADC_VBUS_H      0x38
#define AXP2101_ADC_VSYS_H      0x3A
#define AXP2101_ADC_TDIE_H      0x3C
#define AXP2101_ADC_LAST        0x3D
#define AXP2101_INTSTS1         0x48
#define AXP2101_INTSTS2         0x49
#define AXP2101_INTSTS3         0x4A
#define AXP2101_BAT_PERCENT     0xA4

#define AXP2101_CHIP_ID_VALUE   0x4A
/* STATUS1: VBUS good (5), BATFET on (4), battery present (3) */
#define AXP2101_STATUS1_VALUE   0x38
/* STATUS2: charging (direction 01 in [6:5]), constant-voltage phase (3) */
#define AXP2101_STATUS2_VALUE   0x23
#define AXP2101_INTSTS2_PKEY_LONG   BIT(2)
#define AXP2101_INTSTS2_PKEY_SHORT  BIT(3)

struct Axp2101State {
    I2CSlave parent_obj;

    uint8_t regs[256];
    uint8_t ptr;
    bool addr_byte;
    bool charger;       /* VBUS present and charging; false = running on the battery */
};

static void axp2101_set16(Axp2101State *s, uint8_t reg, uint16_t v)
{
    s->regs[reg] = v >> 8;
    s->regs[reg + 1] = v & 0xff;
}

void axp2101_press_pwr(DeviceState *dev, bool long_press)
{
    Axp2101State *s = AXP2101(dev);

    s->regs[AXP2101_INTSTS2] |= long_press ? AXP2101_INTSTS2_PKEY_LONG :
                                             AXP2101_INTSTS2_PKEY_SHORT;
}

static bool axp2101_reg_read_only(uint8_t reg)
{
    switch (reg) {
    case AXP2101_STATUS1:
    case AXP2101_STATUS2:
    case AXP2101_CHIP_ID:
    case AXP2101_ADC_VBAT_H ... AXP2101_ADC_LAST:
    case AXP2101_BAT_PERCENT:
        return true;
    default:
        return false;
    }
}

static int axp2101_event(I2CSlave *i2c, enum i2c_event event)
{
    Axp2101State *s = AXP2101(i2c);

    if (event == I2C_START_SEND) {
        s->addr_byte = true;
    }
    return 0;
}

static int axp2101_send(I2CSlave *i2c, uint8_t data)
{
    Axp2101State *s = AXP2101(i2c);

    if (s->addr_byte) {
        s->ptr = data;
        s->addr_byte = false;
        return 0;
    }
    switch (s->ptr) {
    case AXP2101_INTSTS1 ... AXP2101_INTSTS3:
        s->regs[s->ptr] &= ~data;
        break;
    case AXP2101_COMMON_CFG:
        s->regs[s->ptr] = data & ~AXP2101_COMMON_PWROFF;
        if (data & AXP2101_COMMON_PWROFF) {
            qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        }
        break;
    default:
        if (!axp2101_reg_read_only(s->ptr)) {
            s->regs[s->ptr] = data;
        }
        break;
    }
    s->ptr++;
    return 0;
}

/* The gauge falls while the board runs on the battery: 1 % a minute, so a test can watch the
 * drain over a few minutes of guest time instead of an hour of the real thing. */
#define AXP2101_BAT_DROP_NS (60LL * NANOSECONDS_PER_SECOND)

static uint8_t axp2101_recv(I2CSlave *i2c)
{
    Axp2101State *s = AXP2101(i2c);
    const uint8_t reg = s->ptr++;

    if (!s->charger && reg == AXP2101_BAT_PERCENT) {
        const int64_t elapsed = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        const int drop = (int)(elapsed / AXP2101_BAT_DROP_NS);
        const int v = s->regs[AXP2101_BAT_PERCENT] - drop;
        return v > 0 ? v : 0;
    }
    return s->regs[reg];
}

static void axp2101_reset(DeviceState *dev)
{
    Axp2101State *s = AXP2101(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[AXP2101_STATUS1] = AXP2101_STATUS1_VALUE;
    s->regs[AXP2101_STATUS2] = AXP2101_STATUS2_VALUE;
    s->regs[AXP2101_CHIP_ID] = AXP2101_CHIP_ID_VALUE;
    /* ADC results: 14-bit, high byte first; voltages in mV */
    axp2101_set16(s, AXP2101_ADC_VBAT_H, 4050);
    axp2101_set16(s, AXP2101_ADC_TS_H, 0x0800);
    axp2101_set16(s, AXP2101_ADC_VBUS_H, 5000);
    axp2101_set16(s, AXP2101_ADC_VSYS_H, 4950);
    /* Die temperature: T = 22 + (7274 - raw) / 20 -> 30 C */
    axp2101_set16(s, AXP2101_ADC_TDIE_H, 7274 - 8 * 20);
    s->regs[AXP2101_BAT_PERCENT] = 80;
    if (!s->charger) {
        /* On the battery: no VBUS, no charging direction (the cold-boot case) */
        s->regs[AXP2101_STATUS1] = AXP2101_STATUS1_VALUE & ~BIT(5);
        s->regs[AXP2101_STATUS2] = 0;
        axp2101_set16(s, AXP2101_ADC_VBUS_H, 0);
    }
    s->ptr = 0;
    s->addr_byte = false;
}

static const VMStateDescription vmstate_axp2101 = {
    .name = TYPE_AXP2101,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Axp2101State),
        VMSTATE_UINT8_ARRAY(regs, Axp2101State, 256),
        VMSTATE_UINT8(ptr, Axp2101State),
        VMSTATE_BOOL(addr_byte, Axp2101State),
        VMSTATE_END_OF_LIST()
    }
};

static Property axp2101_properties[] = {
    DEFINE_PROP_BOOL("charger", Axp2101State, charger, true),
    DEFINE_PROP_END_OF_LIST(),
};

static void axp2101_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = axp2101_event;
    k->send = axp2101_send;
    k->recv = axp2101_recv;
    device_class_set_legacy_reset(dc, axp2101_reset);
    device_class_set_props(dc, axp2101_properties);
    dc->vmsd = &vmstate_axp2101;
    dc->desc = "X-Powers AXP2101 PMU";
}

static const TypeInfo axp2101_info = {
    .name = TYPE_AXP2101,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Axp2101State),
    .class_init = axp2101_class_init,
};

static void axp2101_register_types(void)
{
    type_register_static(&axp2101_info);
}

type_init(axp2101_register_types)
