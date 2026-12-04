/*
 * ESP32-S3 GPSPI2/GPSPI3 master emulation (user-defined transactions)
 *
 * A transaction starts when CMD.USR is set. Its phases (command, address, dummy, data out,
 * data in) are decoded from USER/USER1/USER2/CTRL/MS_DLEN, its duration is computed from the
 * clock register, and at the end of that virtual time the data moves (W0..W15 or GDMA), the
 * attached device sees the transaction, USR clears and TRANS_DONE is raised.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/registerfields.h"
#include "hw/dma/esp_gdma.h"
#include "hw/amoled216/soc.h"
#include "hw/amoled216/esp_qspi.h"

OBJECT_DECLARE_SIMPLE_TYPE(Esp32s3GpspiState, ESP32S3_GPSPI)

REG32(SPI_CMD, 0x00)
    FIELD(SPI_CMD, UPDATE, 23, 1)
    FIELD(SPI_CMD, USR, 24, 1)
REG32(SPI_ADDR, 0x04)
REG32(SPI_CTRL, 0x08)
    FIELD(SPI_CTRL, FADDR_DUAL, 5, 1)
    FIELD(SPI_CTRL, FADDR_QUAD, 6, 1)
    FIELD(SPI_CTRL, FADDR_OCT, 7, 1)
    FIELD(SPI_CTRL, FCMD_DUAL, 8, 1)
    FIELD(SPI_CTRL, FCMD_QUAD, 9, 1)
    FIELD(SPI_CTRL, FCMD_OCT, 10, 1)
    FIELD(SPI_CTRL, FREAD_DUAL, 14, 1)
    FIELD(SPI_CTRL, FREAD_QUAD, 15, 1)
    FIELD(SPI_CTRL, FREAD_OCT, 16, 1)
    FIELD(SPI_CTRL, RD_BIT_ORDER, 23, 2)
    FIELD(SPI_CTRL, WR_BIT_ORDER, 25, 2)
REG32(SPI_CLOCK, 0x0C)
    FIELD(SPI_CLOCK, CLKCNT_N, 12, 6)
    FIELD(SPI_CLOCK, CLKDIV_PRE, 18, 4)
    FIELD(SPI_CLOCK, CLK_EQU_SYSCLK, 31, 1)
REG32(SPI_USER, 0x10)
    FIELD(SPI_USER, DOUTDIN, 0, 1)
    FIELD(SPI_USER, QPI_MODE, 3, 1)
    FIELD(SPI_USER, OPI_MODE, 4, 1)
    FIELD(SPI_USER, CS_HOLD, 6, 1)
    FIELD(SPI_USER, CS_SETUP, 7, 1)
    FIELD(SPI_USER, FWRITE_DUAL, 12, 1)
    FIELD(SPI_USER, FWRITE_QUAD, 13, 1)
    FIELD(SPI_USER, FWRITE_OCT, 14, 1)
    FIELD(SPI_USER, SIO, 17, 1)
    FIELD(SPI_USER, MISO_HIGHPART, 24, 1)
    FIELD(SPI_USER, MOSI_HIGHPART, 25, 1)
    FIELD(SPI_USER, USR_MOSI, 27, 1)
    FIELD(SPI_USER, USR_MISO, 28, 1)
    FIELD(SPI_USER, USR_DUMMY, 29, 1)
    FIELD(SPI_USER, USR_ADDR, 30, 1)
    FIELD(SPI_USER, USR_COMMAND, 31, 1)
REG32(SPI_USER1, 0x14)
    FIELD(SPI_USER1, DUMMY_CYCLELEN, 0, 8)
    FIELD(SPI_USER1, CS_SETUP_TIME, 17, 5)
    FIELD(SPI_USER1, CS_HOLD_TIME, 22, 5)
    FIELD(SPI_USER1, ADDR_BITLEN, 27, 5)
REG32(SPI_USER2, 0x18)
    FIELD(SPI_USER2, COMMAND_VALUE, 0, 16)
    FIELD(SPI_USER2, COMMAND_BITLEN, 28, 4)
REG32(SPI_MS_DLEN, 0x1C)
    FIELD(SPI_MS_DLEN, BITLEN, 0, 18)
REG32(SPI_MISC, 0x20)
    FIELD(SPI_MISC, CS0_DIS, 0, 1)
    FIELD(SPI_MISC, MASTER_CS_POL, 7, 6)
    FIELD(SPI_MISC, CS_KEEP_ACTIVE, 30, 1)
REG32(SPI_DIN_MODE, 0x24)
REG32(SPI_DIN_NUM, 0x28)
REG32(SPI_DOUT_MODE, 0x2C)
REG32(SPI_DMA_CONF, 0x30)
    FIELD(SPI_DMA_CONF, OUTFIFO_EMPTY, 0, 1)
    FIELD(SPI_DMA_CONF, INFIFO_FULL, 1, 1)
    FIELD(SPI_DMA_CONF, SEG_TRANS_EN, 18, 1)
    FIELD(SPI_DMA_CONF, DMA_RX_ENA, 27, 1)
    FIELD(SPI_DMA_CONF, DMA_TX_ENA, 28, 1)
    FIELD(SPI_DMA_CONF, RX_AFIFO_RST, 29, 1)
    FIELD(SPI_DMA_CONF, BUF_AFIFO_RST, 30, 1)
    FIELD(SPI_DMA_CONF, DMA_AFIFO_RST, 31, 1)
REG32(SPI_DMA_INT_ENA, 0x34)
REG32(SPI_DMA_INT_CLR, 0x38)
REG32(SPI_DMA_INT_RAW, 0x3C)
    FIELD(SPI_DMA_INT_RAW, OUTFIFO_EMPTY_ERR, 1, 1)
    FIELD(SPI_DMA_INT_RAW, TRANS_DONE, 12, 1)
REG32(SPI_DMA_INT_ST, 0x40)
REG32(SPI_DMA_INT_SET, 0x44)
REG32(SPI_W0, 0x98)
REG32(SPI_SLAVE, 0xE0)
REG32(SPI_SLAVE1, 0xE4)
REG32(SPI_CLK_GATE, 0xE8)
REG32(SPI_DATE, 0xF0)

#define SPI_MMIO_SIZE    0x100
#define SPI_W_REGS       16
#define SPI_SRC_CLK_HZ   80000000u     /* APB clock, SPI_CLK_SRC_DEFAULT */
#define SPI_MAX_BYTES    ((1u << 18) / 8)
#define SPI_INLINE_NS    10000          /* shorter transactions complete inside the USR write */

struct Esp32s3GpspiState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    qemu_irq cs0;
    QEMUTimer *done_timer;

    ESPGdmaState *gdma;
    uint32_t gdma_periph;
    EspQspiDevice *device;

    uint32_t cmd;
    uint32_t addr;
    uint32_t ctrl;
    uint32_t clock;
    uint32_t user;
    uint32_t user1;
    uint32_t user2;
    uint32_t ms_dlen;
    uint32_t misc;
    uint32_t din_mode;
    uint32_t din_num;
    uint32_t dout_mode;
    uint32_t dma_conf;
    uint32_t int_ena;
    uint32_t int_raw;
    uint32_t slave;
    uint32_t slave1;
    uint32_t clk_gate;
    uint32_t w[SPI_W_REGS];

    /* Transaction latched at USR */
    bool busy;
    EspQspiXfer xfer;
    bool mosi_dma;
    bool cut_next;                      /* fault injection: cut the next DMA TX transfer */
    bool miso_dma;
    uint8_t mosi_buf[SPI_MAX_BYTES];
    uint8_t miso_buf[SPI_MAX_BYTES];

    uint64_t transactions;
};

static void gpspi_update_irq(Esp32s3GpspiState *s)
{
    qemu_set_irq(s->irq, (s->int_raw & s->int_ena) != 0);
}

static uint8_t lines_of(bool dual, bool quad, bool oct)
{
    return oct ? 8 : quad ? 4 : dual ? 2 : 1;
}

static uint32_t gpspi_clk_hz(Esp32s3GpspiState *s)
{
    if (FIELD_EX32(s->clock, SPI_CLOCK, CLK_EQU_SYSCLK)) {
        return SPI_SRC_CLK_HZ;
    }
    const uint32_t div = (FIELD_EX32(s->clock, SPI_CLOCK, CLKDIV_PRE) + 1) *
                         (FIELD_EX32(s->clock, SPI_CLOCK, CLKCNT_N) + 1);
    return SPI_SRC_CLK_HZ / div;
}

static uint64_t phase_cycles(uint32_t bits, uint8_t lines)
{
    return (bits + lines - 1) / lines;
}

static void gpspi_set_cs(Esp32s3GpspiState *s, bool active)
{
    if (FIELD_EX32(s->misc, SPI_MISC, CS0_DIS)) {
        return;
    }
    const bool pol = FIELD_EX32(s->misc, SPI_MISC, MASTER_CS_POL) & 1;
    qemu_set_irq(s->cs0, active ? pol : !pol);
}

/* Copy `bits` bits of the W registers, starting at W0 or W8, as a byte stream */
static void w_to_bytes(Esp32s3GpspiState *s, bool highpart, uint8_t *out, uint32_t bytes)
{
    const int first = highpart ? 8 : 0;
    for (uint32_t i = 0; i < bytes; i++) {
        const int reg = first + i / 4;
        out[i] = reg < SPI_W_REGS ? (s->w[reg] >> ((i % 4) * 8)) & 0xFF : 0;
    }
}

static void bytes_to_w(Esp32s3GpspiState *s, bool highpart, const uint8_t *in, uint32_t bytes)
{
    const int first = highpart ? 8 : 0;
    for (uint32_t i = 0; i < bytes; i++) {
        const int reg = first + i / 4;
        if (reg >= SPI_W_REGS) {
            break;
        }
        const int sh = (i % 4) * 8;
        s->w[reg] = (s->w[reg] & ~(0xFFu << sh)) | ((uint32_t)in[i] << sh);
    }
}

static void gpspi_done(void *opaque);

static void gpspi_start(Esp32s3GpspiState *s)
{
    EspQspiXfer *x = &s->xfer;
    const bool qpi = FIELD_EX32(s->user, SPI_USER, QPI_MODE);
    const bool opi = FIELD_EX32(s->user, SPI_USER, OPI_MODE);

    if (s->busy) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: USR set while a transaction is running\n", __func__);
        return;
    }
    if (FIELD_EX32(s->dma_conf, SPI_DMA_CONF, SEG_TRANS_EN)) {
        qemu_log_mask(LOG_UNIMP, "%s: segmented transfers are not implemented\n", __func__);
    }
    if (FIELD_EX32(s->ctrl, SPI_CTRL, WR_BIT_ORDER) || FIELD_EX32(s->ctrl, SPI_CTRL, RD_BIT_ORDER)) {
        qemu_log_mask(LOG_UNIMP, "%s: LSB-first bit order is not implemented\n", __func__);
    }

    memset(x, 0, sizeof(*x));
    x->clk_hz = gpspi_clk_hz(s);

    if (FIELD_EX32(s->user, SPI_USER, USR_COMMAND)) {
        /* USR_COMMAND_VALUE goes out bits 7..0 first, then bits 15..8 */
        const uint32_t v = FIELD_EX32(s->user2, SPI_USER2, COMMAND_VALUE);
        const uint32_t stream = ((v & 0xFF) << 8) | (v >> 8);
        x->cmd_bits = FIELD_EX32(s->user2, SPI_USER2, COMMAND_BITLEN) + 1;
        x->cmd = stream >> (16 - x->cmd_bits);
        x->cmd_lines = (qpi || opi) ? (opi ? 8 : 4) :
                       lines_of(FIELD_EX32(s->ctrl, SPI_CTRL, FCMD_DUAL), FIELD_EX32(s->ctrl, SPI_CTRL, FCMD_QUAD),
                                FIELD_EX32(s->ctrl, SPI_CTRL, FCMD_OCT));
    }
    if (FIELD_EX32(s->user, SPI_USER, USR_ADDR)) {
        /* The address goes out from bit 31 down */
        x->addr_bits = FIELD_EX32(s->user1, SPI_USER1, ADDR_BITLEN) + 1;
        x->addr = x->addr_bits >= 32 ? s->addr : s->addr >> (32 - x->addr_bits);
        x->addr_lines = (qpi || opi) ? (opi ? 8 : 4) :
                        lines_of(FIELD_EX32(s->ctrl, SPI_CTRL, FADDR_DUAL), FIELD_EX32(s->ctrl, SPI_CTRL, FADDR_QUAD),
                                 FIELD_EX32(s->ctrl, SPI_CTRL, FADDR_OCT));
    }
    if (FIELD_EX32(s->user, SPI_USER, USR_DUMMY)) {
        x->dummy_cycles = FIELD_EX32(s->user1, SPI_USER1, DUMMY_CYCLELEN) + 1;
    }

    const uint32_t data_bits = FIELD_EX32(s->ms_dlen, SPI_MS_DLEN, BITLEN) + 1;
    if (FIELD_EX32(s->user, SPI_USER, USR_MOSI)) {
        x->mosi_bits = data_bits;
        x->mosi_lines = (qpi || opi) ? (opi ? 8 : 4) :
                        lines_of(FIELD_EX32(s->user, SPI_USER, FWRITE_DUAL), FIELD_EX32(s->user, SPI_USER, FWRITE_QUAD),
                                 FIELD_EX32(s->user, SPI_USER, FWRITE_OCT));
        x->mosi = s->mosi_buf;
        s->mosi_dma = FIELD_EX32(s->dma_conf, SPI_DMA_CONF, DMA_TX_ENA);
    }
    if (FIELD_EX32(s->user, SPI_USER, USR_MISO)) {
        x->miso_bits = data_bits;
        x->miso_lines = (qpi || opi) ? (opi ? 8 : 4) :
                        lines_of(FIELD_EX32(s->ctrl, SPI_CTRL, FREAD_DUAL), FIELD_EX32(s->ctrl, SPI_CTRL, FREAD_QUAD),
                                 FIELD_EX32(s->ctrl, SPI_CTRL, FREAD_OCT));
        x->miso = s->miso_buf;
        s->miso_dma = FIELD_EX32(s->dma_conf, SPI_DMA_CONF, DMA_RX_ENA);
    }
    x->three_wire = FIELD_EX32(s->user, SPI_USER, SIO);

    uint64_t cycles = phase_cycles(x->cmd_bits, MAX(x->cmd_lines, 1)) +
                      phase_cycles(x->addr_bits, MAX(x->addr_lines, 1)) + x->dummy_cycles;
    const uint64_t out_cycles = phase_cycles(x->mosi_bits, MAX(x->mosi_lines, 1));
    const uint64_t in_cycles = phase_cycles(x->miso_bits, MAX(x->miso_lines, 1));
    cycles += FIELD_EX32(s->user, SPI_USER, DOUTDIN) ? MAX(out_cycles, in_cycles) : out_cycles + in_cycles;
    if (FIELD_EX32(s->user, SPI_USER, CS_SETUP)) {
        cycles += FIELD_EX32(s->user1, SPI_USER1, CS_SETUP_TIME) + 1;
    }
    if (FIELD_EX32(s->user, SPI_USER, CS_HOLD)) {
        cycles += FIELD_EX32(s->user1, SPI_USER1, CS_HOLD_TIME) + 1;
    }

    s->busy = true;
    s->transactions++;
    gpspi_set_cs(s, true);
    const int64_t ns = muldiv64(cycles, NANOSECONDS_PER_SECOND, x->clk_hz);
    if (ns < SPI_INLINE_NS) {
        /* A few bytes (commands, window setup): a host timer round trip would cost far more
         * than the transfer itself, so finish now (at most SPI_INLINE_NS early). */
        gpspi_done(s);
        return;
    }
    timer_mod(s->done_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
}

static void gpspi_done(void *opaque)
{
    Esp32s3GpspiState *s = ESP32S3_GPSPI(opaque);
    EspQspiXfer *x = &s->xfer;
    const uint32_t mosi_bytes = MIN((x->mosi_bits + 7) / 8, SPI_MAX_BYTES);
    const uint32_t miso_bytes = MIN((x->miso_bits + 7) / 8, SPI_MAX_BYTES);
    uint32_t chan;

    if (x->mosi_bits) {
        if (s->mosi_dma && s->cut_next) {
            s->cut_next = false;
            memset(s->mosi_buf, 0, mosi_bytes);
            s->int_raw |= R_SPI_DMA_INT_RAW_OUTFIFO_EMPTY_ERR_MASK;
        } else if (s->mosi_dma) {
            if (!s->gdma || !esp_gdma_get_channel_periph(s->gdma, s->gdma_periph, ESP_GDMA_OUT_IDX, &chan) ||
                !esp_gdma_read_channel(s->gdma, chan, s->mosi_buf, mosi_bytes)) {
                qemu_log_mask(LOG_GUEST_ERROR, "%s: DMA TX of %u bytes failed\n", __func__, mosi_bytes);
                memset(s->mosi_buf, 0, mosi_bytes);
                s->int_raw |= R_SPI_DMA_INT_RAW_OUTFIFO_EMPTY_ERR_MASK;
            }
        } else {
            w_to_bytes(s, FIELD_EX32(s->user, SPI_USER, MOSI_HIGHPART), s->mosi_buf, mosi_bytes);
        }
    }
    if (x->miso_bits) {
        memset(s->miso_buf, 0xFF, miso_bytes);
    }

    if (s->device) {
        ESP_QSPI_DEVICE_GET_CLASS(s->device)->transfer(s->device, x);
    }

    if (x->miso_bits) {
        if (s->miso_dma) {
            if (!s->gdma || !esp_gdma_get_channel_periph(s->gdma, s->gdma_periph, ESP_GDMA_IN_IDX, &chan) ||
                !esp_gdma_write_channel(s->gdma, chan, s->miso_buf, miso_bytes)) {
                qemu_log_mask(LOG_GUEST_ERROR, "%s: DMA RX of %u bytes failed\n", __func__, miso_bytes);
            }
        } else {
            bytes_to_w(s, FIELD_EX32(s->user, SPI_USER, MISO_HIGHPART), s->miso_buf, miso_bytes);
        }
    }

    if (!FIELD_EX32(s->misc, SPI_MISC, CS_KEEP_ACTIVE)) {
        gpspi_set_cs(s, false);
    }
    s->busy = false;
    s->cmd = FIELD_DP32(s->cmd, SPI_CMD, USR, 0);
    s->int_raw |= R_SPI_DMA_INT_RAW_TRANS_DONE_MASK;
    gpspi_update_irq(s);
}

static uint64_t gpspi_read(void *opaque, hwaddr addr, unsigned int size)
{
    Esp32s3GpspiState *s = ESP32S3_GPSPI(opaque);

    switch (addr) {
    case A_SPI_CMD:       return s->cmd;
    case A_SPI_ADDR:      return s->addr;
    case A_SPI_CTRL:      return s->ctrl;
    case A_SPI_CLOCK:     return s->clock;
    case A_SPI_USER:      return s->user;
    case A_SPI_USER1:     return s->user1;
    case A_SPI_USER2:     return s->user2;
    case A_SPI_MS_DLEN:   return s->ms_dlen;
    case A_SPI_MISC:      return s->misc;
    case A_SPI_DIN_MODE:  return s->din_mode;
    case A_SPI_DIN_NUM:   return s->din_num;
    case A_SPI_DOUT_MODE: return s->dout_mode;
    case A_SPI_DMA_CONF:
        /* The FIFOs are never left half full between transactions */
        return FIELD_DP32(s->dma_conf, SPI_DMA_CONF, OUTFIFO_EMPTY, !s->busy);
    case A_SPI_DMA_INT_ENA: return s->int_ena;
    case A_SPI_DMA_INT_RAW: return s->int_raw;
    case A_SPI_DMA_INT_ST:  return s->int_raw & s->int_ena;
    case A_SPI_SLAVE:     return s->slave;
    case A_SPI_SLAVE1:    return s->slave1;
    case A_SPI_CLK_GATE:  return s->clk_gate;
    case A_SPI_DATE:      return 0x2101190;
    default:
        break;
    }
    if (addr >= A_SPI_W0 && addr < A_SPI_W0 + SPI_W_REGS * 4) {
        return s->w[(addr - A_SPI_W0) / 4];
    }
    return 0;
}

static void gpspi_write(void *opaque, hwaddr addr, uint64_t value, unsigned int size)
{
    Esp32s3GpspiState *s = ESP32S3_GPSPI(opaque);
    const uint32_t v = value;

    switch (addr) {
    case A_SPI_CMD:
        /* UPDATE (latch the configuration into the SPI clock domain) completes at once;
         * USR reads 1 while a transaction runs */
        s->cmd = v & ~(R_SPI_CMD_UPDATE_MASK | R_SPI_CMD_USR_MASK);
        if (FIELD_EX32(v, SPI_CMD, USR)) {
            gpspi_start(s);
        }
        s->cmd = FIELD_DP32(s->cmd, SPI_CMD, USR, s->busy);
        break;
    case A_SPI_ADDR:      s->addr = v; break;
    case A_SPI_CTRL:      s->ctrl = v; break;
    case A_SPI_CLOCK:     s->clock = v; break;
    case A_SPI_USER:      s->user = v; break;
    case A_SPI_USER1:     s->user1 = v; break;
    case A_SPI_USER2:     s->user2 = v; break;
    case A_SPI_MS_DLEN:   s->ms_dlen = v; break;
    case A_SPI_MISC:
        s->misc = v;
        if (!s->busy) {
            gpspi_set_cs(s, FIELD_EX32(v, SPI_MISC, CS_KEEP_ACTIVE));
        }
        break;
    case A_SPI_DIN_MODE:  s->din_mode = v; break;
    case A_SPI_DIN_NUM:   s->din_num = v; break;
    case A_SPI_DOUT_MODE: s->dout_mode = v; break;
    case A_SPI_DMA_CONF:
        /* FIFO reset bits act and self-clear; the status bits are read-only */
        s->dma_conf = v & ~(R_SPI_DMA_CONF_RX_AFIFO_RST_MASK | R_SPI_DMA_CONF_BUF_AFIFO_RST_MASK |
                            R_SPI_DMA_CONF_DMA_AFIFO_RST_MASK | R_SPI_DMA_CONF_OUTFIFO_EMPTY_MASK |
                            R_SPI_DMA_CONF_INFIFO_FULL_MASK);
        break;
    case A_SPI_DMA_INT_ENA:
        s->int_ena = v;
        gpspi_update_irq(s);
        break;
    case A_SPI_DMA_INT_CLR:
        s->int_raw &= ~v;
        gpspi_update_irq(s);
        break;
    case A_SPI_DMA_INT_RAW:
        s->int_raw = v;
        gpspi_update_irq(s);
        break;
    case A_SPI_DMA_INT_SET:
        s->int_raw |= v;
        gpspi_update_irq(s);
        break;
    case A_SPI_SLAVE:
        s->slave = v;
        if (v & BIT(26)) {
            qemu_log_mask(LOG_UNIMP, "%s: slave mode is not implemented\n", __func__);
        }
        break;
    case A_SPI_SLAVE1:    s->slave1 = v; break;
    case A_SPI_CLK_GATE:  s->clk_gate = v; break;
    default:
        if (addr >= A_SPI_W0 && addr < A_SPI_W0 + SPI_W_REGS * 4) {
            s->w[(addr - A_SPI_W0) / 4] = v;
        }
        break;
    }
}

static const MemoryRegionOps gpspi_ops = {
    .read = gpspi_read,
    .write = gpspi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void gpspi_reset_hold(Object *obj, ResetType type)
{
    Esp32s3GpspiState *s = ESP32S3_GPSPI(obj);

    timer_del(s->done_timer);
    s->busy = false;
    s->cmd = 0;
    s->addr = 0;
    s->ctrl = 0x3C0000;     /* q/d/hold/wp polarities high */
    s->clock = 0x80003043;
    s->user = 0x800000C0;
    s->user1 = 0xB8410007;
    s->user2 = 0x70000000;
    s->ms_dlen = 0;
    s->misc = 0x3E;         /* CS1..CS5 disabled */
    s->din_mode = 0;
    s->din_num = 0;
    s->dout_mode = 0;
    s->dma_conf = 0;
    s->int_ena = 0;
    s->int_raw = 0;
    s->slave = 0x2800000;
    s->slave1 = 0;
    s->clk_gate = 0;
    memset(s->w, 0, sizeof(s->w));
}

static void gpspi_reset_exit(Object *obj, ResetType type)
{
    Esp32s3GpspiState *s = ESP32S3_GPSPI(obj);

    gpspi_set_cs(s, false);
    gpspi_update_irq(s);
}

static void gpspi_realize(DeviceState *dev, Error **errp)
{
    Esp32s3GpspiState *s = ESP32S3_GPSPI(dev);

    s->done_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, gpspi_done, s);
}

static void gpspi_init(Object *obj)
{
    Esp32s3GpspiState *s = ESP32S3_GPSPI(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &gpspi_ops, s, TYPE_ESP32S3_GPSPI, SPI_MMIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    qdev_init_gpio_out_named(DEVICE(obj), &s->cs0, ESP32S3_GPSPI_CS0, 1);
}

static Property gpspi_properties[] = {
    DEFINE_PROP_LINK("gdma", Esp32s3GpspiState, gdma, TYPE_ESP_GDMA, ESPGdmaState *),
    DEFINE_PROP_UINT32("gdma-periph", Esp32s3GpspiState, gdma_periph, GDMA_SPI2),
    DEFINE_PROP_END_OF_LIST(),
};

static void gpspi_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->realize = gpspi_realize;
    rc->phases.hold = gpspi_reset_hold;
    rc->phases.exit = gpspi_reset_exit;
    device_class_set_props(dc, gpspi_properties);
}

static const TypeInfo gpspi_info = {
    .name = TYPE_ESP32S3_GPSPI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Esp32s3GpspiState),
    .instance_init = gpspi_init,
    .class_init = gpspi_class_init,
};

void esp32s3_gpspi_attach(DeviceState *spi, EspQspiDevice *device)
{
    ESP32S3_GPSPI(spi)->device = device;
}

void esp32s3_gpspi_cut_next(DeviceState *spi)
{
    ESP32S3_GPSPI(spi)->cut_next = true;
}

static const TypeInfo esp_qspi_device_info = {
    .name = TYPE_ESP_QSPI_DEVICE,
    .parent = TYPE_DEVICE,
    .abstract = true,
    .instance_size = sizeof(EspQspiDevice),
    .class_size = sizeof(EspQspiDeviceClass),
};

static void gpspi_register_types(void)
{
    type_register_static(&esp_qspi_device_info);
    type_register_static(&gpspi_info);
}

type_init(gpspi_register_types)
