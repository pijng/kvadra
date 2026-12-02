/*
 * QST QMI8658 6-axis IMU (I2C). The device lies still and flat: the
 * accelerometer reads +1 g on Z at the configured full scale, the gyroscope
 * reads zero and the temperature is 25 C. Output registers are only live for
 * the sensors enabled in CTRL7. CTRL1.ADDR_AI selects register auto-increment
 * and CTRL1.BE the byte order of 16-bit outputs, as on the chip. CTRL9 host
 * commands complete immediately (STATUSINT.CmdDone). FIFO, motion engine and
 * INT1/INT2 are not modelled.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "hw/amoled216/i2c_devices.h"

OBJECT_DECLARE_SIMPLE_TYPE(Qmi8658State, QMI8658)

#define QMI8658_WHO_AM_I        0x00
#define QMI8658_REVISION_ID     0x01
#define QMI8658_CTRL1           0x02
#define QMI8658_CTRL2           0x03
#define QMI8658_CTRL7           0x08
#define QMI8658_CTRL9           0x0A
#define QMI8658_STATUSINT       0x2D
#define QMI8658_STATUS0         0x2E
#define QMI8658_STATUS1         0x2F
#define QMI8658_TIMESTAMP_L     0x30
#define QMI8658_TIMESTAMP_H     0x32
#define QMI8658_TEMP_L          0x33
#define QMI8658_AX_L            0x35
#define QMI8658_AZ_L            0x39
#define QMI8658_GX_L            0x3B
#define QMI8658_GZ_H            0x40
#define QMI8658_RST_RESULT      0x4D
#define QMI8658_RESET           0x60
#define QMI8658_NREGS           0x80

#define QMI8658_WHO_AM_I_VALUE  0x05
#define QMI8658_REVISION_VALUE  0x7C
#define QMI8658_CTRL1_ADDR_AI   BIT(6)
#define QMI8658_CTRL1_BE        BIT(5)
#define QMI8658_CTRL7_AEN       BIT(0)
#define QMI8658_CTRL7_GEN       BIT(1)
#define QMI8658_STATUSINT_AVAIL BIT(0)
#define QMI8658_STATUSINT_LOCKED BIT(1)
#define QMI8658_STATUSINT_CMD_DONE BIT(7)
#define QMI8658_STATUS0_ADA     BIT(0)
#define QMI8658_STATUS0_GDA     BIT(1)
#define QMI8658_CMD_ACK         0x00
#define QMI8658_RESET_CMD       0xB0
#define QMI8658_RST_DONE        0x80
#define QMI8658_TEMP_C          25

struct Qmi8658State {
    I2CSlave parent_obj;

    uint8_t regs[QMI8658_NREGS];
    uint8_t ptr;
    bool addr_byte;
};

static int16_t qmi8658_sample(Qmi8658State *s, uint8_t idx)
{
    uint8_t ctrl7 = s->regs[QMI8658_CTRL7];

    switch (idx) {
    case 0:     /* temperature, 1/256 C per LSB */
        return QMI8658_TEMP_C * 256;
    case 3:     /* accel Z: 1 g at aFS = 2/4/8/16 g */
        if (ctrl7 & QMI8658_CTRL7_AEN) {
            return 16384 >> ((s->regs[QMI8658_CTRL2] >> 4) & 3);
        }
        return 0;
    default:    /* accel X/Y, gyro X/Y/Z */
        return 0;
    }
}

static uint8_t qmi8658_read_reg(Qmi8658State *s, uint8_t reg)
{
    uint8_t ctrl7 = s->regs[QMI8658_CTRL7];

    switch (reg) {
    case QMI8658_STATUSINT:
        return s->regs[reg] |
               ((ctrl7 & (QMI8658_CTRL7_AEN | QMI8658_CTRL7_GEN)) ?
                QMI8658_STATUSINT_AVAIL | QMI8658_STATUSINT_LOCKED : 0);
    case QMI8658_STATUS0:
        return ((ctrl7 & QMI8658_CTRL7_AEN) ? QMI8658_STATUS0_ADA : 0) |
               ((ctrl7 & QMI8658_CTRL7_GEN) ? QMI8658_STATUS0_GDA : 0);
    case QMI8658_TIMESTAMP_L ... QMI8658_TIMESTAMP_H: {
        /* Sample counter; approximated at 1 kHz of virtual time */
        uint32_t ts = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) & 0xffffff;
        return ts >> ((reg - QMI8658_TIMESTAMP_L) * 8);
    }
    case QMI8658_TEMP_L ... QMI8658_GZ_H: {
        uint8_t off = reg - QMI8658_TEMP_L;
        uint16_t v = qmi8658_sample(s, off / 2);
        bool high = off & 1;

        if (s->regs[QMI8658_CTRL1] & QMI8658_CTRL1_BE) {
            high = !high;
        }
        return high ? v >> 8 : v & 0xff;
    }
    default:
        return s->regs[reg];
    }
}

static void qmi8658_reset_regs(Qmi8658State *s)
{
    memset(s->regs, 0, sizeof(s->regs));
    s->regs[QMI8658_WHO_AM_I] = QMI8658_WHO_AM_I_VALUE;
    s->regs[QMI8658_REVISION_ID] = QMI8658_REVISION_VALUE;
    s->regs[QMI8658_CTRL1] = QMI8658_CTRL1_BE;
    s->regs[QMI8658_RST_RESULT] = QMI8658_RST_DONE;
}

static void qmi8658_write_reg(Qmi8658State *s, uint8_t reg, uint8_t data)
{
    switch (reg) {
    case QMI8658_WHO_AM_I:
    case QMI8658_REVISION_ID:
    case QMI8658_STATUSINT ... QMI8658_GZ_H:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "qmi8658: write to read-only register 0x%02x\n", reg);
        break;
    case QMI8658_CTRL9:
        s->regs[reg] = data;
        if (data == QMI8658_CMD_ACK) {
            s->regs[QMI8658_STATUSINT] &= ~QMI8658_STATUSINT_CMD_DONE;
        } else {
            s->regs[QMI8658_STATUSINT] |= QMI8658_STATUSINT_CMD_DONE;
        }
        break;
    case QMI8658_RESET:
        if (data == QMI8658_RESET_CMD) {
            qmi8658_reset_regs(s);
        }
        break;
    default:
        s->regs[reg] = data;
        break;
    }
}

static void qmi8658_advance(Qmi8658State *s)
{
    if (s->regs[QMI8658_CTRL1] & QMI8658_CTRL1_ADDR_AI) {
        s->ptr = (s->ptr + 1) % QMI8658_NREGS;
    }
}

static int qmi8658_event(I2CSlave *i2c, enum i2c_event event)
{
    Qmi8658State *s = QMI8658(i2c);

    if (event == I2C_START_SEND) {
        s->addr_byte = true;
    }
    return 0;
}

static int qmi8658_send(I2CSlave *i2c, uint8_t data)
{
    Qmi8658State *s = QMI8658(i2c);

    if (s->addr_byte) {
        s->ptr = data % QMI8658_NREGS;
        s->addr_byte = false;
        return 0;
    }
    qmi8658_write_reg(s, s->ptr, data);
    qmi8658_advance(s);
    return 0;
}

static uint8_t qmi8658_recv(I2CSlave *i2c)
{
    Qmi8658State *s = QMI8658(i2c);
    uint8_t v = qmi8658_read_reg(s, s->ptr);

    qmi8658_advance(s);
    return v;
}

static void qmi8658_reset(DeviceState *dev)
{
    Qmi8658State *s = QMI8658(dev);

    qmi8658_reset_regs(s);
    s->ptr = 0;
    s->addr_byte = false;
}

static const VMStateDescription vmstate_qmi8658 = {
    .name = TYPE_QMI8658,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, Qmi8658State),
        VMSTATE_UINT8_ARRAY(regs, Qmi8658State, QMI8658_NREGS),
        VMSTATE_UINT8(ptr, Qmi8658State),
        VMSTATE_BOOL(addr_byte, Qmi8658State),
        VMSTATE_END_OF_LIST()
    }
};

static void qmi8658_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *k = I2C_SLAVE_CLASS(klass);

    k->event = qmi8658_event;
    k->send = qmi8658_send;
    k->recv = qmi8658_recv;
    device_class_set_legacy_reset(dc, qmi8658_reset);
    dc->vmsd = &vmstate_qmi8658;
    dc->desc = "QST QMI8658 IMU";
}

static const TypeInfo qmi8658_info = {
    .name = TYPE_QMI8658,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(Qmi8658State),
    .class_init = qmi8658_class_init,
};

static void qmi8658_register_types(void)
{
    type_register_static(&qmi8658_info);
}

type_init(qmi8658_register_types)
