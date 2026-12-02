/*
 * ESP32-S3 GPIO, GPIO matrix (output side) and IO_MUX emulation
 *
 * Pads 0..48. A pad is driven by the chip when its output is enabled: either the GPIO_OUT bit
 * (FUNCn_OUT_SEL = 256) or a peripheral output signal routed through the matrix. Otherwise it
 * reads the level driven from outside (board devices, "pin-in") or, if nothing drives it, the
 * IO_MUX pull. Edge and level interrupts are latched in GPIO_STATUS/STATUS1.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/registerfields.h"
#include "hw/amoled216/soc.h"

OBJECT_DECLARE_SIMPLE_TYPE(Esp32s3GpioFullState, ESP32S3_GPIO_FULL)

#define PIN_REGS        54      /* GPIO_PINn_REG and FUNCn_OUT_SEL_CFG exist for 54 pads */
#define SIG_GPIO_OUT    256
#define BANK1_MASK      0x1FFFFu  /* pads 32..48 */

REG32(GPIO_BT_SELECT,    0x000)
REG32(GPIO_OUT,          0x004)
REG32(GPIO_OUT_W1TS,     0x008)
REG32(GPIO_OUT_W1TC,     0x00C)
REG32(GPIO_OUT1,         0x010)
REG32(GPIO_OUT1_W1TS,    0x014)
REG32(GPIO_OUT1_W1TC,    0x018)
REG32(GPIO_SDIO_SELECT,  0x01C)
REG32(GPIO_ENABLE,       0x020)
REG32(GPIO_ENABLE_W1TS,  0x024)
REG32(GPIO_ENABLE_W1TC,  0x028)
REG32(GPIO_ENABLE1,      0x02C)
REG32(GPIO_ENABLE1_W1TS, 0x030)
REG32(GPIO_ENABLE1_W1TC, 0x034)
REG32(GPIO_STRAP,        0x038)
REG32(GPIO_IN,           0x03C)
REG32(GPIO_IN1,          0x040)
REG32(GPIO_STATUS,       0x044)
REG32(GPIO_STATUS_W1TS,  0x048)
REG32(GPIO_STATUS_W1TC,  0x04C)
REG32(GPIO_STATUS1,      0x050)
REG32(GPIO_STATUS1_W1TS, 0x054)
REG32(GPIO_STATUS1_W1TC, 0x058)
REG32(GPIO_PCPU_INT,     0x05C)
REG32(GPIO_PCPU_NMI_INT, 0x060)
REG32(GPIO_CPUSDIO_INT,  0x064)
REG32(GPIO_PCPU_INT1,    0x068)
REG32(GPIO_PCPU_NMI_INT1, 0x06C)
REG32(GPIO_CPUSDIO_INT1, 0x070)
REG32(GPIO_PIN0,         0x074)
    FIELD(GPIO_PIN0, INT_TYPE, 7, 3)
    FIELD(GPIO_PIN0, INT_ENA, 13, 5)
REG32(GPIO_STATUS_NEXT,  0x14C)
REG32(GPIO_STATUS_NEXT1, 0x150)
REG32(GPIO_FUNC0_IN_SEL, 0x154)
REG32(GPIO_FUNC0_OUT_SEL, 0x554)
    FIELD(GPIO_FUNC0_OUT_SEL, OUT_SEL, 0, 9)
    FIELD(GPIO_FUNC0_OUT_SEL, OUT_INV, 9, 1)
    FIELD(GPIO_FUNC0_OUT_SEL, OEN_SEL, 10, 1)
REG32(GPIO_CLOCK_GATE,   0x62C)
REG32(GPIO_DATE,         0x6FC)

#define GPIO_MMIO_SIZE   0x700
#define IOMUX_MMIO_SIZE  0x100
#define IOMUX_PU         BIT(8)
#define IOMUX_PD         BIT(7)

#define INT_ENA_CPU      BIT(0)
#define INT_ENA_NMI      BIT(1)

enum { INT_NONE, INT_POSEDGE, INT_NEGEDGE, INT_ANYEDGE, INT_LOW, INT_HIGH };

struct Esp32s3GpioFullState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion iomux_mem;
    qemu_irq irq;
    qemu_irq pin_out[ESP32S3_GPIO_NUM];

    uint32_t strap_mode;

    uint32_t bt_select;
    uint32_t sdio_select;
    uint32_t clock_gate;
    uint64_t out;               /* GPIO_OUT / OUT1 */
    uint64_t enable;            /* GPIO_ENABLE / ENABLE1 */
    uint64_t status;            /* latched interrupt status */
    uint32_t pin_reg[PIN_REGS];
    uint32_t out_sel[PIN_REGS];
    uint32_t in_sel[ESP32S3_GPIO_SIG_COUNT];
    uint32_t iomux_ctrl;
    uint32_t iomux[ESP32S3_GPIO_NUM];

    uint64_t ext_level;         /* level driven from outside */
    uint64_t ext_driven;        /* pads that have an external driver */
    uint64_t pad_level;         /* last computed pad level */
    uint64_t out_level_sent;    /* last level reported on pin_out */
    bool out_level_valid;
    uint8_t sig_level[ESP32S3_GPIO_SIG_COUNT];
};

static inline bool bit64(uint64_t v, int n)
{
    return (v >> n) & 1;
}

/* Is the pad driven by the chip, and at which level? */
static bool pad_chip_output(Esp32s3GpioFullState *s, int pin, bool *level)
{
    const uint32_t cfg = s->out_sel[pin];
    const uint32_t sel = FIELD_EX32(cfg, GPIO_FUNC0_OUT_SEL, OUT_SEL);
    bool en;
    bool lvl;

    if (sel >= SIG_GPIO_OUT) {
        en = bit64(s->enable, pin);
        lvl = bit64(s->out, pin);
    } else {
        /* OEN_SEL = 1: output enable from GPIO_ENABLE; 0: the peripheral enables its output */
        en = FIELD_EX32(cfg, GPIO_FUNC0_OUT_SEL, OEN_SEL) ? bit64(s->enable, pin) : true;
        lvl = s->sig_level[sel] ^ FIELD_EX32(cfg, GPIO_FUNC0_OUT_SEL, OUT_INV);
    }
    *level = lvl;
    return en;
}

static bool pad_level(Esp32s3GpioFullState *s, int pin)
{
    bool lvl;

    if (pad_chip_output(s, pin, &lvl)) {
        return lvl;
    }
    if (bit64(s->ext_driven, pin)) {
        return bit64(s->ext_level, pin);
    }
    if (s->iomux[pin] & IOMUX_PU) {
        return true;
    }
    return false;
}

static uint64_t int_mask(Esp32s3GpioFullState *s, uint32_t ena_bit)
{
    uint64_t m = 0;
    for (int pin = 0; pin < ESP32S3_GPIO_NUM; pin++) {
        if (FIELD_EX32(s->pin_reg[pin], GPIO_PIN0, INT_ENA) & ena_bit) {
            m |= 1ull << pin;
        }
    }
    return m;
}

static void update_irq(Esp32s3GpioFullState *s)
{
    const uint64_t pending = s->status & (int_mask(s, INT_ENA_CPU) | int_mask(s, INT_ENA_NMI));
    qemu_set_irq(s->irq, pending != 0);
}

/* Level-type interrupts stay latched while the level is active */
static void latch_levels(Esp32s3GpioFullState *s)
{
    for (int pin = 0; pin < ESP32S3_GPIO_NUM; pin++) {
        const uint32_t type = FIELD_EX32(s->pin_reg[pin], GPIO_PIN0, INT_TYPE);
        const bool lvl = bit64(s->pad_level, pin);
        if ((type == INT_LOW && !lvl) || (type == INT_HIGH && lvl)) {
            s->status |= 1ull << pin;
        }
    }
}

/* Recompute every pad, latch edges, report pad changes to the board, update the CPU interrupt */
static void update_pads(Esp32s3GpioFullState *s)
{
    uint64_t level = 0;
    uint64_t out_level = 0;

    for (int pin = 0; pin < ESP32S3_GPIO_NUM; pin++) {
        bool drv;
        if (pad_level(s, pin)) {
            level |= 1ull << pin;
        }
        /* Board side: a released pad reads 1 */
        if (!pad_chip_output(s, pin, &drv) || drv) {
            out_level |= 1ull << pin;
        }
    }

    const uint64_t changed = level ^ s->pad_level;
    for (int pin = 0; pin < ESP32S3_GPIO_NUM; pin++) {
        if (!bit64(changed, pin)) {
            continue;
        }
        const bool rising = bit64(level, pin);
        const uint32_t type = FIELD_EX32(s->pin_reg[pin], GPIO_PIN0, INT_TYPE);
        if ((type == INT_POSEDGE && rising) || (type == INT_NEGEDGE && !rising) || type == INT_ANYEDGE) {
            s->status |= 1ull << pin;
        }
    }
    s->pad_level = level;
    latch_levels(s);

    const uint64_t out_changed = s->out_level_valid ? (out_level ^ s->out_level_sent) : ~0ull;
    s->out_level_sent = out_level;
    s->out_level_valid = true;
    for (int pin = 0; pin < ESP32S3_GPIO_NUM; pin++) {
        if (bit64(out_changed, pin)) {
            qemu_set_irq(s->pin_out[pin], bit64(out_level, pin));
        }
    }

    update_irq(s);
}

static void set_bank(uint64_t *reg, int bank, uint32_t value)
{
    if (bank == 0) {
        *reg = (*reg & ~0xFFFFFFFFull) | value;
    } else {
        *reg = (*reg & 0xFFFFFFFFull) | ((uint64_t)(value & BANK1_MASK) << 32);
    }
}

static uint32_t get_bank(uint64_t reg, int bank)
{
    return bank == 0 ? (uint32_t)reg : (uint32_t)(reg >> 32) & BANK1_MASK;
}

static uint64_t bank_bits(int bank, uint32_t value)
{
    return bank == 0 ? value : (uint64_t)(value & BANK1_MASK) << 32;
}

static uint64_t esp32s3_gpio_read(void *opaque, hwaddr addr, unsigned int size)
{
    Esp32s3GpioFullState *s = ESP32S3_GPIO_FULL(opaque);

    switch (addr) {
    case A_GPIO_BT_SELECT:   return s->bt_select;
    case A_GPIO_OUT:         return get_bank(s->out, 0);
    case A_GPIO_OUT1:        return get_bank(s->out, 1);
    case A_GPIO_SDIO_SELECT: return s->sdio_select;
    case A_GPIO_ENABLE:      return get_bank(s->enable, 0);
    case A_GPIO_ENABLE1:     return get_bank(s->enable, 1);
    case A_GPIO_STRAP:       return s->strap_mode;
    case A_GPIO_IN:          return get_bank(s->pad_level, 0);
    case A_GPIO_IN1:         return get_bank(s->pad_level, 1);
    case A_GPIO_STATUS:      return get_bank(s->status, 0);
    case A_GPIO_STATUS1:     return get_bank(s->status, 1);
    case A_GPIO_PCPU_INT:    return get_bank(s->status & int_mask(s, INT_ENA_CPU), 0);
    case A_GPIO_PCPU_INT1:   return get_bank(s->status & int_mask(s, INT_ENA_CPU), 1);
    case A_GPIO_PCPU_NMI_INT:  return get_bank(s->status & int_mask(s, INT_ENA_NMI), 0);
    case A_GPIO_PCPU_NMI_INT1: return get_bank(s->status & int_mask(s, INT_ENA_NMI), 1);
    case A_GPIO_CPUSDIO_INT:
    case A_GPIO_CPUSDIO_INT1:
        return 0;
    case A_GPIO_STATUS_NEXT:  return get_bank(s->status, 0);
    case A_GPIO_STATUS_NEXT1: return get_bank(s->status, 1);
    case A_GPIO_CLOCK_GATE:  return s->clock_gate;
    case A_GPIO_DATE:        return 0x1907040;
    default:
        break;
    }
    if (addr >= A_GPIO_PIN0 && addr < A_GPIO_PIN0 + PIN_REGS * 4) {
        return s->pin_reg[(addr - A_GPIO_PIN0) / 4];
    }
    if (addr >= A_GPIO_FUNC0_IN_SEL && addr < A_GPIO_FUNC0_IN_SEL + ESP32S3_GPIO_SIG_COUNT * 4) {
        return s->in_sel[(addr - A_GPIO_FUNC0_IN_SEL) / 4];
    }
    if (addr >= A_GPIO_FUNC0_OUT_SEL && addr < A_GPIO_FUNC0_OUT_SEL + PIN_REGS * 4) {
        return s->out_sel[(addr - A_GPIO_FUNC0_OUT_SEL) / 4];
    }
    qemu_log_mask(LOG_UNIMP, "%s: read of unimplemented register 0x%" HWADDR_PRIx "\n", __func__, addr);
    return 0;
}

static void esp32s3_gpio_write(void *opaque, hwaddr addr, uint64_t value, unsigned int size)
{
    Esp32s3GpioFullState *s = ESP32S3_GPIO_FULL(opaque);
    const uint32_t v = value;

    switch (addr) {
    case A_GPIO_BT_SELECT:   s->bt_select = v; return;
    case A_GPIO_SDIO_SELECT: s->sdio_select = v; return;
    case A_GPIO_CLOCK_GATE:  s->clock_gate = v; return;
    case A_GPIO_OUT:         set_bank(&s->out, 0, v); break;
    case A_GPIO_OUT_W1TS:    s->out |= bank_bits(0, v); break;
    case A_GPIO_OUT_W1TC:    s->out &= ~bank_bits(0, v); break;
    case A_GPIO_OUT1:        set_bank(&s->out, 1, v); break;
    case A_GPIO_OUT1_W1TS:   s->out |= bank_bits(1, v); break;
    case A_GPIO_OUT1_W1TC:   s->out &= ~bank_bits(1, v); break;
    case A_GPIO_ENABLE:      set_bank(&s->enable, 0, v); break;
    case A_GPIO_ENABLE_W1TS: s->enable |= bank_bits(0, v); break;
    case A_GPIO_ENABLE_W1TC: s->enable &= ~bank_bits(0, v); break;
    case A_GPIO_ENABLE1:     set_bank(&s->enable, 1, v); break;
    case A_GPIO_ENABLE1_W1TS: s->enable |= bank_bits(1, v); break;
    case A_GPIO_ENABLE1_W1TC: s->enable &= ~bank_bits(1, v); break;
    case A_GPIO_STATUS:      set_bank(&s->status, 0, v); break;
    case A_GPIO_STATUS_W1TS: s->status |= bank_bits(0, v); break;
    case A_GPIO_STATUS_W1TC: s->status &= ~bank_bits(0, v); break;
    case A_GPIO_STATUS1:     set_bank(&s->status, 1, v); break;
    case A_GPIO_STATUS1_W1TS: s->status |= bank_bits(1, v); break;
    case A_GPIO_STATUS1_W1TC: s->status &= ~bank_bits(1, v); break;
    case A_GPIO_STRAP:
    case A_GPIO_IN:
    case A_GPIO_IN1:
    case A_GPIO_DATE:
        return;
    default:
        if (addr >= A_GPIO_PIN0 && addr < A_GPIO_PIN0 + PIN_REGS * 4) {
            s->pin_reg[(addr - A_GPIO_PIN0) / 4] = v;
        } else if (addr >= A_GPIO_FUNC0_IN_SEL && addr < A_GPIO_FUNC0_IN_SEL + ESP32S3_GPIO_SIG_COUNT * 4) {
            s->in_sel[(addr - A_GPIO_FUNC0_IN_SEL) / 4] = v;
            return;
        } else if (addr >= A_GPIO_FUNC0_OUT_SEL && addr < A_GPIO_FUNC0_OUT_SEL + PIN_REGS * 4) {
            s->out_sel[(addr - A_GPIO_FUNC0_OUT_SEL) / 4] = v;
        } else {
            qemu_log_mask(LOG_UNIMP, "%s: write of unimplemented register 0x%" HWADDR_PRIx "\n", __func__, addr);
            return;
        }
        break;
    }
    update_pads(s);
}

static const MemoryRegionOps esp32s3_gpio_ops = {
    .read = esp32s3_gpio_read,
    .write = esp32s3_gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static uint64_t esp32s3_iomux_read(void *opaque, hwaddr addr, unsigned int size)
{
    Esp32s3GpioFullState *s = ESP32S3_GPIO_FULL(opaque);

    if (addr == 0) {
        return s->iomux_ctrl;
    }
    const int pin = (addr - 4) / 4;
    return pin < ESP32S3_GPIO_NUM ? s->iomux[pin] : 0;
}

static void esp32s3_iomux_write(void *opaque, hwaddr addr, uint64_t value, unsigned int size)
{
    Esp32s3GpioFullState *s = ESP32S3_GPIO_FULL(opaque);

    if (addr == 0) {
        s->iomux_ctrl = value;
        return;
    }
    const int pin = (addr - 4) / 4;
    if (pin < ESP32S3_GPIO_NUM) {
        s->iomux[pin] = value;
        update_pads(s);
    }
}

static const MemoryRegionOps esp32s3_iomux_ops = {
    .read = esp32s3_iomux_read,
    .write = esp32s3_iomux_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void esp32s3_gpio_pin_in(void *opaque, int pin, int level)
{
    Esp32s3GpioFullState *s = ESP32S3_GPIO_FULL(opaque);

    s->ext_driven |= 1ull << pin;
    if (level) {
        s->ext_level |= 1ull << pin;
    } else {
        s->ext_level &= ~(1ull << pin);
    }
    update_pads(s);
}

static void esp32s3_gpio_sig_in(void *opaque, int sig, int level)
{
    Esp32s3GpioFullState *s = ESP32S3_GPIO_FULL(opaque);

    s->sig_level[sig] = level != 0;
    update_pads(s);
}

static void esp32s3_gpio_reset_hold(Object *obj, ResetType type)
{
    Esp32s3GpioFullState *s = ESP32S3_GPIO_FULL(obj);

    s->bt_select = 0;
    s->sdio_select = 0;
    s->clock_gate = 1;
    s->out = 0;
    s->enable = 0;
    s->status = 0;
    memset(s->pin_reg, 0, sizeof(s->pin_reg));
    for (int i = 0; i < PIN_REGS; i++) {
        s->out_sel[i] = SIG_GPIO_OUT;
    }
    memset(s->in_sel, 0, sizeof(s->in_sel));
    s->iomux_ctrl = 0;
    memset(s->iomux, 0, sizeof(s->iomux));
    /* External drivers and peripheral signals keep their state across a chip reset */
    s->out_level_valid = false;
    s->pad_level = 0;
}

static void esp32s3_gpio_reset_exit(Object *obj, ResetType type)
{
    Esp32s3GpioFullState *s = ESP32S3_GPIO_FULL(obj);

    /* Compute the pad levels without latching spurious edges from the reset itself */
    for (int pin = 0; pin < ESP32S3_GPIO_NUM; pin++) {
        if (pad_level(s, pin)) {
            s->pad_level |= 1ull << pin;
        }
    }
    update_pads(s);
}

static void esp32s3_gpio_init(Object *obj)
{
    Esp32s3GpioFullState *s = ESP32S3_GPIO_FULL(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &esp32s3_gpio_ops, s, TYPE_ESP32S3_GPIO_FULL, GPIO_MMIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    memory_region_init_io(&s->iomux_mem, obj, &esp32s3_iomux_ops, s, TYPE_ESP32S3_GPIO_FULL ".iomux",
                          IOMUX_MMIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomux_mem);
    sysbus_init_irq(sbd, &s->irq);

    qdev_init_gpio_in_named(DEVICE(obj), esp32s3_gpio_pin_in, ESP32S3_GPIO_PIN_IN, ESP32S3_GPIO_NUM);
    qdev_init_gpio_out_named(DEVICE(obj), s->pin_out, ESP32S3_GPIO_PIN_OUT, ESP32S3_GPIO_NUM);
    qdev_init_gpio_in_named(DEVICE(obj), esp32s3_gpio_sig_in, ESP32S3_GPIO_SIG_IN, ESP32S3_GPIO_SIG_COUNT);

    /* Peripheral output signals idle high until their peripheral drives them */
    memset(s->sig_level, 1, sizeof(s->sig_level));
}

static Property esp32s3_gpio_properties[] = {
    /* SPI flash boot, as the upstream esp32s3 GPIO model */
    DEFINE_PROP_UINT32("strap_mode", Esp32s3GpioFullState, strap_mode, 0x4),
    DEFINE_PROP_END_OF_LIST(),
};

static void esp32s3_gpio_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = esp32s3_gpio_reset_hold;
    rc->phases.exit = esp32s3_gpio_reset_exit;
    device_class_set_props(dc, esp32s3_gpio_properties);
}

static const TypeInfo esp32s3_gpio_info = {
    .name = TYPE_ESP32S3_GPIO_FULL,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Esp32s3GpioFullState),
    .instance_init = esp32s3_gpio_init,
    .class_init = esp32s3_gpio_class_init,
};

static void esp32s3_gpio_register_types(void)
{
    type_register_static(&esp32s3_gpio_info);
}

type_init(esp32s3_gpio_register_types)
