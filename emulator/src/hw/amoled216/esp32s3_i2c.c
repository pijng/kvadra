/*
 * ESP32-S3 I2C controller (I2C_EXT0/1), master mode.
 *
 * Register layout follows ESP-IDF soc/esp32s3/register/soc/i2c_struct.h.
 * The command list (COMD0..7) is executed against the QEMU I2C bus when
 * CTR.trans_start is written; its effects on the slaves are immediate,
 * while command_done bits, interrupts and SR.bus_busy follow the bus timing
 * derived from CLK_CONF and the SCL period registers (9 bit-times per byte).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/host-utils.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/i2c/i2c.h"
#include "hw/registerfields.h"
#include "migration/vmstate.h"
#include "hw/amoled216/soc.h"

OBJECT_DECLARE_SIMPLE_TYPE(Esp32s3I2CState, ESP32S3_I2C)

#define ESP32S3_I2C_FIFO_LEN    32
#define ESP32S3_I2C_CMD_NUM     8
#define ESP32S3_I2C_NREGS       (ESP32S3_I2C_MMIO_SIZE / 4)

/* Clock sources selected by CLK_CONF.sclk_sel */
#define ESP32S3_I2C_XTAL_HZ     40000000u
#define ESP32S3_I2C_RC_FAST_HZ  17500000u
/* Bit time used when the timing registers were never programmed (100 kHz) */
#define ESP32S3_I2C_DEFAULT_BIT_NS 10000

REG32(SCL_LOW_PERIOD, 0x00)
REG32(CTR, 0x04)
    FIELD(CTR, MS_MODE, 4, 1)
    FIELD(CTR, TRANS_START, 5, 1)
    FIELD(CTR, FSM_RST, 10, 1)
    FIELD(CTR, CONF_UPGATE, 11, 1)
REG32(SR, 0x08)
    FIELD(SR, RESP_REC, 0, 1)
    FIELD(SR, BUS_BUSY, 4, 1)
    FIELD(SR, RXFIFO_CNT, 8, 6)
    FIELD(SR, STRETCH_CAUSE, 14, 2)
    FIELD(SR, TXFIFO_CNT, 18, 6)
REG32(TO, 0x0c)
REG32(SLAVE_ADDR, 0x10)
REG32(FIFO_ST, 0x14)
    FIELD(FIFO_ST, RXFIFO_RADDR, 0, 5)
    FIELD(FIFO_ST, RXFIFO_WADDR, 5, 5)
    FIELD(FIFO_ST, TXFIFO_RADDR, 10, 5)
    FIELD(FIFO_ST, TXFIFO_WADDR, 15, 5)
REG32(FIFO_CONF, 0x18)
    FIELD(FIFO_CONF, NONFIFO_EN, 10, 1)
    FIELD(FIFO_CONF, RX_FIFO_RST, 12, 1)
    FIELD(FIFO_CONF, TX_FIFO_RST, 13, 1)
REG32(DATA, 0x1c)
REG32(INT_RAW, 0x20)
    FIELD(INT_RAW, RXFIFO_OVF, 2, 1)
    FIELD(INT_RAW, END_DETECT, 3, 1)
    FIELD(INT_RAW, MST_TXFIFO_UDF, 6, 1)
    FIELD(INT_RAW, TRANS_COMPLETE, 7, 1)
    FIELD(INT_RAW, TRANS_START, 9, 1)
    FIELD(INT_RAW, NACK, 10, 1)
    FIELD(INT_RAW, TXFIFO_OVF, 11, 1)
    FIELD(INT_RAW, RXFIFO_UDF, 12, 1)
REG32(INT_CLR, 0x24)
REG32(INT_ENA, 0x28)
REG32(INT_STATUS, 0x2c)
REG32(SDA_HOLD, 0x30)
REG32(SDA_SAMPLE, 0x34)
REG32(SCL_HIGH_PERIOD, 0x38)
    FIELD(SCL_HIGH_PERIOD, HIGH, 0, 9)
    FIELD(SCL_HIGH_PERIOD, WAIT_HIGH, 9, 7)
REG32(SCL_START_HOLD, 0x40)
REG32(SCL_RSTART_SETUP, 0x44)
REG32(SCL_STOP_HOLD, 0x48)
REG32(SCL_STOP_SETUP, 0x4c)
REG32(FILTER_CFG, 0x50)
REG32(CLK_CONF, 0x54)
    FIELD(CLK_CONF, DIV_NUM, 0, 8)
    FIELD(CLK_CONF, DIV_A, 8, 6)
    FIELD(CLK_CONF, DIV_B, 14, 6)
    FIELD(CLK_CONF, SCLK_SEL, 20, 1)
REG32(COMD0, 0x58)
    FIELD(COMD0, BYTE_NUM, 0, 8)
    FIELD(COMD0, ACK_EN, 8, 1)
    FIELD(COMD0, ACK_EXP, 9, 1)
    FIELD(COMD0, ACK_VAL, 10, 1)
    FIELD(COMD0, OPCODE, 11, 3)
    FIELD(COMD0, DONE, 31, 1)
REG32(COMD7, 0x74)
REG32(SCL_ST_TIME_OUT, 0x78)
REG32(SCL_MAIN_ST_TIME_OUT, 0x7c)
REG32(SCL_SP_CONF, 0x80)
    FIELD(SCL_SP_CONF, SCL_RST_SLV_EN, 0, 1)
REG32(SCL_STRETCH_CONF, 0x84)
    FIELD(SCL_STRETCH_CONF, SLAVE_SCL_STRETCH_CLR, 11, 1)
REG32(DATE, 0xf8)
REG32(TXFIFO_MEM, 0x100)
REG32(RXFIFO_MEM, 0x180)

#define INT_MASK_ALL 0x3ffff

/* COMDn opcodes of the ESP32-S3 (hal/esp32s3/include/hal/i2c_ll.h) */
enum {
    I2C_OP_WRITE   = 1,
    I2C_OP_STOP    = 2,
    I2C_OP_READ    = 3,
    I2C_OP_END     = 4,
    I2C_OP_RSTART  = 6,
};

typedef struct Esp32s3I2CFifo {
    uint8_t mem[ESP32S3_I2C_FIFO_LEN];
    uint8_t raddr;
    uint8_t waddr;
    uint8_t cnt;
} Esp32s3I2CFifo;

struct Esp32s3I2CState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    I2CBus *bus;
    QEMUTimer *done_timer;

    /* Plain read/write registers; registers with side effects are handled explicitly */
    uint32_t regs[ESP32S3_I2C_NREGS];
    uint32_t int_raw;
    Esp32s3I2CFifo tx;
    Esp32s3I2CFifo rx;

    /* Bus state between commands (and across END pauses) */
    bool started;       /* START issued and no STOP yet */
    bool expect_addr;   /* next WRITE byte is the address byte */
    bool addressed;     /* a slave ACKed the address */
    bool reading;       /* addressed for a read */
    uint8_t cur_addr;   /* 7-bit address currently selected */
    bool resp_nack;     /* last received ACK bit was a NACK */

    /* Command sequence in flight: results published when done_timer fires */
    bool busy;
    uint32_t pending_int;
    uint32_t pending_done;
};

static void esp32s3_i2c_update_irq(Esp32s3I2CState *s)
{
    qemu_set_irq(s->irq, !!(s->int_raw & s->regs[R_INT_ENA]));
}

static void fifo_reset(Esp32s3I2CFifo *f)
{
    f->raddr = 0;
    f->waddr = 0;
    f->cnt = 0;
}

static bool fifo_push(Esp32s3I2CFifo *f, uint8_t v)
{
    if (f->cnt == ESP32S3_I2C_FIFO_LEN) {
        return false;
    }
    f->mem[f->waddr] = v;
    f->waddr = (f->waddr + 1) % ESP32S3_I2C_FIFO_LEN;
    f->cnt++;
    return true;
}

static bool fifo_pop(Esp32s3I2CFifo *f, uint8_t *v)
{
    if (f->cnt == 0) {
        return false;
    }
    *v = f->mem[f->raddr];
    f->raddr = (f->raddr + 1) % ESP32S3_I2C_FIFO_LEN;
    f->cnt--;
    return true;
}

/* Duration of one SCL period in ns, from CLK_CONF and the SCL low/high registers. */
static int64_t esp32s3_i2c_bit_ns(Esp32s3I2CState *s)
{
    uint32_t clk = s->regs[R_CLK_CONF];
    uint32_t src = FIELD_EX32(clk, CLK_CONF, SCLK_SEL) ?
                   ESP32S3_I2C_RC_FAST_HZ : ESP32S3_I2C_XTAL_HZ;
    uint32_t div_b = FIELD_EX32(clk, CLK_CONF, DIV_B);
    uint32_t div_a = div_b ? FIELD_EX32(clk, CLK_CONF, DIV_A) : 0;
    uint64_t div_scaled;
    uint64_t cycles;

    if (div_b == 0) {
        div_b = 1;
    }
    div_scaled = (uint64_t)(FIELD_EX32(clk, CLK_CONF, DIV_NUM) + 1) * div_b + div_a;
    cycles = (s->regs[R_SCL_LOW_PERIOD] & 0x1ff) + 1 +
             FIELD_EX32(s->regs[R_SCL_HIGH_PERIOD], SCL_HIGH_PERIOD, HIGH) +
             FIELD_EX32(s->regs[R_SCL_HIGH_PERIOD], SCL_HIGH_PERIOD, WAIT_HIGH);
    if (cycles < 4) {
        return ESP32S3_I2C_DEFAULT_BIT_NS;
    }
    return muldiv64(cycles * div_scaled, NANOSECONDS_PER_SECOND, src * div_b);
}

/* Release the bus (STOP condition on the QEMU bus) */
static void esp32s3_i2c_bus_release(Esp32s3I2CState *s)
{
    if (s->addressed) {
        i2c_end_transfer(s->bus);
    }
    s->started = false;
    s->expect_addr = false;
    s->addressed = false;
    s->reading = false;
}

/* Address byte after START/RESTART. Returns true if the slave ACKed. */
static bool esp32s3_i2c_send_addr(Esp32s3I2CState *s, uint8_t byte)
{
    uint8_t addr = byte >> 1;
    bool is_read = byte & 1;

    if (s->addressed && addr != s->cur_addr) {
        /* QEMU keeps the selected slave across a repeated start: drop it */
        i2c_end_transfer(s->bus);
        s->addressed = false;
    }
    if ((addr & 0x7c) == 0x78) {
        qemu_log_mask(LOG_UNIMP, "esp32s3.i2c: 10-bit addressing not supported\n");
    }
    s->cur_addr = addr;
    s->reading = is_read;
    if (i2c_start_transfer(s->bus, addr, is_read) != 0) {
        if (s->addressed) {
            /* Repeated start refused by the selected slave */
            i2c_end_transfer(s->bus);
        }
        s->addressed = false;
        return false;
    }
    s->addressed = true;
    return true;
}

/*
 * Execute the command list. Returns the bus time it takes in ns; interrupt
 * bits and command_done bits to publish are accumulated in pending_*.
 */
static int64_t esp32s3_i2c_execute(Esp32s3I2CState *s)
{
    int64_t bit_ns = esp32s3_i2c_bit_ns(s);
    int64_t t = 0;
    int i;

    for (i = 0; i < ESP32S3_I2C_CMD_NUM; i++) {
        uint32_t cmd = s->regs[R_COMD0 + i];
        unsigned op = FIELD_EX32(cmd, COMD0, OPCODE);
        unsigned n = FIELD_EX32(cmd, COMD0, BYTE_NUM);
        bool ack_en = FIELD_EX32(cmd, COMD0, ACK_EN);
        bool ack_exp = FIELD_EX32(cmd, COMD0, ACK_EXP);
        bool ack_val = FIELD_EX32(cmd, COMD0, ACK_VAL);
        unsigned j;

        switch (op) {
        case I2C_OP_RSTART:
            s->started = true;
            s->expect_addr = true;
            t += bit_ns;
            break;

        case I2C_OP_WRITE:
            for (j = 0; j < n; j++) {
                uint8_t byte = 0xff;
                bool nack;

                if (!fifo_pop(&s->tx, &byte)) {
                    s->pending_int |= R_INT_RAW_MST_TXFIFO_UDF_MASK;
                }
                t += 9 * bit_ns;
                if (s->expect_addr) {
                    s->expect_addr = false;
                    nack = !esp32s3_i2c_send_addr(s, byte);
                } else if (s->addressed && !s->reading) {
                    nack = i2c_send(s->bus, byte) != 0;
                } else {
                    if (!s->started) {
                        qemu_log_mask(LOG_GUEST_ERROR,
                                      "esp32s3.i2c: WRITE without START\n");
                    }
                    nack = true;
                }
                s->resp_nack = nack;
                if (ack_en && nack != ack_exp) {
                    /* Unexpected ACK level: the master aborts the transfer */
                    s->pending_int |= R_INT_RAW_NACK_MASK;
                    esp32s3_i2c_bus_release(s);
                    return t + bit_ns;
                }
            }
            break;

        case I2C_OP_READ:
            for (j = 0; j < n; j++) {
                uint8_t byte = 0xff;

                if (s->addressed && s->reading) {
                    byte = i2c_recv(s->bus);
                    if (ack_val && j == n - 1) {
                        i2c_nack(s->bus);
                    }
                } else {
                    qemu_log_mask(LOG_GUEST_ERROR,
                                  "esp32s3.i2c: READ without a slave addressed for read\n");
                }
                if (!fifo_push(&s->rx, byte)) {
                    s->pending_int |= R_INT_RAW_RXFIFO_OVF_MASK;
                }
                t += 9 * bit_ns;
            }
            break;

        case I2C_OP_STOP:
            esp32s3_i2c_bus_release(s);
            s->pending_done |= 1u << i;
            s->pending_int |= R_INT_RAW_TRANS_COMPLETE_MASK;
            return t + bit_ns;

        case I2C_OP_END:
            /* Pause with SCL held low; the bus stays allocated until the next start */
            s->pending_done |= 1u << i;
            s->pending_int |= R_INT_RAW_END_DETECT_MASK;
            return t;

        default:
            qemu_log_mask(LOG_GUEST_ERROR,
                          "esp32s3.i2c: COMD%d has invalid opcode %u\n", i, op);
            return t;
        }
        s->pending_done |= 1u << i;
    }
    qemu_log_mask(LOG_GUEST_ERROR,
                  "esp32s3.i2c: command list ran out without STOP or END\n");
    return t;
}

static void esp32s3_i2c_trans_start(Esp32s3I2CState *s)
{
    int64_t duration;

    if (!FIELD_EX32(s->regs[R_CTR], CTR, MS_MODE)) {
        qemu_log_mask(LOG_UNIMP, "esp32s3.i2c: slave mode not implemented\n");
        return;
    }
    if (FIELD_EX32(s->regs[R_FIFO_CONF], FIFO_CONF, NONFIFO_EN)) {
        qemu_log_mask(LOG_UNIMP, "esp32s3.i2c: non-FIFO (RAM) mode not implemented\n");
    }
    if (s->busy) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "esp32s3.i2c: trans_start while a transfer is running\n");
        return;
    }

    s->busy = true;
    s->pending_int = 0;
    s->pending_done = 0;
    duration = esp32s3_i2c_execute(s);
    timer_mod(s->done_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + MAX(duration, 1));
    s->int_raw |= R_INT_RAW_TRANS_START_MASK;
    esp32s3_i2c_update_irq(s);
}

static void esp32s3_i2c_done(void *opaque)
{
    Esp32s3I2CState *s = opaque;
    int i;

    s->busy = false;
    for (i = 0; i < ESP32S3_I2C_CMD_NUM; i++) {
        if (s->pending_done & (1u << i)) {
            s->regs[R_COMD0 + i] |= R_COMD0_DONE_MASK;
        }
    }
    s->int_raw |= s->pending_int;
    s->pending_int = 0;
    s->pending_done = 0;
    esp32s3_i2c_update_irq(s);
}

static void esp32s3_i2c_fsm_reset(Esp32s3I2CState *s)
{
    timer_del(s->done_timer);
    s->busy = false;
    s->pending_int = 0;
    s->pending_done = 0;
    esp32s3_i2c_bus_release(s);
}

static uint32_t esp32s3_i2c_sr(Esp32s3I2CState *s)
{
    uint32_t v = 0;

    v = FIELD_DP32(v, SR, RESP_REC, s->resp_nack);
    v = FIELD_DP32(v, SR, BUS_BUSY, s->busy);
    v = FIELD_DP32(v, SR, RXFIFO_CNT, s->rx.cnt);
    v = FIELD_DP32(v, SR, STRETCH_CAUSE, 3);
    v = FIELD_DP32(v, SR, TXFIFO_CNT, s->tx.cnt);
    return v;
}

static uint32_t esp32s3_i2c_read32(Esp32s3I2CState *s, hwaddr addr)
{
    uint32_t v = 0;
    uint8_t byte;

    switch (addr) {
    case A_SR:
        return esp32s3_i2c_sr(s);
    case A_FIFO_ST:
        v = FIELD_DP32(v, FIFO_ST, RXFIFO_RADDR, s->rx.raddr);
        v = FIELD_DP32(v, FIFO_ST, RXFIFO_WADDR, s->rx.waddr);
        v = FIELD_DP32(v, FIFO_ST, TXFIFO_RADDR, s->tx.raddr);
        v = FIELD_DP32(v, FIFO_ST, TXFIFO_WADDR, s->tx.waddr);
        return v;
    case A_DATA:
        if (!fifo_pop(&s->rx, &byte)) {
            qemu_log_mask(LOG_GUEST_ERROR, "esp32s3.i2c: RX FIFO underflow\n");
            s->int_raw |= R_INT_RAW_RXFIFO_UDF_MASK;
            esp32s3_i2c_update_irq(s);
            return 0;
        }
        return byte;
    case A_INT_RAW:
        return s->int_raw;
    case A_INT_CLR:
        return 0;
    case A_INT_STATUS:
        return s->int_raw & s->regs[R_INT_ENA];
    case A_TXFIFO_MEM ... A_TXFIFO_MEM + 4 * ESP32S3_I2C_FIFO_LEN - 1:
        return s->tx.mem[(addr - A_TXFIFO_MEM) / 4];
    case A_RXFIFO_MEM ... A_RXFIFO_MEM + 4 * ESP32S3_I2C_FIFO_LEN - 1:
        return s->rx.mem[(addr - A_RXFIFO_MEM) / 4];
    case A_SCL_LOW_PERIOD:
    case A_CTR:
    case A_TO:
    case A_SLAVE_ADDR:
    case A_FIFO_CONF:
    case A_INT_ENA:
    case A_SDA_HOLD ... A_SCL_HIGH_PERIOD:
    case A_SCL_START_HOLD ... A_SCL_STRETCH_CONF:
    case A_DATE:
        return s->regs[addr / 4];
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "esp32s3.i2c: read from unknown register 0x%" HWADDR_PRIx "\n",
                      addr);
        return 0;
    }
}

static void esp32s3_i2c_write32(Esp32s3I2CState *s, hwaddr addr, uint32_t v)
{
    switch (addr) {
    case A_CTR:
        /* trans_start, fsm_rst and conf_upgate are self-clearing triggers */
        s->regs[R_CTR] = v & 0x7fff & ~(R_CTR_TRANS_START_MASK | R_CTR_FSM_RST_MASK |
                                        R_CTR_CONF_UPGATE_MASK);
        if (v & R_CTR_FSM_RST_MASK) {
            esp32s3_i2c_fsm_reset(s);
        }
        if (v & R_CTR_TRANS_START_MASK) {
            esp32s3_i2c_trans_start(s);
        }
        break;
    case A_SR:
    case A_FIFO_ST:
    case A_INT_STATUS:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "esp32s3.i2c: write to read-only register 0x%" HWADDR_PRIx "\n",
                      addr);
        break;
    case A_FIFO_CONF:
        s->regs[R_FIFO_CONF] = v & 0x7fff;
        if (v & R_FIFO_CONF_RX_FIFO_RST_MASK) {
            fifo_reset(&s->rx);
        }
        if (v & R_FIFO_CONF_TX_FIFO_RST_MASK) {
            fifo_reset(&s->tx);
        }
        break;
    case A_DATA:
        if (FIELD_EX32(s->regs[R_FIFO_CONF], FIFO_CONF, TX_FIFO_RST)) {
            break;
        }
        if (!fifo_push(&s->tx, v)) {
            qemu_log_mask(LOG_GUEST_ERROR, "esp32s3.i2c: TX FIFO overflow\n");
            s->int_raw |= R_INT_RAW_TXFIFO_OVF_MASK;
            esp32s3_i2c_update_irq(s);
        }
        break;
    case A_INT_RAW:
    case A_INT_CLR:
        s->int_raw &= ~v;
        esp32s3_i2c_update_irq(s);
        break;
    case A_INT_ENA:
        s->regs[R_INT_ENA] = v & INT_MASK_ALL;
        esp32s3_i2c_update_irq(s);
        break;
    case A_SCL_LOW_PERIOD:
    case A_SDA_HOLD:
    case A_SDA_SAMPLE:
    case A_SCL_START_HOLD ... A_SCL_STOP_SETUP:
        s->regs[addr / 4] = v & 0x1ff;
        break;
    case A_SCL_HIGH_PERIOD:
        s->regs[addr / 4] = v & 0xffff;
        break;
    case A_TO:
        s->regs[addr / 4] = v & 0x3f;
        break;
    case A_SLAVE_ADDR:
        s->regs[addr / 4] = v & 0x80007fff;
        break;
    case A_FILTER_CFG:
        s->regs[addr / 4] = v & 0x3ff;
        break;
    case A_CLK_CONF:
        s->regs[addr / 4] = v & 0x3fffff;
        break;
    case A_COMD0 ... A_COMD7:
        s->regs[addr / 4] = v & (R_COMD0_DONE_MASK | 0x3fff);
        break;
    case A_SCL_ST_TIME_OUT:
    case A_SCL_MAIN_ST_TIME_OUT:
        s->regs[addr / 4] = v & 0x1f;
        break;
    case A_SCL_SP_CONF:
        /* Bus-clear SCL pulses complete instantly: scl_rst_slv_en self-clears */
        s->regs[addr / 4] = v & 0xff & ~R_SCL_SP_CONF_SCL_RST_SLV_EN_MASK;
        break;
    case A_SCL_STRETCH_CONF:
        s->regs[addr / 4] = v & 0x3fff & ~R_SCL_STRETCH_CONF_SLAVE_SCL_STRETCH_CLR_MASK;
        break;
    case A_DATE:
        s->regs[addr / 4] = v;
        break;
    case A_TXFIFO_MEM ... A_TXFIFO_MEM + 4 * ESP32S3_I2C_FIFO_LEN - 1:
        s->tx.mem[(addr - A_TXFIFO_MEM) / 4] = v;
        break;
    case A_RXFIFO_MEM ... A_RXFIFO_MEM + 4 * ESP32S3_I2C_FIFO_LEN - 1:
        qemu_log_mask(LOG_GUEST_ERROR, "esp32s3.i2c: write to RX FIFO RAM\n");
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "esp32s3.i2c: write to unknown register 0x%" HWADDR_PRIx "\n",
                      addr);
        break;
    }
}

/*
 * Narrow accesses (GCC may emit them for volatile bitfields) act on the
 * containing 32-bit register; writes merge with its stored value.
 */
static uint64_t esp32s3_i2c_read(void *opaque, hwaddr addr, unsigned size)
{
    unsigned shift = (addr & 3) * 8;

    return extract32(esp32s3_i2c_read32(opaque, addr & ~3), shift, size * 8);
}

static void esp32s3_i2c_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned size)
{
    Esp32s3I2CState *s = opaque;
    unsigned shift = (addr & 3) * 8;
    hwaddr base = addr & ~3;
    uint32_t v = value;

    if (size < 4) {
        v = deposit32(s->regs[base / 4], shift, size * 8, value);
    }
    esp32s3_i2c_write32(s, base, v);
}

static const MemoryRegionOps esp32s3_i2c_ops = {
    .read = esp32s3_i2c_read,
    .write = esp32s3_i2c_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static void esp32s3_i2c_reset_hold(Object *obj, ResetType type)
{
    Esp32s3I2CState *s = ESP32S3_I2C(obj);

    timer_del(s->done_timer);
    if (s->addressed) {
        i2c_end_transfer(s->bus);
    }
    memset(s->regs, 0, sizeof(s->regs));
    s->regs[R_CTR] = 0x20b;
    s->regs[R_TO] = 0x10;
    s->regs[R_FIFO_CONF] = 0x408b;
    s->regs[R_SCL_START_HOLD] = 8;
    s->regs[R_SCL_RSTART_SETUP] = 8;
    s->regs[R_SCL_STOP_HOLD] = 8;
    s->regs[R_SCL_STOP_SETUP] = 8;
    s->regs[R_FILTER_CFG] = 0x300;
    s->regs[R_CLK_CONF] = 0x200000;
    s->regs[R_SCL_ST_TIME_OUT] = 0x10;
    s->regs[R_SCL_MAIN_ST_TIME_OUT] = 0x10;
    s->regs[R_DATE] = 0x20070201;
    s->int_raw = 0;
    memset(&s->tx, 0, sizeof(s->tx));
    memset(&s->rx, 0, sizeof(s->rx));
    s->started = false;
    s->expect_addr = false;
    s->addressed = false;
    s->reading = false;
    s->cur_addr = 0;
    s->resp_nack = false;
    s->busy = false;
    s->pending_int = 0;
    s->pending_done = 0;
}

static void esp32s3_i2c_reset_exit(Object *obj, ResetType type)
{
    esp32s3_i2c_update_irq(ESP32S3_I2C(obj));
}

static void esp32s3_i2c_init(Object *obj)
{
    Esp32s3I2CState *s = ESP32S3_I2C(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &esp32s3_i2c_ops, s,
                          TYPE_ESP32S3_I2C, ESP32S3_I2C_MMIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
    s->bus = i2c_init_bus(DEVICE(s), "i2c");
    s->done_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, esp32s3_i2c_done, s);
}

static void esp32s3_i2c_finalize(Object *obj)
{
    Esp32s3I2CState *s = ESP32S3_I2C(obj);

    timer_free(s->done_timer);
}

static const VMStateDescription vmstate_esp32s3_i2c_fifo = {
    .name = "esp32s3.i2c/fifo",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(mem, Esp32s3I2CFifo, ESP32S3_I2C_FIFO_LEN),
        VMSTATE_UINT8(raddr, Esp32s3I2CFifo),
        VMSTATE_UINT8(waddr, Esp32s3I2CFifo),
        VMSTATE_UINT8(cnt, Esp32s3I2CFifo),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_esp32s3_i2c = {
    .name = TYPE_ESP32S3_I2C,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Esp32s3I2CState, ESP32S3_I2C_NREGS),
        VMSTATE_UINT32(int_raw, Esp32s3I2CState),
        VMSTATE_STRUCT(tx, Esp32s3I2CState, 1, vmstate_esp32s3_i2c_fifo, Esp32s3I2CFifo),
        VMSTATE_STRUCT(rx, Esp32s3I2CState, 1, vmstate_esp32s3_i2c_fifo, Esp32s3I2CFifo),
        VMSTATE_BOOL(started, Esp32s3I2CState),
        VMSTATE_BOOL(expect_addr, Esp32s3I2CState),
        VMSTATE_BOOL(addressed, Esp32s3I2CState),
        VMSTATE_BOOL(reading, Esp32s3I2CState),
        VMSTATE_UINT8(cur_addr, Esp32s3I2CState),
        VMSTATE_BOOL(resp_nack, Esp32s3I2CState),
        VMSTATE_BOOL(busy, Esp32s3I2CState),
        VMSTATE_UINT32(pending_int, Esp32s3I2CState),
        VMSTATE_UINT32(pending_done, Esp32s3I2CState),
        VMSTATE_TIMER_PTR(done_timer, Esp32s3I2CState),
        VMSTATE_END_OF_LIST()
    }
};

static void esp32s3_i2c_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = esp32s3_i2c_reset_hold;
    rc->phases.exit = esp32s3_i2c_reset_exit;
    dc->vmsd = &vmstate_esp32s3_i2c;
    dc->desc = "ESP32-S3 I2C controller";
}

static const TypeInfo esp32s3_i2c_info = {
    .name = TYPE_ESP32S3_I2C,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Esp32s3I2CState),
    .instance_init = esp32s3_i2c_init,
    .instance_finalize = esp32s3_i2c_finalize,
    .class_init = esp32s3_i2c_class_init,
};

static void esp32s3_i2c_register_types(void)
{
    type_register_static(&esp32s3_i2c_info);
}

type_init(esp32s3_i2c_register_types)
