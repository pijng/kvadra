/*
 * Microphone capture: ES7210 ADC on the shared I2C bus + I2S0 RX in standard (Philips) mode.
 *
 * The bus runs at 16 kHz, stereo, 16-bit, with the ESP32-S3 as I2S master and the ES7210 as
 * slave; MCLK = 256 * fs = 4.096 MHz. Only MIC1 is enabled and audio_read() selects its slot,
 * returning mono int16. MCLK/BCLK/WS are physically shared with the ES8311 DAC, so this service
 * owns the whole I2S port while it runs; the ES8311 is left untouched (it is a slave by default).
 *
 * Threading: one reader task may call audio_read() while another task calls audio_start() and
 * audio_stop(). A mutex serialises reads against teardown, so audio_stop() waits for the current
 * audio_read() call to return (bounded by its timeout when it asks for one 10 ms block).
 * audio_running() is safe from any task and does not take the mutex. audio_start()/audio_stop()
 * themselves must not be called from the reader task while it is inside audio_read().
 */
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "board.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "os_internal.h"

#define AUDIO_SAMPLE_RATE       16000
#define AUDIO_DMA_DESC          3       /* 30 ms of DMA */
#define AUDIO_DMA_FRAMES        160     /* 10 ms per descriptor */
#define AUDIO_BLOCK_FRAMES      160     /* read granularity of audio_read() */
#define AUDIO_I2C_TIMEOUT_MS    50
#define AUDIO_START_TIMEOUT_MS  30      /* ES7210 needs ~10-20 ms to produce valid data */

/* ES7210 SDOUT1 carries ADC1 in the left slot and ADC2 in the right slot (Philips I2S).
 * MIC1 is left; if a board revision puts MIC1 on the right, change this to 1. */
#define AUDIO_MIC_SLOT          0

#define ES7210_REG_RESET        0x00
#define ES7210_REG_CLOCK_OFF    0x01
#define ES7210_REG_MAINCLK      0x02
#define ES7210_REG_LRCK_H       0x04
#define ES7210_REG_LRCK_L       0x05
#define ES7210_REG_POWER_DOWN  0x06
#define ES7210_REG_OSR          0x07
#define ES7210_REG_STATE0       0x09
#define ES7210_REG_STATE1       0x0A
#define ES7210_REG_SDP1         0x11
#define ES7210_REG_SDP2         0x12
#define ES7210_REG_CHIP_ID1     0x3D
#define ES7210_REG_ANALOG       0x40
#define ES7210_REG_BIAS12       0x41
#define ES7210_REG_BIAS34       0x42
#define ES7210_REG_GAIN1        0x43
#define ES7210_REG_GAIN2        0x44
#define ES7210_REG_GAIN3        0x45
#define ES7210_REG_GAIN4        0x46
#define ES7210_REG_POWER1       0x47
#define ES7210_REG_POWER2       0x48
#define ES7210_REG_POWER3       0x49
#define ES7210_REG_POWER4       0x4A
#define ES7210_REG_POWER12      0x4B
#define ES7210_REG_POWER34      0x4C

#define ES7210_GAIN_24DB        8       /* gain field 0..14 = 0..37.5 dB */

static const char *TAG = "os.audio";

static i2c_master_dev_handle_t s_es7210;
static i2s_chan_handle_t s_rx;
static atomic_bool s_running;

/* Static mutex: audio_read() runs on the voice task while start/stop run on theirs. */
static StaticSemaphore_t s_lock_buf;
static SemaphoreHandle_t s_lock;
static portMUX_TYPE s_lock_mux = portMUX_INITIALIZER_UNLOCKED;

static SemaphoreHandle_t lock_get(void)
{
    portENTER_CRITICAL(&s_lock_mux);
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
    }
    portEXIT_CRITICAL(&s_lock_mux);
    return s_lock;
}

static esp_err_t es_write(uint8_t reg, uint8_t val)
{
    const uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_es7210, buf, sizeof(buf), AUDIO_I2C_TIMEOUT_MS);
}

static esp_err_t es_read(uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(s_es7210, &reg, 1, val, 1, AUDIO_I2C_TIMEOUT_MS);
}

/* Register sequence from the Waveshare demo (examples/arduino/06_ES7210/es7210.cpp,
 * es7210_adc_init + es7210_config_sample + es7210_mic_select + es7210_start), reduced to MIC1:
 * 16 kHz from a 4.096 MHz MCLK, standard I2S, 16-bit, 24 dB. */
static esp_err_t es7210_init(void)
{
    static const uint8_t seq[][2] = {
        { ES7210_REG_RESET,      0xFF },    /* reset */
        { ES7210_REG_RESET,      0x41 },    /* release reset */
        { ES7210_REG_CLOCK_OFF,  0x1F },    /* all ADC clocks off */
        { ES7210_REG_STATE0,     0x30 },    /* chip state cycle */
        { ES7210_REG_STATE1,     0x30 },    /* power-on state cycle */
        { ES7210_REG_ANALOG,     0xC3 },    /* analog power, VDDA 3.3 V */
        { ES7210_REG_BIAS12,     0x70 },    /* MIC1/2 bias 2.87 V */
        { ES7210_REG_BIAS34,     0x70 },    /* MIC3/4 bias 2.87 V */
        { ES7210_REG_OSR,        0x20 },    /* OSR */
        { ES7210_REG_MAINCLK,    0xC1 },    /* adc_div=1, doubler=1, dll=1 */
        { ES7210_REG_LRCK_H,     0x01 },    /* 4.096 MHz / 16 kHz */
        { ES7210_REG_LRCK_L,     0x00 },
        { ES7210_REG_SDP1,       0x60 },    /* 16-bit, I2S (Philips) */
        { ES7210_REG_SDP2,       0x00 },    /* SDOUT1 = ADC1/2 */
    };
    for (size_t i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
        ESP_RETURN_ON_ERROR(es_write(seq[i][0], seq[i][1]), TAG, "init reg 0x%02x", seq[i][0]);
    }

    /* MIC1 only: clear the PGA enables, power both pairs down, enable the shared ADC1/2 clock,
     * bring the MIC1/2 analog block up, then enable MIC1 at 24 dB (bit 4 = PGA enable). */
    ESP_RETURN_ON_ERROR(es_write(ES7210_REG_GAIN1, 0x00), TAG, "mic1 off");
    ESP_RETURN_ON_ERROR(es_write(ES7210_REG_GAIN2, 0x00), TAG, "mic2 off");
    ESP_RETURN_ON_ERROR(es_write(ES7210_REG_GAIN3, 0x00), TAG, "mic3 off");
    ESP_RETURN_ON_ERROR(es_write(ES7210_REG_GAIN4, 0x00), TAG, "mic4 off");
    ESP_RETURN_ON_ERROR(es_write(ES7210_REG_POWER12, 0xFF), TAG, "power12 off");
    ESP_RETURN_ON_ERROR(es_write(ES7210_REG_POWER34, 0xFF), TAG, "power34 off");
    uint8_t clock_off = 0;
    ESP_RETURN_ON_ERROR(es_read(ES7210_REG_CLOCK_OFF, &clock_off), TAG, "read clock off");
    clock_off &= (uint8_t)~0x0B;        /* ADC1/2 clock on (bits 0, 1, 3) */
    ESP_RETURN_ON_ERROR(es_write(ES7210_REG_CLOCK_OFF, clock_off), TAG, "clock on");
    ESP_RETURN_ON_ERROR(es_write(ES7210_REG_POWER12, 0x00), TAG, "power12 on");
    ESP_RETURN_ON_ERROR(es_write(ES7210_REG_GAIN1, (uint8_t)(0x10 | ES7210_GAIN_24DB)),
                        TAG, "mic1 on");

    /* Start: power-down off, all four channel power switches on. */
    ESP_RETURN_ON_ERROR(es_write(ES7210_REG_POWER_DOWN, 0x00), TAG, "power down off");
    ESP_RETURN_ON_ERROR(es_write(ES7210_REG_POWER1, 0x00), TAG, "power1 on");
    ESP_RETURN_ON_ERROR(es_write(ES7210_REG_POWER2, 0x00), TAG, "power2 on");
    ESP_RETURN_ON_ERROR(es_write(ES7210_REG_POWER3, 0x00), TAG, "power3 on");
    ESP_RETURN_ON_ERROR(es_write(ES7210_REG_POWER4, 0x00), TAG, "power4 on");
    return ESP_OK;
}

/* es7210_stop() from the demo: mute/power down the analog blocks and the ADC, best effort. */
static void es7210_power_down(void)
{
    if (!s_es7210) {
        return;
    }
    static const uint8_t regs[] = {
        ES7210_REG_POWER1, ES7210_REG_POWER2, ES7210_REG_POWER3, ES7210_REG_POWER4,
        ES7210_REG_POWER12, ES7210_REG_POWER34,
    };
    for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
        (void)es_write(regs[i], 0xFF);
    }
    (void)es_write(ES7210_REG_CLOCK_OFF, 0x7F);
    (void)es_write(ES7210_REG_POWER_DOWN, 0x07);
}

static void i2s_stop(void)
{
    if (!s_rx) {
        return;
    }
    (void)i2s_channel_disable(s_rx);
    (void)i2s_del_channel(s_rx);
    s_rx = NULL;
}

static bool read_mono(int16_t *out, size_t n, uint32_t timeout_ms)
{
    int16_t raw[AUDIO_BLOCK_FRAMES * 2];
    size_t done = 0;
    while (done < n && s_rx) {
        size_t frames = n - done;
        if (frames > AUDIO_BLOCK_FRAMES) {
            frames = AUDIO_BLOCK_FRAMES;
        }
        size_t bytes = 0;
        const size_t want = frames * 2 * sizeof(int16_t);
        const esp_err_t err = i2s_channel_read(s_rx, raw, want, &bytes, timeout_ms);
        if (err != ESP_OK || bytes != want) {
            return false;
        }
        for (size_t i = 0; i < frames; i++) {
            out[done + i] = raw[2 * i + AUDIO_MIC_SLOT];
        }
        done += frames;
    }
    return done == n;
}

esp_err_t audio_start(void)
{
    SemaphoreHandle_t lock = lock_get();
    if (!lock) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    if (atomic_load(&s_running)) {
        xSemaphoreGive(lock);
        return ESP_OK;      /* already running */
    }

    esp_err_t err = ESP_OK;
    if (!board_i2c_bus()) {
        ESP_LOGE(TAG, "no I2C bus");
        err = ESP_ERR_INVALID_STATE;
        goto out;
    }

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BOARD_I2C_ADDR_ES7210,
        .scl_speed_hz = BOARD_I2C_HZ,
    };
    err = i2c_master_bus_add_device(board_i2c_bus(), &dev_cfg, &s_es7210);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ES7210 add device: %s", esp_err_to_name(err));
        s_es7210 = NULL;
        goto out;
    }

    err = es7210_init();
    if (err != ESP_OK) {
        es7210_power_down();
        i2c_master_bus_rm_device(s_es7210);
        s_es7210 = NULL;
        goto out;
    }

    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.dma_desc_num = AUDIO_DMA_DESC;
    chan.dma_frame_num = AUDIO_DMA_FRAMES;
    err = i2s_new_channel(&chan, NULL, &s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S channel: %s", esp_err_to_name(err));
        s_rx = NULL;
        goto fail_es;
    }

    const i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BOARD_I2S_MCLK,
            .bclk = BOARD_I2S_SCLK,
            .ws = BOARD_I2S_LRCK,
            .dout = I2S_GPIO_UNUSED,
            .din = BOARD_I2S_ASDOUT,
        },
    };
    err = i2s_channel_init_std_mode(s_rx, &std);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S std init: %s", esp_err_to_name(err));
        goto fail_i2s;
    }
    err = i2s_channel_enable(s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S enable: %s", esp_err_to_name(err));
        goto fail_i2s;
    }

    uint8_t id[2] = { 0, 0 };
    const uint8_t id_reg = ES7210_REG_CHIP_ID1;
    const esp_err_t id_err = i2c_master_transmit_receive(s_es7210, &id_reg, 1, id, sizeof(id),
                                                         AUDIO_I2C_TIMEOUT_MS);
    atomic_store(&s_running, true);
    if (id_err == ESP_OK) {
        ESP_LOGI(TAG, "ES7210 id 0x%02x%02x, 16 kHz mono MIC1 %d dB, DMA %d B",
                 id[0], id[1], 24, AUDIO_DMA_DESC * AUDIO_DMA_FRAMES * 2 * 2);
    } else {
        ESP_LOGI(TAG, "ES7210 id read failed, 16 kHz mono MIC1 %d dB, DMA %d B",
                 24, AUDIO_DMA_DESC * AUDIO_DMA_FRAMES * 2 * 2);
    }

    /* ES7210 emits garbage for ~10-20 ms after the clocks start: drop the first three blocks. */
    int16_t junk[AUDIO_BLOCK_FRAMES * 2];
    for (int i = 0; i < 3; i++) {
        size_t bytes = 0;
        if (i2s_channel_read(s_rx, junk, sizeof(junk), &bytes, AUDIO_START_TIMEOUT_MS) != ESP_OK) {
            ESP_LOGW(TAG, "no data from ES7210 at start");
            break;
        }
    }
    xSemaphoreGive(lock);
    return ESP_OK;

fail_i2s:
    i2s_stop();
fail_es:
    es7210_power_down();
    i2c_master_bus_rm_device(s_es7210);
    s_es7210 = NULL;
out:
    xSemaphoreGive(lock);
    return err;
}

void audio_stop(void)
{
    SemaphoreHandle_t lock = lock_get();
    if (!lock) {
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    if (!atomic_load(&s_running) && !s_rx && !s_es7210) {
        xSemaphoreGive(lock);
        return;             /* already stopped */
    }
    atomic_store(&s_running, false);
    es7210_power_down();
    i2s_stop();
    if (s_es7210) {
        (void)i2c_master_bus_rm_device(s_es7210);
        s_es7210 = NULL;
    }
    xSemaphoreGive(lock);
}

bool audio_running(void)
{
    return atomic_load(&s_running);
}

bool audio_read(int16_t *out, size_t n, int timeout_ms)
{
    if (!out && n) {
        return false;
    }
    SemaphoreHandle_t lock = lock_get();
    if (!lock || xSemaphoreTake(lock, portMAX_DELAY) != pdTRUE) {
        return false;
    }
    bool ok = false;
    if (atomic_load(&s_running) && s_rx) {
        const uint32_t timeout = timeout_ms > 0 ? (uint32_t)timeout_ms : 0;
        ok = read_mono(out, n, timeout);
    }
    xSemaphoreGive(lock);
    return ok;
}
