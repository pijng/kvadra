/*
 * Everest ES8311 (audio codec) and ES7210 (4-channel ADC): plain register
 * files with an auto-incrementing 8-bit register pointer and the chip ID
 * registers preset. There is no I2S in the emulator, so no audio path.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "hw/amoled216/i2c_devices.h"

#define TYPE_ES_CODEC "es-codec"
OBJECT_DECLARE_TYPE(EsCodecState, EsCodecClass, ES_CODEC)

typedef struct EsCodecRegDefault {
    uint8_t reg;
    uint8_t val;
    bool read_only;     /* chip ID registers ignore writes */
} EsCodecRegDefault;

struct EsCodecClass {
    I2CSlaveClass parent_class;

    const EsCodecRegDefault *defaults;
    size_t ndefaults;
};

struct EsCodecState {
    I2CSlave parent_obj;

    uint8_t regs[256];
    uint8_t ptr;
    bool addr_byte;
};

/* ES8311: reg 0x00 resets to 0x1F; chip ID 0xFD/0xFE, version 0xFF */
static const EsCodecRegDefault es8311_defaults[] = {
    { 0x00, 0x1f, false },
    { 0xfd, 0x83, true },
    { 0xfe, 0x11, true },
    { 0xff, 0x00, true },
};

/* ES7210: chip ID1/ID0 at 0x3D/0x3E (ES7210 datasheet) */
static const EsCodecRegDefault es7210_defaults[] = {
    { 0x3d, 0x72, true },
    { 0x3e, 0x10, true },
};

static bool es_codec_read_only(EsCodecClass *ec, uint8_t reg)
{
    size_t i;

    for (i = 0; i < ec->ndefaults; i++) {
        if (ec->defaults[i].reg == reg) {
            return ec->defaults[i].read_only;
        }
    }
    return false;
}

static int es_codec_event(I2CSlave *i2c, enum i2c_event event)
{
    EsCodecState *s = ES_CODEC(i2c);

    if (event == I2C_START_SEND) {
        s->addr_byte = true;
    }
    return 0;
}

static int es_codec_send(I2CSlave *i2c, uint8_t data)
{
    EsCodecState *s = ES_CODEC(i2c);

    if (s->addr_byte) {
        s->ptr = data;
        s->addr_byte = false;
        return 0;
    }
    if (!es_codec_read_only(ES_CODEC_GET_CLASS(s), s->ptr)) {
        s->regs[s->ptr] = data;
    }
    s->ptr++;
    return 0;
}

static uint8_t es_codec_recv(I2CSlave *i2c)
{
    EsCodecState *s = ES_CODEC(i2c);

    return s->regs[s->ptr++];
}

static void es_codec_reset(DeviceState *dev)
{
    EsCodecState *s = ES_CODEC(dev);
    EsCodecClass *ec = ES_CODEC_GET_CLASS(s);
    size_t i;

    memset(s->regs, 0, sizeof(s->regs));
    for (i = 0; i < ec->ndefaults; i++) {
        s->regs[ec->defaults[i].reg] = ec->defaults[i].val;
    }
    s->ptr = 0;
    s->addr_byte = false;
}

static const VMStateDescription vmstate_es_codec = {
    .name = TYPE_ES_CODEC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, EsCodecState),
        VMSTATE_UINT8_ARRAY(regs, EsCodecState, 256),
        VMSTATE_UINT8(ptr, EsCodecState),
        VMSTATE_BOOL(addr_byte, EsCodecState),
        VMSTATE_END_OF_LIST()
    }
};

static void es_codec_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = es_codec_event;
    k->send = es_codec_send;
    k->recv = es_codec_recv;
    device_class_set_legacy_reset(dc, es_codec_reset);
    dc->vmsd = &vmstate_es_codec;
}

static void es8311_class_init(ObjectClass *klass, void *data)
{
    EsCodecClass *ec = ES_CODEC_CLASS(klass);

    ec->defaults = es8311_defaults;
    ec->ndefaults = ARRAY_SIZE(es8311_defaults);
    DEVICE_CLASS(klass)->desc = "Everest ES8311 audio codec (registers only)";
}

static void es7210_class_init(ObjectClass *klass, void *data)
{
    EsCodecClass *ec = ES_CODEC_CLASS(klass);

    ec->defaults = es7210_defaults;
    ec->ndefaults = ARRAY_SIZE(es7210_defaults);
    DEVICE_CLASS(klass)->desc = "Everest ES7210 audio ADC (registers only)";
}

static const TypeInfo es_codec_types[] = {
    {
        .name = TYPE_ES_CODEC,
        .parent = TYPE_I2C_SLAVE,
        .instance_size = sizeof(EsCodecState),
        .class_size = sizeof(EsCodecClass),
        .class_init = es_codec_class_init,
        .abstract = true,
    }, {
        .name = TYPE_ES8311,
        .parent = TYPE_ES_CODEC,
        .class_init = es8311_class_init,
    }, {
        .name = TYPE_ES7210,
        .parent = TYPE_ES_CODEC,
        .class_init = es7210_class_init,
    },
};

DEFINE_TYPES(es_codec_types)
