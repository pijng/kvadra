/*
 * CO5300 driver: register-level GPSPI2 + GDMA after an ESP-IDF bring-up.
 *
 * ESP-IDF's spi_master runs the panel init and one transaction of each kind we need; the SPI2
 * register values it programs for them ("shapes") are recorded. The bus is then acquired
 * for good and every transfer is started from those shapes directly:
 *   - command:  instruction 0x02, address {0x00, CMD, 0x00}, 0..4 parameter bytes from W0;
 *   - pixels:   instruction 0x32, address 0x002C00 (RAMWR) / 0x003C00 (RAMWRC), DMA data on 4 lines;
 *   - read:     instruction 0x03 at <= 10 MHz, 3-wire, data back in W0.
 * Band jobs are queued; the GDMA "all data sent" (TOTAL_EOF) interrupt finishes a band, returns
 * its buffer and starts the next job right away, so the bus never waits for a task.
 *
 * The row window always runs to the bottom of the panel: a band right below the previous one
 * with the same columns continues the memory write (RAMWRC) without window commands.
 */
#include "co5300.h"

#include <assert.h>
#include <string.h>

#include "board.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/dma_types.h"
#include "hal/gdma_ll.h"
#include "hal/gpio_ll.h"
#include "hal/spi_ll.h"
#include "soc/gdma_channel.h"
#include "soc/gpio_struct.h"
#include "soc/interrupts.h"
#include "soc/spi_struct.h"
#include "soc/system_reg.h"

static const char *TAG = "co5300";

#define OP_WRITE_CMD        0x02
#define OP_WRITE_PIXELS     0x32
#define OP_READ_CMD         0x03

#define CMD_SLPOUT          0x11
#define CMD_DISPOFF         0x28
#define CMD_IDMOFF          0x38    /* idle mode: fewer colours, and on most DDICs a slower oscillator */
#define CMD_IDMON           0x39
#define CMD_DISPON          0x29
#define CMD_CASET           0x2A
#define CMD_PASET           0x2B
#define CMD_RAMWR           0x2C
#define CMD_RAMWRC          0x3C
#define CMD_RDDID           0x04
#define CMD_GSCAN           0x45
#define CMD_WRDISBV         0x51

#define MAX_BUFFERS         8
#define MAX_BAND_BYTES      32768       /* one SPI transaction (SPI_LL_DMA_MAX_BIT_LEN / 8) */
#define DESC_BYTES          4092        /* per DMA descriptor, word aligned */
#define MAX_DESCS           ((MAX_BAND_BYTES + DESC_BYTES - 1) / DESC_BYTES)

#define HW                  (&GPSPI2)

/* SPI2 registers of one kind of transfer, as programmed by spi_master */
typedef struct {
    uint32_t clock, ctrl, user, user1, user2, misc;
} shape_t;

enum { SHAPE_CMD, SHAPE_PIXELS, SHAPE_READ, SHAPE_COUNT };

typedef struct {
    uint16_t *buf;
    uint32_t bytes;
    bool window;                        /* send CASET/PASET and start a new memory write */
    uint8_t caset[4];
    uint8_t paset[4];
} job_t;

static DRAM_ATTR struct {
    shape_t shape[SHAPE_COUNT];
    dma_descriptor_t desc[MAX_DESCS];
    job_t jobs[MAX_BUFFERS];
    int head, count;                    /* queued jobs, not yet started */
    bool busy;                          /* a band is on the bus */
    int dma_ch;
    bool resync;                        /* a band was cut short: the next one re-sends its window */
    uint32_t underruns, underruns_total;  /* bands cut short (since the last take / since boot) */
    portMUX_TYPE mux;
    QueueHandle_t free_bufs;
    SemaphoreHandle_t idle;             /* given when the queue drains */
    uint32_t cs_mask;
    uint16_t *inflight;                 /* buffer of the band on the bus */
} s = { .mux = portMUX_INITIALIZER_UNLOCKED, .dma_ch = -1 };

static struct {
    bool inited;
    SemaphoreHandle_t lock;             /* task-level API */
    uint16_t *bufs[MAX_BUFFERS];
    int nbufs;
    int band_rows;
    int next_x, next_w, next_y;         /* where RAMWRC would continue; next_w = 0: unknown */
    spi_device_handle_t wr, rd;
    intr_handle_t intr;
    bool can_read;                      /* the panel answers reads (scan position, ID) */
} d;

/* ---- transfers from the recorded shapes (IRAM: also used by the ISR) ---- */

static inline void IRAM_ATTR cs_low(void)
{
    GPIO.out_w1tc = s.cs_mask;
}

static inline void IRAM_ATTR cs_high(void)
{
    GPIO.out_w1ts = s.cs_mask;
}

static void IRAM_ATTR load_shape(int kind, uint8_t cmd)
{
    const shape_t *sh = &s.shape[kind];
    spi_ll_clear_int_stat(HW);
    HW->clock.val = sh->clock;
    HW->ctrl.val = sh->ctrl;
    HW->user.val = sh->user;
    HW->user1.val = sh->user1;
    HW->user2.val = sh->user2;
    HW->misc.val = sh->misc;
    HW->addr = (uint32_t)cmd << 16;     /* 24-bit address {0, cmd, 0}, sent from bit 31 */
}

static void IRAM_ATTR run_and_wait(void)
{
    cs_low();
    spi_ll_apply_config(HW);
    spi_ll_user_start(HW);
    while (!spi_ll_usr_is_done(HW)) {
    }
    cs_high();
}

/* Command with 0..4 parameter bytes (~1 us at 80 MHz): waits for completion */
static void IRAM_ATTR send_cmd(uint8_t cmd, const uint8_t *params, int n)
{
    load_shape(SHAPE_CMD, cmd);
    spi_ll_dma_tx_enable(HW, false);
    HW->user.usr_mosi = n > 0;
    if (n) {
        uint32_t w = 0;
        memcpy(&w, params, n);
        HW->data_buf[0] = w;
        spi_ll_set_mosi_bitlen(HW, n * 8);
    }
    run_and_wait();
}

/* Pixels by DMA; completion arrives as the GDMA TOTAL_EOF interrupt */
static void IRAM_ATTR start_pixels(const uint16_t *buf, uint32_t bytes, uint8_t cmd)
{
    const uint8_t *p = (const uint8_t *)buf;
    int n = 0;
    for (uint32_t left = bytes; left; n++) {
        const uint32_t len = left > DESC_BYTES ? DESC_BYTES : left;
        s.desc[n].dw0.size = len;
        s.desc[n].dw0.length = len;
        s.desc[n].dw0.suc_eof = 0;
        s.desc[n].dw0.owner = DMA_DESCRIPTOR_BUFFER_OWNER_DMA;
        s.desc[n].buffer = (void *)p;
        s.desc[n].next = &s.desc[n + 1];
        p += len;
        left -= len;
    }
    s.desc[n - 1].dw0.suc_eof = 1;
    s.desc[n - 1].next = NULL;

    load_shape(SHAPE_PIXELS, cmd);
    HW->dma_int_clr.outfifo_empty_err = 1;
    spi_ll_set_mosi_bitlen(HW, bytes * 8);
    gdma_ll_tx_reset_channel(&GDMA, s.dma_ch);
    spi_ll_dma_tx_fifo_reset(HW);
    spi_ll_outfifo_empty_clr(HW);
    spi_ll_dma_tx_enable(HW, true);
    gdma_ll_tx_clear_interrupt_status(&GDMA, s.dma_ch, GDMA_LL_EVENT_TX_TOTAL_EOF);
    gdma_ll_tx_set_desc_addr(&GDMA, s.dma_ch, (uint32_t)s.desc);
    gdma_ll_tx_start(&GDMA, s.dma_ch);
    cs_low();
    spi_ll_apply_config(HW);
    spi_ll_user_start(HW);
}

/* Start the next queued job if the bus is free. Caller holds s.mux. */
static void IRAM_ATTR kick(void)
{
    if (s.busy || !s.count) {
        return;
    }
    const job_t *j = &s.jobs[s.head];
    s.head = (s.head + 1) % MAX_BUFFERS;
    s.count--;
    s.busy = true;
    s.inflight = j->buf;
    const bool window = j->window || s.resync;
    s.resync = false;
    if (window) {
        send_cmd(CMD_CASET, j->caset, 4);
        send_cmd(CMD_PASET, j->paset, 4);
    }
    start_pixels(j->buf, j->bytes, window ? CMD_RAMWR : CMD_RAMWRC);
}

static void IRAM_ATTR dma_isr(void *arg)
{
    (void)arg;
    const uint32_t st = gdma_ll_tx_get_interrupt_status(&GDMA, s.dma_ch, false);
    gdma_ll_tx_clear_interrupt_status(&GDMA, s.dma_ch, st);
    if (!(st & GDMA_LL_EVENT_TX_TOTAL_EOF)) {
        return;
    }
    BaseType_t woken = pdFALSE;
    portENTER_CRITICAL_ISR(&s.mux);
    /* All data is in the SPI FIFO: let the last bits out, then release CS */
    while (!spi_ll_usr_is_done(HW)) {
    }
    cs_high();
    if (HW->dma_int_raw.outfifo_empty_err) {
        /* The data all left the GDMA, but the SPI ran dry on the way: a damaged band */
        HW->dma_int_clr.outfifo_empty_err = 1;
        s.underruns++;
        s.underruns_total++;
        s.resync = true;
    }
    uint16_t *done = s.inflight;
    s.busy = false;
    if (s.count) {
        kick();
    }
    const bool drained = !s.busy;
    portEXIT_CRITICAL_ISR(&s.mux);
    xQueueSendFromISR(s.free_bufs, &done, &woken);
    if (drained) {
        xSemaphoreGiveFromISR(s.idle, &woken);
    }
    if (woken) {
        portYIELD_FROM_ISR();
    }
}

/*
 * A band the SPI cut short. When the GDMA cannot keep up (Wi-Fi traffic on the internal bus) the
 * SPI master stops with OUTFIFO_EMPTY_ERR; the GDMA then never reaches TOTAL_EOF and no interrupt
 * comes. The waiting task finishes such a band as the ISR would: the panel got part of it, so the
 * next band re-sends its window and the frame loop repaints the screen (co5300_take_underruns).
 */
static void recover_cut_band(void)
{
    uint16_t *done = NULL;
    bool drained = false;
    portENTER_CRITICAL(&s.mux);
    const bool cut = s.busy && !HW->cmd.usr && HW->dma_int_raw.outfifo_empty_err &&
                     !(gdma_ll_tx_get_interrupt_status(&GDMA, s.dma_ch, true) & GDMA_LL_EVENT_TX_TOTAL_EOF);
    if (cut) {
        HW->dma_int_clr.outfifo_empty_err = 1;
        gdma_ll_tx_reset_channel(&GDMA, s.dma_ch);
        cs_high();
        s.underruns++;
        s.underruns_total++;
        s.resync = true;
        done = s.inflight;
        s.busy = false;
        if (s.count) {
            kick();
        }
        drained = !s.busy;
    }
    portEXIT_CRITICAL(&s.mux);
    if (done) {
        xQueueSend(s.free_bufs, &done, 0);
        if (drained) {
            xSemaphoreGive(s.idle);
        }
    }
}

/* Waiting this long for a band (< 1 ms on the bus) is a bug: log what the hardware does */
static void log_stall(void)
{
    ESP_LOGE(TAG, "band stuck: busy %d queued %d | spi cmd %08lx dma_int_raw %08lx | gdma ch%d raw %08lx link %08lx "
             "state %08lx", s.busy, s.count, (unsigned long)HW->cmd.val, (unsigned long)HW->dma_int_raw.val, s.dma_ch,
             (unsigned long)GDMA.channel[s.dma_ch].out.int_raw.val, (unsigned long)GDMA.channel[s.dma_ch].out.link.val,
             (unsigned long)GDMA.channel[s.dma_ch].out.state.val);
}

/* ---- public API ---- */

int co5300_band_rows(void)
{
    return d.band_rows;
}

uint16_t *co5300_band_acquire(void)
{
    uint16_t *buf;
    for (int waited_ms = 0; xQueueReceive(s.free_bufs, &buf, pdMS_TO_TICKS(2)) != pdTRUE; waited_ms += 2) {
        recover_cut_band();
        if (waited_ms % 2000 == 1000) {
            log_stall();
        }
    }
    return buf;
}

uint32_t co5300_take_underruns(uint32_t *total)
{
    portENTER_CRITICAL(&s.mux);
    const uint32_t n = s.underruns;
    s.underruns = 0;
    if (total) {
        *total = s.underruns_total;
    }
    portEXIT_CRITICAL(&s.mux);
    return n;
}

void co5300_band_release(uint16_t *buf)
{
    xQueueSend(s.free_bufs, &buf, 0);
}

void co5300_band_submit(uint16_t *buf, int x, int y, int w, int h)
{
    assert(d.inited);
    assert(((x | y | w | h) & 1) == 0);
    assert(x >= 0 && y >= 0 && w > 0 && h > 0);
    assert(x + w <= CO5300_WIDTH && y + h <= CO5300_HEIGHT);
    assert((size_t)w * (size_t)h <= (size_t)d.band_rows * CO5300_WIDTH);

    /* The window is kept for every band: after a cut band the next one must re-send it */
    const int x2 = x + w - 1, y2 = CO5300_HEIGHT - 1;
    job_t j = {
        .buf = buf,
        .bytes = (uint32_t)w * (uint32_t)h * 2,
        .caset = { x >> 8, x & 0xFF, x2 >> 8, x2 & 0xFF },
        .paset = { y >> 8, y & 0xFF, y2 >> 8, y2 & 0xFF },
    };
    xSemaphoreTake(d.lock, portMAX_DELAY);
    j.window = x != d.next_x || w != d.next_w || y != d.next_y;
    d.next_x = x;
    d.next_w = w;
    d.next_y = y + h;

    portENTER_CRITICAL(&s.mux);
    s.jobs[(s.head + s.count) % MAX_BUFFERS] = j;
    s.count++;
    if (!s.busy) {
        kick();
    }
    portEXIT_CRITICAL(&s.mux);
    xSemaphoreGive(d.lock);
}

/* Caller holds d.lock */
static void wait_idle_locked(void)
{
    int waited_ms = 0;
    for (;;) {
        portENTER_CRITICAL(&s.mux);
        const bool idle = !s.busy && !s.count;
        portEXIT_CRITICAL(&s.mux);
        if (idle) {
            return;
        }
        if (xSemaphoreTake(s.idle, pdMS_TO_TICKS(2)) != pdTRUE) {
            recover_cut_band();
            if (waited_ms % 2000 == 1000) {
                log_stall();
            }
            waited_ms += 2;
        }
    }
}

void co5300_wait_idle(void)
{
    xSemaphoreTake(d.lock, portMAX_DELAY);
    wait_idle_locked();
    xSemaphoreGive(d.lock);
}

/* A command between frames: ends the memory write, so the next band sets its window */
static void cmd_idle(uint8_t cmd, const uint8_t *params, int n)
{
    xSemaphoreTake(d.lock, portMAX_DELAY);
    wait_idle_locked();
    portENTER_CRITICAL(&s.mux);
    send_cmd(cmd, params, n);
    portEXIT_CRITICAL(&s.mux);
    d.next_w = 0;
    xSemaphoreGive(d.lock);
}

static esp_err_t read_cmd(uint8_t cmd, uint8_t *out, int n)
{
    assert(n > 0 && n <= 4);
    if (!d.inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!d.can_read) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    xSemaphoreTake(d.lock, portMAX_DELAY);
    wait_idle_locked();
    portENTER_CRITICAL(&s.mux);
    load_shape(SHAPE_READ, cmd);
    spi_ll_dma_rx_enable(HW, false);
    spi_ll_set_miso_bitlen(HW, n * 8);
    run_and_wait();
    const uint32_t w = HW->data_buf[0];
    portEXIT_CRITICAL(&s.mux);
    memcpy(out, &w, n);
    d.next_w = 0;
    xSemaphoreGive(d.lock);
    return ESP_OK;
}

esp_err_t co5300_read_scanline(uint16_t *line)
{
    uint8_t b[2];
    const esp_err_t err = read_cmd(CMD_GSCAN, b, sizeof(b));
    if (err == ESP_OK) {
        *line = (uint16_t)((b[0] << 8) | b[1]);
    }
    return err;
}

esp_err_t co5300_read_id(uint8_t id[3])
{
    return read_cmd(CMD_RDDID, id, 3);
}

void co5300_set_brightness(uint8_t level)
{
    assert(d.inited);
    cmd_idle(CMD_WRDISBV, &level, 1);
}

void co5300_set_idle(bool on)
{
    assert(d.inited);
    cmd_idle(on ? CMD_IDMON : CMD_IDMOFF, NULL, 0);
}

void co5300_set_power(bool on)
{
    assert(d.inited);
    cmd_idle(on ? CMD_DISPON : CMD_DISPOFF, NULL, 0);
}

/* ---- bring-up through spi_master ---- */

typedef struct {
    uint8_t cmd;
    uint8_t n;
    uint8_t params[4];
    uint16_t delay_ms;
} init_cmd_t;

/* Vendor BSP sequence. The 0x51 entry takes the configured brightness. */
static const init_cmd_t s_init_seq[] = {
    { CMD_SLPOUT, 0, { 0 }, 600 },
    { 0xFE, 1, { 0x20 }, 0 },
    { 0x19, 1, { 0x10 }, 0 },
    { 0x1C, 1, { 0xA0 }, 0 },
    { 0xFE, 1, { 0x00 }, 0 },
    { 0xC4, 1, { 0x80 }, 0 },
    { 0x3A, 1, { 0x55 }, 0 },
    { 0x35, 1, { 0x00 }, 0 },
    { 0x53, 1, { 0x20 }, 0 },
    { CMD_WRDISBV, 1, { 0xFF }, 0 },
    { 0x63, 1, { 0xFF }, 0 },
    { CMD_CASET, 4, { 0x00, 0x00, 0x01, 0xDF }, 0 },
    { CMD_PASET, 4, { 0x00, 0x00, 0x01, 0xDF }, 0 },
    /* The board is mounted on its right side; with MADCTL 0x00 the panel scans the picture
     * top to bottom, so the bands go out in scan order (docs/BRINGUP.md). */
    { 0x36, 1, { 0x00 }, 0 },
    { CMD_DISPON, 0, { 0 }, 600 },
};

static void IRAM_ATTR cb_cs_low(spi_transaction_t *t)
{
    (void)t;
    cs_low();
}

static void IRAM_ATTR cb_cs_high(spi_transaction_t *t)
{
    (void)t;
    cs_high();
}

/* Run one spi_master transaction; with record >= 0, keep the SPI2 registers it used */
static void idf_tx(spi_device_handle_t dev, spi_transaction_t *t, int record)
{
    ESP_ERROR_CHECK(spi_device_polling_start(dev, t, portMAX_DELAY));
    if (record >= 0) {
        s.shape[record] = (shape_t){ HW->clock.val, HW->ctrl.val, HW->user.val,
                                     HW->user1.val, HW->user2.val, HW->misc.val };
    }
    ESP_ERROR_CHECK(spi_device_polling_end(dev, portMAX_DELAY));
}

static void idf_cmd(uint8_t cmd, const uint8_t *params, int n, int record)
{
    spi_transaction_t t = { .cmd = OP_WRITE_CMD, .addr = (uint32_t)cmd << 8, .length = n * 8 };
    if (n) {
        t.flags = SPI_TRANS_USE_TXDATA;
        memcpy(t.tx_data, params, n);
    }
    idf_tx(d.wr, &t, record);
}

static void panel_reset(void)
{
    gpio_set_level(BOARD_LCD_RESET, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(BOARD_LCD_RESET, 0);
    vTaskDelay(pdMS_TO_TICKS(120));
    gpio_set_level(BOARD_LCD_RESET, 1);
    vTaskDelay(pdMS_TO_TICKS(120));
}

esp_err_t co5300_init(const co5300_config_t *cfg)
{
    ESP_RETURN_ON_FALSE(cfg && !d.inited, ESP_ERR_INVALID_STATE, TAG, "bad config or already initialised");

    const uint32_t bus_hz = cfg->bus_hz ? cfg->bus_hz : 80 * 1000 * 1000;
    const uint32_t read_hz = cfg->read_hz ? cfg->read_hz : 10 * 1000 * 1000;
    d.band_rows = cfg->band_rows ? cfg->band_rows : 16;
    d.nbufs = cfg->buffers ? cfg->buffers : 3;
    const size_t band_bytes = (size_t)d.band_rows * CO5300_WIDTH * 2;
    ESP_RETURN_ON_FALSE(read_hz <= 10 * 1000 * 1000, ESP_ERR_INVALID_ARG, TAG, "read clock > 10 MHz");
    ESP_RETURN_ON_FALSE(d.band_rows > 0 && (d.band_rows & 1) == 0 && band_bytes <= MAX_BAND_BYTES,
                        ESP_ERR_INVALID_ARG, TAG, "band_rows must be even and fit %d bytes", MAX_BAND_BYTES);
    ESP_RETURN_ON_FALSE(d.nbufs > 0 && d.nbufs <= MAX_BUFFERS, ESP_ERR_INVALID_ARG, TAG, "buffers must be 1..%d",
                        MAX_BUFFERS);

    s.cs_mask = 1u << BOARD_LCD_CS;
    const gpio_config_t out = {
        .pin_bit_mask = (1ULL << BOARD_LCD_CS) | (1ULL << BOARD_LCD_RESET),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_set_level(BOARD_LCD_CS, 1);
    gpio_set_level(BOARD_LCD_RESET, 1);
    ESP_RETURN_ON_ERROR(gpio_config(&out), TAG, "gpio");
    gpio_set_level(BOARD_LCD_CS, 1);

    const spi_bus_config_t bus = {
        .data0_io_num = BOARD_LCD_SIO0,
        .data1_io_num = BOARD_LCD_SIO1,
        .sclk_io_num = BOARD_LCD_SCLK,
        .data2_io_num = BOARD_LCD_SIO2,
        .data3_io_num = BOARD_LCD_SIO3,
        .data4_io_num = -1,
        .data5_io_num = -1,
        .data6_io_num = -1,
        .data7_io_num = -1,
        .max_transfer_sz = (int)band_bytes,
        .flags = SPICOMMON_BUSFLAG_MASTER | SPICOMMON_BUSFLAG_QUAD,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(BOARD_LCD_SPI_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "spi bus");

    /* CS is shared by both devices and driven by hand */
    const spi_device_interface_config_t wr = {
        .command_bits = 8,
        .address_bits = 24,
        .clock_speed_hz = (int)bus_hz,
        .spics_io_num = -1,
        .flags = SPI_DEVICE_HALFDUPLEX,
        .queue_size = 1,
        .pre_cb = cb_cs_low,
        .post_cb = cb_cs_high,
    };
    ESP_RETURN_ON_ERROR(spi_bus_add_device(BOARD_LCD_SPI_HOST, &wr, &d.wr), TAG, "write device");
    const spi_device_interface_config_t rd = {
        .command_bits = 8,
        .address_bits = 24,
        .clock_speed_hz = (int)read_hz,
        .spics_io_num = -1,
        .flags = SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_3WIRE,
        .queue_size = 1,
        .pre_cb = cb_cs_low,
        .post_cb = cb_cs_high,
    };
    ESP_RETURN_ON_ERROR(spi_bus_add_device(BOARD_LCD_SPI_HOST, &rd, &d.rd), TAG, "read device");

    for (int i = 0; i < d.nbufs; i++) {
        d.bufs[i] = heap_caps_aligned_alloc(4, band_bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        ESP_RETURN_ON_FALSE(d.bufs[i], ESP_ERR_NO_MEM, TAG, "band buffer %d", i);
        memset(d.bufs[i], 0, band_bytes);
    }

    panel_reset();
    for (size_t i = 0; i < sizeof(s_init_seq) / sizeof(s_init_seq[0]); i++) {
        const init_cmd_t *c = &s_init_seq[i];
        const uint8_t *p = c->cmd == CMD_WRDISBV ? &cfg->brightness : c->params;
        /* The 4-byte window commands double as the recording of the command shape */
        idf_cmd(c->cmd, p, c->n, c->n == 4 ? SHAPE_CMD : -1);
        if (c->delay_ms) {
            vTaskDelay(pdMS_TO_TICKS(c->delay_ms));
        }
    }

    /* Record the pixel shape with a black first band, and the read shape with an ID read */
    spi_transaction_t px = {
        .cmd = OP_WRITE_PIXELS, .addr = (uint32_t)CMD_RAMWR << 8,
        .flags = SPI_TRANS_MODE_QIO, .tx_buffer = d.bufs[0], .length = band_bytes * 8,
    };
    idf_tx(d.wr, &px, SHAPE_PIXELS);
    spi_transaction_t rdt = {
        .cmd = OP_READ_CMD, .addr = (uint32_t)CMD_RDDID << 8, .flags = SPI_TRANS_USE_RXDATA, .rxlength = 8,
    };
    idf_tx(d.rd, &rdt, SHAPE_READ);

    /* Can the panel answer reads? On the Waveshare 2.16 board it cannot: the panel never drives
     * SIO0, and with the pull-up a read is the tail of our own address bits rising to 0xFF
     * (e.g. 07 FF FF). A panel that answers returns its ID (04h) with no 0xFF / 0x00 run. */
    gpio_pullup_en(BOARD_LCD_SIO0);
    spi_transaction_t id = {
        .cmd = OP_READ_CMD, .addr = (uint32_t)CMD_RDDID << 8, .flags = SPI_TRANS_USE_RXDATA, .rxlength = 24,
    };
    spi_device_polling_transmit(d.rd, &id);
    const bool floating = id.rx_data[1] == 0xFF && id.rx_data[2] == 0xFF;
    const bool grounded = !id.rx_data[0] && !id.rx_data[1] && !id.rx_data[2];
    d.can_read = !floating && !grounded;
    if (!d.can_read) {
        ESP_LOGW(TAG, "the panel does not answer reads (ID reads %02x %02x %02x): no scan position", id.rx_data[0],
                 id.rx_data[1], id.rx_data[2]);
    }

    /* The bus is ours from now on: spi_master never touches SPI2 again */
    ESP_RETURN_ON_ERROR(spi_device_acquire_bus(d.wr, portMAX_DELAY), TAG, "acquire bus");
    spi_ll_disable_int(HW);

    /* The GDMA channel spi_bus_initialize connected to SPI2, and its TX interrupt for us */
    for (int ch = 0; ch < SOC_GDMA_PAIRS_PER_GROUP; ch++) {
        if (GDMA.channel[ch].out.peri_sel.sel == SOC_GDMA_TRIG_PERIPH_SPI2) {
            s.dma_ch = ch;
        }
    }
    ESP_RETURN_ON_FALSE(s.dma_ch >= 0, ESP_ERR_NOT_FOUND, TAG, "no GDMA channel on SPI2");
    s.free_bufs = xQueueCreate(d.nbufs, sizeof(uint16_t *));
    s.idle = xSemaphoreCreateBinary();
    d.lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s.free_bufs && s.idle && d.lock, ESP_ERR_NO_MEM, TAG, "rtos objects");
    for (int i = 0; i < d.nbufs; i++) {
        xQueueSend(s.free_bufs, &d.bufs[i], 0);
    }
    /* A TOTAL_EOF left over from spi_master's own transfers must not look like a finished band */
    gdma_ll_tx_clear_interrupt_status(&GDMA, s.dma_ch, UINT32_MAX);
    /* Highest GDMA priority: the display must win the bus over other DMA users (fewer cut bands) */
    gdma_ll_tx_set_priority(&GDMA, s.dma_ch, 9);
    ESP_RETURN_ON_ERROR(esp_intr_alloc(ETS_DMA_OUT_CH0_INTR_SOURCE + s.dma_ch, ESP_INTR_FLAG_IRAM, dma_isr, NULL,
                                       &d.intr), TAG, "dma interrupt");
    gdma_ll_tx_enable_interrupt(&GDMA, s.dma_ch, GDMA_LL_EVENT_TX_TOTAL_EOF, true);

    d.next_w = 0;
    d.inited = true;
    ESP_LOGI(TAG, "ready: %lu Hz write, %lu Hz read, %d x %d-row bands, GDMA ch %d", (unsigned long)bus_hz,
             (unsigned long)read_hz, d.nbufs, d.band_rows, s.dma_ch);
    return ESP_OK;
}

void co5300_set_madctl(uint8_t value)
{
    assert(d.inited);
    cmd_idle(0x36, &value, 1);
}
