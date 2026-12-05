/*
 * Audio: microphone capture (ES7210 ADC) and speaker playback (ES8311 DAC) on one I2S0 port.
 *
 * One full-duplex I2S0 channel pair (TDM, 4 slots, 16 kHz, 16 bit, ESP32-S3 master, MCLK
 * 4.096 MHz = 256 x fs) serves both codecs; MCLK/BCLK/WS are physically shared by them.
 *
 * TDM I2S slot order on SDOUT1 (ES7210 datasheet rev 21.0, Figure 2e): ADC1, ADC3, ADC2, ADC4
 * inside the LRCK frame (Ch1/Ch3 in the first half, Ch2/Ch4 in the second):
 *
 *   slot 0  MIC1  microphone                                   -> audio_read(), read_ref(mic)
 *   slot 1  MIC3  ES8311 OUTP/OUTN via the board's AEC network -> read_ref(ref)
 *   slot 2  MIC2  unused, powered down
 *   slot 3  MIC4  unused, powered down
 *
 * The ES7210 runs in TDM I2S mode (SDP1 = 16-bit I2S, SDP2 = 0x02) so all four ADC channels
 * arrive on its single SDOUT1 line; that is why capture is TDM even though only two channels
 * are used. The order is NOT 1,2,3,4: the datasheet's TDM I2S frame puts ADC3 second (see
 * Figure 2e). If a board revision swaps inputs, change AUDIO_SLOT_MIC / AUDIO_SLOT_REF.
 *
 * The ES8311 stays in normal I2S, but it shares BCLK: with 4 slots of 16 bits per LRCK frame,
 * the codec latches the first 16-bit word of each WS half (slots 0 and 2 of the TX frame).
 * Playback therefore writes every mono sample into all four slots, which is correct for any of
 * these readings.
 *
 * Capture and playback are independent. Both directions are enabled for as long as the port is
 * open, so voice.c keeps reading microphone blocks while a response plays, and playback works
 * with the microphone off. audio_play_start() only configures/unmutes the DAC and switches the
 * PA on; TX has been streaming silence since the port opened.
 *
 * Threading: capture reads take no mutex at all. A reader increments s_readers, checks
 * s_running and uses s_rx; port teardown sets s_port_closing and waits for s_readers to reach 0
 * before deleting the channel, so the handle cannot be freed under a reader (a reader that
 * starts during the wait sees the gate and backs off). Start/stop transactions serialise on
 * s_lock, playback on s_tx_lock, port lifetime and the codec handles on s_port_lock.
 * audio_play_write() copies one 10 ms block under s_tx_lock, then drops it before the blocking
 * i2s_channel_write() (an s_tx_writers count keeps the port alive), so a lower-priority task
 * waiting for the TX path cannot be starved by the playback loop.
 *
 * Two consumers (voice + a diagnostic) may read at the same time: the I2S driver serialises the
 * hardware reads and every call uses its own stack chunk, so the data cannot be corrupted. They
 * interleave 2.5 ms chunks, so a diagnostic read makes the wake word miss blocks while it runs.
 * The I2S driver's binary semaphore does not inherit priority: a high-priority reader that
 * re-takes it every 10 ms would starve a lower-priority reader forever. When more than one
 * reader is active, each reader therefore sleeps 1 ms per block, which lets the other one run.
 * With a single reader (the normal case) there is no delay.
 *
 * audio_start() returns immediately when capture is already running (no lock), so a
 * lower-priority caller such as the console can never queue behind the voice task.
 */
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <math.h>
#include <stdio.h>

#include "aec.h"
#include "board.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_tdm.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "os_internal.h"

#define AUDIO_SAMPLE_RATE       16000
#define AUDIO_DMA_DESC          3       /* 30 ms of DMA per direction */
#define AUDIO_DMA_FRAMES        160     /* 10 ms per descriptor */
#define AUDIO_BLOCK_FRAMES      160     /* read/write granularity, 10 ms */
#define AUDIO_CHUNK_FRAMES      40      /* 2.5 ms per i2s_channel_read; 320 B on the caller stack */
#define AUDIO_I2C_TIMEOUT_MS    50
#define AUDIO_START_TIMEOUT_MS  30      /* ES7210 needs ~10-20 ms to produce valid data */

/* User volume is linear in dB: 1% = AUDIO_VOL_MIN_DB, 100% = AUDIO_VOL_MAX_DB. +18 dB at the
 * top is loud but 14 dB below the old register-linear maximum (reg 0xFF = +32 dB), which was
 * "screaming"; 0% is mute. */
#define AUDIO_VOL_MIN_DB        (-30)
#define AUDIO_VOL_MAX_DB        (+18)
/* Service-console tests (audio tone/ref/slots) may run at night: quiet fixed level and a small
 * test tone; the test API also refuses levels above -20 dB. os_internal.h may define
 * AUDIO_TEST_DB for console.c; otherwise it lives here. */
#ifndef AUDIO_TEST_DB
#define AUDIO_TEST_DB           (-30)
#endif
#define AUDIO_TEST_AMP          2000

/* TDM slot -> source, per the ES7210 datasheet TDM I2S frame (ADC1, ADC3, ADC2, ADC4:
 * ADC3 = MIC3 lands in slot 1). Verify with the `audio slots` console command; if a board
 * revision puts them elsewhere, change these two numbers. */
#define AUDIO_SLOTS             4
#define AUDIO_SLOT_MIC          0
#define AUDIO_SLOT_REF          1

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

#define ES7210_GAIN_24DB        8       /* MIC1: gain field 0..14 = 0..37.5 dB */
#define ES7210_GAIN_REF_0DB     0       /* MIC3: the ES8311 output may be hot; raise only if AEC
                                         * shows a weak reference, lower nothing to avoid clipping */

#define ES7210_SDP1_16BIT_I2S   0x60    /* 16-bit, I2S (Philips) */
#define ES7210_SDP2_TDM_I2S     0x02    /* all four ADCs in one 4-slot TDM stream on SDOUT1 */

#define ES8311_REG_RESET        0x00
#define ES8311_REG_CLK_MGR1     0x01
#define ES8311_REG_CLK_MGR2     0x02
#define ES8311_REG_CLK_MGR3     0x03
#define ES8311_REG_CLK_MGR4     0x04
#define ES8311_REG_CLK_MGR5     0x05
#define ES8311_REG_CLK_MGR6     0x06
#define ES8311_REG_CLK_MGR7     0x07
#define ES8311_REG_CLK_MGR8     0x08
#define ES8311_REG_SDP_IN       0x09
#define ES8311_REG_SDP_OUT      0x0A
#define ES8311_REG_SYS0D        0x0D
#define ES8311_REG_SYS0E        0x0E
#define ES8311_REG_SYS12        0x12
#define ES8311_REG_SYS13        0x13
#define ES8311_REG_ADC1C        0x1C
#define ES8311_REG_DAC_MUTE     0x31
#define ES8311_REG_DAC_VOL      0x32
#define ES8311_REG_DAC_RAMP     0x37

#define ES8311_SDP_16BIT        0x0C    /* resolution field: 16 bit in a 16-bit word */

static const char *TAG = "os.audio";

static i2c_master_dev_handle_t s_es7210;
static i2c_master_dev_handle_t s_es8311;
static i2s_chan_handle_t s_tx;
static i2s_chan_handle_t s_rx;
static atomic_bool s_running;       /* capture */
static atomic_bool s_playing;       /* playback started (DAC unmuted, PA on) */
static atomic_bool s_port_closing;  /* port teardown in progress: new readers must back off */
static atomic_int s_readers;        /* capture reads in flight; teardown waits for 0 */
static atomic_int s_tx_writers;     /* i2s_channel_write() calls in flight; teardown waits for 0 */
static int s_port_users;            /* guarded by s_port_lock */

/* Playback scratch for one 10 ms block. The copy from the caller is made under s_tx_lock, then
 * the lock is released before the (blocking) i2s_channel_write(), so a lower-priority task that
 * wants the TX path is not starved by the playback loop re-taking the mutex every block. Only
 * one task writes playback at a time (the assistant's playback task, or a console test), so the
 * scratch cannot be shared between two writers. */
static int16_t s_tx_raw[AUDIO_BLOCK_FRAMES * AUDIO_SLOTS];

/* User volume in percent, cached so the playback path never reads NVS: audio_play_start() runs on
 * tasks with PSRAM stacks (the assistant and its playback task), where an NVS read trips the
 * "stack is sane with the cache disabled" assert. Seeded by voice_start() on the boot task, then
 * kept current by audio_set_volume(). -1 = not read yet: the codec gets OS_VOLUME_DEFAULT. */
static atomic_int s_volume_pct = -1;

/* Absolute DAC level armed by the service-console tests (audio_set_volume_db). It is applied by
 * audio_play_start() as well as immediately, so a test level always reaches the codec: setting it
 * while playback is stopped used to be a silent no-op, and a user volume of 0 left the DAC muted
 * whenever the command itself did not start playback from scratch. INT32_MIN = not armed (the
 * user volume applies). audio_set_volume() (the user's setting) disarms it. */
static atomic_int s_test_db = INT32_MIN;

static int volume_pct(void)
{
    const int pct = atomic_load(&s_volume_pct);
    return pct < 0 ? OS_VOLUME_DEFAULT : pct;
}

/* Static mutexes: readers/writers run on voice, assistant and console tasks. */
static portMUX_TYPE s_locks_mux = portMUX_INITIALIZER_UNLOCKED;
static StaticSemaphore_t s_lock_buf;
static StaticSemaphore_t s_tx_lock_buf;
static StaticSemaphore_t s_port_lock_buf;
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_tx_lock;
static SemaphoreHandle_t s_port_lock;

static void locks_init(void)
{
    portENTER_CRITICAL(&s_locks_mux);
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
        s_tx_lock = xSemaphoreCreateMutexStatic(&s_tx_lock_buf);
        s_port_lock = xSemaphoreCreateMutexStatic(&s_port_lock_buf);
    }
    portEXIT_CRITICAL(&s_locks_mux);
}

static esp_err_t i2c_write(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t val)
{
    const uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(dev, buf, sizeof(buf), AUDIO_I2C_TIMEOUT_MS);
}

static esp_err_t i2c_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *val)
{
    return i2c_master_transmit_receive(dev, &reg, 1, val, 1, AUDIO_I2C_TIMEOUT_MS);
}

static esp_err_t es7210_write(uint8_t reg, uint8_t val)
{
    if (!s_es7210) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_write(s_es7210, reg, val);
}

static esp_err_t es8311_write(uint8_t reg, uint8_t val)
{
    if (!s_es8311) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_write(s_es8311, reg, val);
}

static esp_err_t es8311_update(uint8_t reg, uint8_t mask, uint8_t val)
{
    if (!s_es8311) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t v = 0;
    const esp_err_t err = i2c_read(s_es8311, reg, &v);
    if (err != ESP_OK) {
        return err;
    }
    v = (uint8_t)((v & (uint8_t)~mask) | (val & mask));
    return i2c_write(s_es8311, reg, v);
}

static void pa_set(bool on)
{
    (void)gpio_set_level(BOARD_PA_CTRL, on ? 1 : 0);
}

static esp_err_t es8311_mute(bool mute)
{
    return es8311_update(ES8311_REG_DAC_MUTE, 0x60, mute ? 0x60 : 0x00);
}

/* ES8311 DAC volume register 0x32: 0 = -95.5 dB, 0xBF (191) = 0 dB, 0.5 dB per step. Apply a
 * register value and keep the mute bit in sync (0 or a very low level also mutes). */
static esp_err_t es8311_apply_level_locked(int reg)
{
    if (reg <= 0) {
        const esp_err_t err = es8311_write(ES8311_REG_DAC_VOL, 0);
        return err == ESP_OK ? es8311_mute(true) : err;
    }
    esp_err_t err = es8311_write(ES8311_REG_DAC_VOL, (uint8_t)reg);
    if (err == ESP_OK) {
        err = es8311_mute(false);
    }
    return err;
}

/* User volume: 0 is mute; 1..100 is linear in dB from AUDIO_VOL_MIN_DB to AUDIO_VOL_MAX_DB, with
 * no plateau. 0x32 has 0.5 dB steps (0xBF = 0 dB), so the dB value is rounded to the register
 * grid: half-dB = 2*MIN + 2*(MAX-MIN)*(pct-1)/99, reg = 0xBF + half-dB. */
static esp_err_t es8311_set_volume_locked(int pct)
{
    if (pct <= 0) {
        return es8311_apply_level_locked(0);
    }
    if (pct > 100) {
        pct = 100;
    }
    const int span_half_db = 2 * (AUDIO_VOL_MAX_DB - AUDIO_VOL_MIN_DB);
    const int half_db = 2 * AUDIO_VOL_MIN_DB + (span_half_db * (pct - 1) + 49) / 99;
    int reg = 0xBF + half_db;
    if (reg > 0xFF) {
        reg = 0xFF;
    }
    if (reg < 0) {
        reg = 0;
    }
    return es8311_apply_level_locked(reg);
}

/* Absolute DAC level in whole dB (rounded to the 0.5 dB register step), clamped to [-95, 0]. */
static esp_err_t es8311_set_db_locked(int db)
{
    if (db > 0) {
        db = 0;
    } else if (db < -95) {
        db = -95;
    }
    return es8311_apply_level_locked(0xBF + 2 * db);
}

/* Register sequence from Espressif esp_codec_dev es8311.c (Apache-2.0), the driver the Waveshare
 * 07_ES8311 demo ships: reset, power-on, MCLK from the pad (4.096 MHz), 16 kHz coefficients,
 * slave, I2S, 16-bit, DAC to OUTP/OUTN, volumes. The codec's own ADC (microphone) is unused. */
static esp_err_t es8311_init(void)
{
    uint8_t v = 0;
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_RESET, 0x1F), TAG, "reset");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_RESET, 0x00), TAG, "reset release");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_RESET, 0x80), TAG, "power on");

    /* Clocks: all on, MCLK from the MCLK pin, 4.096 MHz / 16 kHz = pre_div 1, no multiplier,
     * adc/dac divider 1, bclk divider 4, LRCK divider 0x00FF. */
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_CLK_MGR1, 0x3F), TAG, "clock enable");
    ESP_RETURN_ON_ERROR(i2c_read(s_es8311, ES8311_REG_CLK_MGR6, &v), TAG, "read clk6");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_CLK_MGR6, (uint8_t)((v & 0xE0) | 0x03)), TAG, "bclk div");
    ESP_RETURN_ON_ERROR(i2c_read(s_es8311, ES8311_REG_CLK_MGR2, &v), TAG, "read clk2");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_CLK_MGR2, (uint8_t)(v & 0x07)), TAG, "pre div");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_CLK_MGR3, 0x10), TAG, "adc osr");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_CLK_MGR4, 0x10), TAG, "dac osr");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_CLK_MGR5, 0x00), TAG, "adc/dac div");
    ESP_RETURN_ON_ERROR(i2c_read(s_es8311, ES8311_REG_CLK_MGR7, &v), TAG, "read clk7");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_CLK_MGR7, (uint8_t)(v & 0xC0)), TAG, "lrck h");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_CLK_MGR8, 0xFF), TAG, "lrck l");

    /* Serial port: slave, I2S (Philips), 16-bit words in and out. */
    ESP_RETURN_ON_ERROR(es8311_update(ES8311_REG_RESET, 0x40, 0x00), TAG, "slave");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_SDP_IN, ES8311_SDP_16BIT), TAG, "sdp in");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_SDP_OUT, ES8311_SDP_16BIT), TAG, "sdp out");

    /* Analog: power up, DAC on, OUTP/OUTN drive (also feeds the AEC tap), bypass equalizers. */
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_SYS0D, 0x01), TAG, "analog power");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_SYS0E, 0x02), TAG, "analog pga");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_SYS12, 0x00), TAG, "dac power");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_SYS13, 0x10), TAG, "output drive");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_ADC1C, 0x6A), TAG, "adc eq");
    ESP_RETURN_ON_ERROR(es8311_write(ES8311_REG_DAC_RAMP, 0x08), TAG, "dac eq");

    ESP_RETURN_ON_ERROR(es8311_set_volume_locked(volume_pct()), TAG, "volume");
    ESP_RETURN_ON_ERROR(es8311_mute(true), TAG, "mute");
    return ESP_OK;
}

/* Register sequence from the Waveshare demo (examples/arduino/06_ES7210/es7210.cpp,
 * es7210_adc_init + es7210_config_sample + es7210_mic_select + es7210_start): 16 kHz from a
 * 4.096 MHz MCLK, TDM I2S, 16-bit, MIC1 at 24 dB and MIC3 (AEC reference) at 0 dB. */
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
        { ES7210_REG_SDP1,       ES7210_SDP1_16BIT_I2S },
        { ES7210_REG_SDP2,       ES7210_SDP2_TDM_I2S }, /* MIC1..4 on SDOUT1 */
    };
    for (size_t i = 0; i < sizeof(seq) / sizeof(seq[0]); i++) {
        ESP_RETURN_ON_ERROR(es7210_write(seq[i][0], seq[i][1]), TAG, "init reg 0x%02x", seq[i][0]);
    }

    /* MIC1 + MIC3: clear the PGA enables, power both pairs down, enable both ADC clock domains
     * (bits 0,1,3 for ADC1/2 and bits 0,2,4 for ADC3/4), power the MIC1/2 and MIC3/4 analog
     * blocks, then enable the two PGAs. MIC2/MIC4 stay off; their TDM slots are unused. */
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_GAIN1, 0x00), TAG, "mic1 off");
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_GAIN2, 0x00), TAG, "mic2 off");
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_GAIN3, 0x00), TAG, "mic3 off");
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_GAIN4, 0x00), TAG, "mic4 off");
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_POWER12, 0xFF), TAG, "power12 off");
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_POWER34, 0xFF), TAG, "power34 off");
    uint8_t clock_off = 0;
    ESP_RETURN_ON_ERROR(i2c_read(s_es7210, ES7210_REG_CLOCK_OFF, &clock_off), TAG, "read clock off");
    clock_off &= (uint8_t)~0x1F;        /* ADC1..4 clocks on */
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_CLOCK_OFF, clock_off), TAG, "clock on");
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_POWER12, 0x00), TAG, "power12 on");
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_POWER34, 0x00), TAG, "power34 on");
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_GAIN1, (uint8_t)(0x10 | ES7210_GAIN_24DB)),
                        TAG, "mic1 on");
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_GAIN3, (uint8_t)(0x10 | ES7210_GAIN_REF_0DB)),
                        TAG, "mic3 on");

    /* Start: power-down off, all four channel power switches on. */
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_POWER_DOWN, 0x00), TAG, "power down off");
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_POWER1, 0x00), TAG, "power1 on");
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_POWER2, 0x00), TAG, "power2 on");
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_POWER3, 0x00), TAG, "power3 on");
    ESP_RETURN_ON_ERROR(es7210_write(ES7210_REG_POWER4, 0x00), TAG, "power4 on");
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
        (void)es7210_write(regs[i], 0xFF);
    }
    (void)es7210_write(ES7210_REG_CLOCK_OFF, 0x7F);
    (void)es7210_write(ES7210_REG_POWER_DOWN, 0x07);
}

/* TDM 4-slot Philips frame, 16-bit slots: BCLK = 16 kHz * 4 * 16 = 1.024 MHz, MCLK = 4.096 MHz.
 * Both directions use the same frame so the shared BCLK/WS stays 4-slot even when only the
 * microphone (wake word) or only the speaker is in use. */
static void tdm_config(i2s_tdm_config_t *cfg)
{
    const i2s_tdm_config_t tdm = {
        .clk_cfg = I2S_TDM_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_TDM_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO,
                                                        I2S_TDM_SLOT0 | I2S_TDM_SLOT1 |
                                                        I2S_TDM_SLOT2 | I2S_TDM_SLOT3),
        .gpio_cfg = {
            .mclk = BOARD_I2S_MCLK,
            .bclk = BOARD_I2S_SCLK,
            .ws = BOARD_I2S_LRCK,
            .dout = BOARD_I2S_DSDIN,
            .din = BOARD_I2S_ASDOUT,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    *cfg = tdm;
}

/* Port teardown; called with s_port_lock held and no users left. Capture readers take no lock,
 * so wait for any in-flight i2s_channel_read() before deleting its handle. The wait yields, so a
 * lower-priority reader finishes normally. */
static void port_close_locked(void)
{
    /* Set before waiting: a reader that starts now increments s_readers, then sees the gate and
     * backs off, so the wait below cannot pass a fresh reader that would use s_rx after it is
     * deleted. The same total order guarantees an increment made before the gate is visible in
     * the wait loop. */
    atomic_store(&s_port_closing, true);
    while (atomic_load(&s_readers) > 0 || atomic_load(&s_tx_writers) > 0) {
        vTaskDelay(1);
    }
    aec_ref_free();                 /* the reference ring belongs to the port lifetime */
    pa_set(false);
    (void)es8311_mute(true);
    if (s_tx) {
        (void)i2s_channel_disable(s_tx);
        (void)i2s_del_channel(s_tx);
        s_tx = NULL;
    }
    if (s_rx) {
        (void)i2s_channel_disable(s_rx);
        (void)i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    es7210_power_down();
    if (s_es8311) {
        (void)i2c_master_bus_rm_device(s_es8311);
        s_es8311 = NULL;
    }
    if (s_es7210) {
        (void)i2c_master_bus_rm_device(s_es7210);
        s_es7210 = NULL;
    }
    atomic_store(&s_port_closing, false);
}

/* Port bring-up; called with s_port_lock held. Enables both directions: the ES7210 needs
 * BCLK/WS for capture and the ES8311 needs them for playback, and the frames are identical. */
static esp_err_t port_open_locked(void)
{
    if (!board_i2c_bus()) {
        ESP_LOGE(TAG, "no I2C bus");
        return ESP_ERR_INVALID_STATE;
    }

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BOARD_I2C_ADDR_ES7210,
        .scl_speed_hz = BOARD_I2C_HZ,
    };
    esp_err_t err = i2c_master_bus_add_device(board_i2c_bus(), &dev_cfg, &s_es7210);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ES7210 add device: %s", esp_err_to_name(err));
        s_es7210 = NULL;
        return err;
    }
    i2c_device_config_t dev8311 = dev_cfg;
    dev8311.device_address = BOARD_I2C_ADDR_ES8311;
    err = i2c_master_bus_add_device(board_i2c_bus(), &dev8311, &s_es8311);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ES8311 add device: %s", esp_err_to_name(err));
        s_es8311 = NULL;
        goto fail;
    }

    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.dma_desc_num = AUDIO_DMA_DESC;
    chan.dma_frame_num = AUDIO_DMA_FRAMES;
    i2s_chan_handle_t tx = NULL, rx = NULL;
    err = i2s_new_channel(&chan, &tx, &rx);
    s_tx = tx;
    s_rx = rx;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S channel: %s", esp_err_to_name(err));
        goto fail;
    }

    i2s_tdm_config_t tdm;
    tdm_config(&tdm);
    err = i2s_channel_init_tdm_mode(s_tx, &tdm);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S TX TDM init: %s", esp_err_to_name(err));
        goto fail;
    }
    err = i2s_channel_init_tdm_mode(s_rx, &tdm);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S RX TDM init: %s", esp_err_to_name(err));
        goto fail;
    }
    err = i2s_channel_enable(s_tx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S TX enable: %s", esp_err_to_name(err));
        goto fail;
    }
    /* TX starts with zeroed DMA buffers (the driver calloc's them): silence until a write. */
    err = i2s_channel_enable(s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S RX enable: %s", esp_err_to_name(err));
        goto fail;
    }

    const gpio_config_t pa = {
        .pin_bit_mask = 1ULL << BOARD_PA_CTRL,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&pa) == ESP_OK) {
        pa_set(false);
    } else {
        ESP_LOGW(TAG, "PA GPIO setup failed");
    }
    /* The software AEC reference: every sample written to the DAC lands in this ring. Failure
     * costs the echo cancellation, not the audio path, so it is only logged. */
    (void)aec_ref_init();
    return ESP_OK;

fail:
    port_close_locked();
    return err;
}

static esp_err_t port_acquire(void)
{
    xSemaphoreTake(s_port_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (s_port_users == 0) {
        err = port_open_locked();
    }
    if (err == ESP_OK) {
        s_port_users++;
    }
    xSemaphoreGive(s_port_lock);
    return err;
}

static void port_release(void)
{
    xSemaphoreTake(s_port_lock, portMAX_DELAY);
    if (s_port_users > 0 && --s_port_users == 0) {
        port_close_locked();
    }
    xSemaphoreGive(s_port_lock);
}

/* Enter a capture read: count ourselves, check that capture is running, and return the RX
 * handle. The count makes the handle valid for the whole call; port_close_locked() waits for it
 * to drop before deleting the channel. With a second consumer active, sleep one tick before
 * reading: the I2S driver's binary semaphore does not inherit priority, so a higher-priority
 * reader that re-takes it every block would otherwise starve the lower-priority one forever. */
static i2s_chan_handle_t read_begin(void)
{
    atomic_fetch_add(&s_readers, 1);
    if (atomic_load(&s_port_closing) || !atomic_load(&s_running) || !s_rx) {
        atomic_fetch_sub(&s_readers, 1);
        return NULL;
    }
    if (atomic_load(&s_readers) > 1) {
        vTaskDelay(1);
    }
    return s_rx;
}

static void read_end(void)
{
    atomic_fetch_sub(&s_readers, 1);
}

/* Read one raw TDM chunk (frames <= AUDIO_CHUNK_FRAMES) of all four slots into raw. deadline is
 * an absolute esp_timer time in us, or 0 to make the read non-blocking. */
static bool read_raw(i2s_chan_handle_t rx, int16_t *raw, size_t frames, int64_t deadline)
{
    uint32_t to = 0;
    if (deadline) {
        const int64_t left = deadline - esp_timer_get_time();
        if (left <= 0) {
            return false;
        }
        to = (uint32_t)((left + 999) / 1000);
    }
    size_t bytes = 0;
    const size_t want = frames * AUDIO_SLOTS * sizeof(int16_t);
    return i2s_channel_read(rx, raw, want, &bytes, to) == ESP_OK && bytes == want;
}

/* Read n frames of the 4-slot TDM stream from rx; mic/ref may be NULL to drop that channel.
 * Reads 2.5 ms chunks into a per-call stack buffer, so two consumers never share scratch and the
 * timeout is the budget for the whole request rather than for every chunk. */
static bool read_slots(i2s_chan_handle_t rx, int16_t *mic, int16_t *ref, size_t n,
                       uint32_t timeout_ms)
{
    int16_t raw[AUDIO_CHUNK_FRAMES * AUDIO_SLOTS];
    size_t done = 0;
    const int64_t deadline = timeout_ms ? esp_timer_get_time() + (int64_t)timeout_ms * 1000 : 0;
    while (done < n) {
        size_t frames = n - done;
        if (frames > AUDIO_CHUNK_FRAMES) {
            frames = AUDIO_CHUNK_FRAMES;
        }
        if (!read_raw(rx, raw, frames, deadline)) {
            return false;
        }
        for (size_t i = 0; i < frames; i++) {
            if (mic) {
                mic[done + i] = raw[i * AUDIO_SLOTS + AUDIO_SLOT_MIC];
            }
            if (ref) {
                ref[done + i] = raw[i * AUDIO_SLOTS + AUDIO_SLOT_REF];
            }
        }
        done += frames;
    }
    return true;
}

esp_err_t audio_start(void)
{
    locks_init();
    if (atomic_load(&s_running)) {
        return ESP_OK;      /* already capturing: never queue behind the high-priority reader */
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (atomic_load(&s_running)) {
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }

    esp_err_t err = port_acquire();
    if (err != ESP_OK) {
        goto out;
    }
    err = es7210_init();
    if (err != ESP_OK) {
        es7210_power_down();
        port_release();
        goto out;
    }

    /* Drop whatever the RX DMA collected while the ADC was off, then let the ADC settle. Wait
     * for a reader left over from a previous session before reconfiguring the channel. */
    if (s_rx) {
        while (atomic_load(&s_readers) > 0) {
            vTaskDelay(1);
        }
        (void)i2s_channel_disable(s_rx);
        err = i2s_channel_enable(s_rx);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "I2S RX re-enable: %s", esp_err_to_name(err));
            es7210_power_down();
            port_release();
            goto out;
        }
    }
    for (int i = 0; i < 3; i++) {
        if (!read_slots(s_rx, NULL, NULL, AUDIO_BLOCK_FRAMES, AUDIO_START_TIMEOUT_MS)) {
            ESP_LOGW(TAG, "no data from ES7210 at start");
            break;
        }
    }

    uint8_t id[2] = { 0, 0 };
    const uint8_t id_reg = ES7210_REG_CHIP_ID1;
    const esp_err_t id_err = i2c_master_transmit_receive(s_es7210, &id_reg, 1, id, sizeof(id),
                                                         AUDIO_I2C_TIMEOUT_MS);
    atomic_store(&s_running, true);
    if (id_err == ESP_OK) {
        ESP_LOGI(TAG, "ES7210 id 0x%02x%02x, 16 kHz TDM 4-slot, MIC1 %d dB (slot %d), ref %d dB "
                 "(slot %d), DMA %d B/dir",
                 id[0], id[1], 24, AUDIO_SLOT_MIC, 0, AUDIO_SLOT_REF,
                 AUDIO_DMA_DESC * AUDIO_DMA_FRAMES * AUDIO_SLOTS * 2);
    } else {
        ESP_LOGI(TAG, "ES7210 id read failed, 16 kHz TDM 4-slot, MIC1 %d dB (slot %d), ref %d dB "
                 "(slot %d)", 24, AUDIO_SLOT_MIC, 0, AUDIO_SLOT_REF);
    }

out:
    xSemaphoreGive(s_lock);
    return err;
}

void audio_stop(void)
{
    locks_init();
    if (!atomic_load(&s_running)) {
        return;             /* capture is not holding the port; leave playback alone */
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!atomic_load(&s_running)) {
        xSemaphoreGive(s_lock);
        return;
    }
    atomic_store(&s_running, false);
    es7210_power_down();
    port_release();
    xSemaphoreGive(s_lock);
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
    i2s_chan_handle_t rx = read_begin();
    if (!rx) {
        return false;
    }
    const uint32_t timeout = timeout_ms > 0 ? (uint32_t)timeout_ms : 0;
    const bool ok = read_slots(rx, out, NULL, n, timeout);
    read_end();
    return ok;
}

/* Same read, but also returns the ES8311 output tap (MIC3): the AEC reference. Both arrays get
 * samples from the same frame, so they stay aligned. Either pointer may be NULL. */
bool audio_read_ref(int16_t *mic, int16_t *ref, size_t n, int timeout_ms)
{
    if (!mic && !ref && n) {
        return false;
    }
    i2s_chan_handle_t rx = read_begin();
    if (!rx) {
        return false;
    }
    const uint32_t timeout = timeout_ms > 0 ? (uint32_t)timeout_ms : 0;
    const bool ok = read_slots(rx, mic, ref, n, timeout);
    read_end();
    return ok;
}

esp_err_t audio_play_start(void)
{
    locks_init();
    if (atomic_load(&s_playing)) {
        return ESP_OK;      /* already playing */
    }
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    if (atomic_load(&s_playing)) {
        xSemaphoreGive(s_tx_lock);
        return ESP_OK;
    }

    esp_err_t err = port_acquire();
    if (err != ESP_OK) {
        goto out;
    }
    err = es8311_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ES8311 init: %s", esp_err_to_name(err));
        pa_set(false);
        port_release();
        goto out;
    }

    /* Push the stale DMA content out with silence before the codec starts: TX loops its buffers,
     * so up to 30 ms of the previous playback would otherwise be audible again. Those blocks are
     * part of the played stream: the AEC reference ring gets them too. */
    for (size_t i = 0; i < sizeof(s_tx_raw) / sizeof(s_tx_raw[0]); i++) {
        s_tx_raw[i] = 0;
    }
    for (int i = 0; i < AUDIO_DMA_DESC; i++) {
        size_t bytes = 0;
        (void)i2s_channel_write(s_tx, s_tx_raw, sizeof(s_tx_raw), &bytes, AUDIO_I2C_TIMEOUT_MS);
        if (bytes == sizeof(s_tx_raw)) {
            aec_ref_put(s_tx_raw, AUDIO_DMA_FRAMES);
        }
    }
    /* An armed test level (audio_set_volume_db) wins over the user volume, which may be 0 and
     * would otherwise leave the DAC muted for the whole test. */
    const int test_db = atomic_load(&s_test_db);
    if (test_db != INT32_MIN) {
        (void)es8311_set_db_locked(test_db);
    } else if (volume_pct() > 0) {
        /* Volume 0 is mute (reg 0x32 = 0 plus the mute bit): keep the bit set in that case. */
        (void)es8311_mute(false);
    }
    pa_set(true);
    atomic_store(&s_playing, true);

out:
    xSemaphoreGive(s_tx_lock);
    return err;
}

void audio_play_stop(void)
{
    locks_init();
    if (!atomic_load(&s_playing)) {
        return;
    }
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    if (atomic_load(&s_playing)) {
        (void)es8311_mute(true);
        pa_set(false);
        atomic_store(&s_playing, false);
        port_release();
    }
    xSemaphoreGive(s_tx_lock);
}

/* Write n mono int16 samples (16 kHz). Returns the number consumed; 0 when stopped or after a
 * stall. The mono sample is replicated into all four TDM slots (see the file comment).
 *
 * The lock guards the scratch copy and the channel handle, not the blocking write: it is dropped
 * before i2s_channel_write() and a writer counter keeps the port alive for the duration, so a
 * lower-priority caller of audio_play_stop()/audio_play_start() cannot be starved by the
 * playback task re-taking s_tx_lock immediately after every block. */
size_t audio_play_write(const int16_t *pcm, size_t n, int timeout_ms)
{
    if (!pcm && n) {
        return 0;
    }
    locks_init();
    const uint32_t timeout = timeout_ms > 0 ? (uint32_t)timeout_ms : 0;
    size_t done = 0;
    while (done < n) {
        size_t frames = n - done;
        if (frames > AUDIO_BLOCK_FRAMES) {
            frames = AUDIO_BLOCK_FRAMES;
        }
        xSemaphoreTake(s_tx_lock, portMAX_DELAY);
        if (!atomic_load(&s_playing) || !s_tx) {
            xSemaphoreGive(s_tx_lock);
            break;
        }
        for (size_t i = 0; i < frames; i++) {
            for (size_t s = 0; s < AUDIO_SLOTS; s++) {
                s_tx_raw[i * AUDIO_SLOTS + s] = pcm[done + i];
            }
        }
        const i2s_chan_handle_t tx = s_tx;
        const size_t want = frames * AUDIO_SLOTS * sizeof(int16_t);
        atomic_fetch_add(&s_tx_writers, 1);   /* the handle stays valid until we drop this */
        xSemaphoreGive(s_tx_lock);

        size_t bytes = 0;
        const esp_err_t err = i2s_channel_write(tx, s_tx_raw, want, &bytes, timeout);
        const size_t wrote = bytes / (AUDIO_SLOTS * sizeof(int16_t));
        if (wrote) {
            /* The AEC reference is what the codec actually got, not what was intended. */
            aec_ref_put(pcm + done, wrote);
        }
        atomic_fetch_sub(&s_tx_writers, 1);
        done += wrote;
        if (err != ESP_OK || bytes != want) {
            break;
        }
    }
    return done;
}

/* Live volume change; the persistent value is OS_SETTING_VOLUME. Always caches, so the next
 * audio_play_start() can apply it without an NVS read (see s_volume_pct). 0 mutes the DAC
 * (register 0 + the mute bit). */
void audio_set_volume(int pct)
{
    locks_init();
    if (pct < 0) {
        pct = 0;
    } else if (pct > 100) {
        pct = 100;
    }
    atomic_store(&s_volume_pct, pct);
    atomic_store(&s_test_db, INT32_MIN);    /* the user volume wins over a leftover test level */
    if (!atomic_load(&s_playing)) {
        return;         /* nothing is playing; the next play start applies the cached value */
    }
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    /* Only touch the codec during a playback session: that session holds a port reference, so
     * port_close_locked() (the only place that removes s_es8311) cannot run concurrently. */
    if (atomic_load(&s_playing) && s_es8311) {
        (void)es8311_set_volume_locked(pct);
    }
    xSemaphoreGive(s_tx_lock);
}

/* Absolute DAC level in whole dB, clamped to [-95, 0]. For tests/tools; the user volume goes
 * through audio_set_volume(). The level is armed even when playback has not started yet, so the
 * next audio_play_start() applies it (a test run before the first playback used to lose it). */
void audio_set_volume_db(int db)
{
    locks_init();
    if (db > 0) {
        db = 0;
    } else if (db < -95) {
        db = -95;
    }
    atomic_store(&s_test_db, db);
    if (!atomic_load(&s_playing)) {
        return;
    }
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    if (atomic_load(&s_playing) && s_es8311) {
        (void)es8311_set_db_locked(db);
    }
    xSemaphoreGive(s_tx_lock);
}

/* Service-console tests may run at night: never louder than -20 dB. Use audio_set_volume_db()
 * when a test really needs a higher level. */
void audio_set_test_level_db(int db)
{
    if (db > -20) {
        db = -20;
    }
    audio_set_volume_db(db);
}

/* Bring-up diagnostic for the AEC reference path (`audio slots [db]` in the service console):
 * play 1 kHz at `db` (clamped to [-95, -20], quiet by default), print the mean |x| of every raw
 * TDM slot before slot selection, and read back the ES7210 registers that decide the clocks, TDM
 * mode and per-mic power/gain plus the ES8311 mute/volume registers. The reference should show up
 * in AUDIO_SLOT_REF (slot 1 = ADC3 = MIC3) while the tone plays.
 *
 * Two things made earlier runs report near-silence even when the speaker worked: the test level
 * was applied only if playback was already running (and a user volume of 0 left the DAC muted),
 * and the average was taken over the first second of capture, whose first ~60 ms is the pre-tone
 * content of the 30 ms TX queue plus the 30 ms RX DMA. The level is now armed before playback
 * starts (applied by audio_play_start()), the first 200 ms of capture are discarded, and the
 * printed `tone` level is what was actually queued: tone > 0 with s0 far below it means the
 * speaker/capture path, not the measurement, is at fault. */
esp_err_t audio_slot_levels(int level_db)
{
    locks_init();
    /* Tests stay quiet: never above -20 dB unless a caller uses audio_set_volume_db(). */
    if (level_db > -20) {
        level_db = -20;
    } else if (level_db < -95) {
        level_db = -95;
    }
    audio_set_test_level_db(level_db);      /* armed: audio_play_start() applies it too */
    const bool was_running = atomic_load(&s_running);
    esp_err_t err = audio_start();
    if (err != ESP_OK) {
        return err;
    }
    err = audio_play_start();
    if (err != ESP_OK) {
        if (!was_running) {
            audio_stop();
        }
        return err;
    }
    audio_set_volume_db(level_db);          /* no-op if the armed level is already live */

    i2s_chan_handle_t rx = read_begin();
    if (!rx) {
        audio_play_stop();
        if (!was_running) {
            audio_stop();
        }
        return ESP_ERR_INVALID_STATE;
    }

    enum { PREROLL_BLOCKS = 20, MEASURE_BLOCKS = 100 };   /* 0.2 s flushed, then 1 s measured */
    static int16_t pcm[AUDIO_BLOCK_FRAMES];
    int16_t raw[AUDIO_CHUNK_FRAMES * AUDIO_SLOTS];
    long long sum[AUDIO_SLOTS] = { 0 };
    unsigned long long tx_sum = 0;
    size_t samples = 0;
    size_t tx_samples = 0;
    int phase = 0;

    for (int blk = 0; blk < PREROLL_BLOCKS + MEASURE_BLOCKS; blk++) {
        for (int i = 0; i < AUDIO_BLOCK_FRAMES; i++) {
            pcm[i] = (int16_t)(sinf((float)phase * 6.2831853f / 16000.0f) * AUDIO_TEST_AMP);
            if (++phase >= 16000) {
                phase = 0;
            }
        }
        const size_t wrote = audio_play_write(pcm, AUDIO_BLOCK_FRAMES, 1000);
        if (wrote != AUDIO_BLOCK_FRAMES) {
            printf("err audio slots write %u/%d\n", (unsigned)wrote, AUDIO_BLOCK_FRAMES);
            break;
        }
        for (size_t i = 0; i < AUDIO_BLOCK_FRAMES; i++) {
            tx_sum += (unsigned long long)(pcm[i] < 0 ? -pcm[i] : pcm[i]);
        }
        tx_samples += AUDIO_BLOCK_FRAMES;

        /* Keep writing while reading: a paused writer would let the TX DMA repeat its last
         * descriptor and the measurement would be of the looped buffer, not of the stream. */
        const int64_t deadline = esp_timer_get_time() + 1000 * 1000;
        size_t got = 0;
        bool ok = true;
        while (got < AUDIO_BLOCK_FRAMES) {
            size_t frames = AUDIO_BLOCK_FRAMES - got;
            if (frames > AUDIO_CHUNK_FRAMES) {
                frames = AUDIO_CHUNK_FRAMES;
            }
            if (!read_raw(rx, raw, frames, deadline)) {
                ok = false;
                break;
            }
            if (blk >= PREROLL_BLOCKS) {
                for (size_t i = 0; i < frames; i++) {
                    for (size_t s = 0; s < AUDIO_SLOTS; s++) {
                        const int v = raw[i * AUDIO_SLOTS + s];
                        sum[s] += v < 0 ? -v : v;
                    }
                }
                samples += frames;
            }
            got += frames;
        }
        if (!ok) {
            printf("err audio slots read\n");
            break;
        }
    }
    read_end();

    /* 0x01 clock-off, 0x06 power-down/pulls, 0x12 SDP2 (TDM mode), 0x43..0x46 MIC1..4 gain
     * (SELMIC + gain), 0x47..0x4A MIC low-power, 0x4B/0x4C MIC1/2 and MIC3/4 power-down
     * (0 = powered). */
    static const uint8_t regs[] = {
        0x01, 0x06, 0x12,
        0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x4B, 0x4C,
    };
    const double tx_mean = tx_samples ? (double)tx_sum / (double)tx_samples : 0.0;
    printf("slots db %d tone %.0f samples %u", level_db, tx_mean, (unsigned)samples);
    for (size_t s = 0; s < AUDIO_SLOTS; s++) {
        const double mean = samples ? (double)sum[s] / (double)samples : 0.0;
        printf(" s%u=%.1f%s", (unsigned)s, mean,
               s == (size_t)AUDIO_SLOT_MIC ? "(mic)"
                                           : (s == (size_t)AUDIO_SLOT_REF ? "(ref)" : ""));
    }
    printf(" es7210");
    for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
        uint8_t v = 0;
        if (i2c_read(s_es7210, regs[i], &v) == ESP_OK) {
            printf(" %02x=%02x", regs[i], v);
        } else {
            printf(" %02x=??", regs[i]);
        }
    }
    /* ES8311 0x31 mute (0x60 = muted) and 0x32 DAC volume (0xBF = 0 dB, 0x5F = -48 dB): with a
     * tone queued and a silent capture these two tell whether the codec was left muted or very
     * quiet. */
    uint8_t mute = 0, vol = 0;
    const bool mute_ok = s_es8311 && i2c_read(s_es8311, ES8311_REG_DAC_MUTE, &mute) == ESP_OK;
    const bool vol_ok = s_es8311 && i2c_read(s_es8311, ES8311_REG_DAC_VOL, &vol) == ESP_OK;
    printf(" es8311 muted=%d vol=0x%02x\n",
           mute_ok ? ((mute & 0x60) ? 1 : 0) : -1, vol_ok ? vol : 0);

    audio_play_stop();
    if (!was_running) {
        audio_stop();
    }
    return ESP_OK;
}

/* Playback -> capture delay, `audio delay` in the service console: a quiet chirp burst goes
 * through audio_play_write (and thus into the reference ring), the capture that follows is
 * correlated against the ring for every candidate lag, and the best lag is D. Run it with no
 * call active (the console checks assistant_state()); otherwise two owners share the DAC and the
 * measurement is meaningless. */
#define PROBE_BURST         512     /* 32 ms chirp */
#define PROBE_CAPTURE       6144    /* 384 ms of capture; the burst is at its start */
#define PROBE_WINDOW        (PROBE_CAPTURE + AEC_DELAY_MAX)
#define PROBE_AMP           3000    /* -20.8 dBFS: a quiet chirp, and the DAC level is -20 dB */
#define PROBE_LAG_STEP      4       /* coarse pass; refined to one sample around the peak */

esp_err_t audio_delay_probe(int *delay_samples)
{
    if (!delay_samples) {
        return ESP_ERR_INVALID_ARG;
    }
    *delay_samples = 0;
    locks_init();
    aec_ref_init();                         /* no-op when the port is already open */
    const bool was_running = atomic_load(&s_running);
    esp_err_t err = audio_start();
    if (err != ESP_OK) {
        return err;
    }
    audio_set_test_level_db(-20);           /* armed before playback starts, never louder */
    err = audio_play_start();
    if (err != ESP_OK) {
        if (!was_running) {
            audio_stop();
        }
        return err;
    }
    i2s_chan_handle_t rx = read_begin();
    if (!rx) {
        audio_play_stop();
        if (!was_running) {
            audio_stop();
        }
        return ESP_ERR_INVALID_STATE;
    }

    int16_t *cap = heap_caps_malloc(PROBE_CAPTURE * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int16_t *ref = heap_caps_malloc(PROBE_WINDOW * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int16_t pcm[AUDIO_BLOCK_FRAMES];
    int16_t raw[AUDIO_CHUNK_FRAMES * AUDIO_SLOTS];
    int16_t burst[PROBE_BURST];
    if (!cap || !ref) {
        err = ESP_ERR_NO_MEM;
        goto out;
    }

    /* Flush the TX queue and the RX DMA with silence, so the capture window holds no audio from
     * before the burst (and the looped TX descriptors hold silence, not a stale block). */
    memset(pcm, 0, sizeof(pcm));
    for (int blk = 0; blk < 20; blk++) {
        if (audio_play_write(pcm, AUDIO_BLOCK_FRAMES, 1000) != AUDIO_BLOCK_FRAMES) {
            err = ESP_ERR_INVALID_STATE;
            goto out;
        }
        const int64_t deadline = esp_timer_get_time() + 1000 * 1000;
        for (size_t got = 0; got < AUDIO_BLOCK_FRAMES;) {
            size_t frames = AUDIO_BLOCK_FRAMES - got;
            if (frames > AUDIO_CHUNK_FRAMES) {
                frames = AUDIO_CHUNK_FRAMES;
            }
            if (!read_raw(rx, raw, frames, deadline)) {
                err = ESP_ERR_INVALID_STATE;
                goto out;
            }
            got += frames;
        }
    }

    /* The burst: a linear 400 -> 3200 Hz chirp with a Hann window (no click, unambiguous peak).
     * It goes out during the first blocks of the capture loop, so the echo always lands inside
     * the captured window: the loop pairs capture block k with the write block of the same
     * iteration, exactly as the live path pairs a block with the reference ring. */
    float phase = 0.0f;
    for (int i = 0; i < PROBE_BURST; i++) {
        const float f = 400.0f + 2800.0f * (float)i / (float)PROBE_BURST;
        const float w = 0.5f - 0.5f * cosf(6.2831853f * (float)i / (float)(PROBE_BURST - 1));
        burst[i] = (int16_t)(sinf(phase) * w * (float)PROBE_AMP);
        phase += 6.2831853f * f / (float)AUDIO_SAMPLE_RATE;
        if (phase > 6.2831853f) {
            phase -= 6.2831853f;
        }
    }
    size_t sent = 0;
    for (size_t got = 0; got < PROBE_CAPTURE;) {
        for (int i = 0; i < AUDIO_BLOCK_FRAMES; i++) {
            pcm[i] = sent + (size_t)i < PROBE_BURST ? burst[sent + (size_t)i] : 0;
        }
        sent += AUDIO_BLOCK_FRAMES;
        if (audio_play_write(pcm, AUDIO_BLOCK_FRAMES, 1000) != AUDIO_BLOCK_FRAMES) {
            err = ESP_ERR_INVALID_STATE;
            goto out;
        }
        const int64_t deadline = esp_timer_get_time() + 1000 * 1000;
        size_t want = PROBE_CAPTURE - got;
        if (want > AUDIO_BLOCK_FRAMES) {
            want = AUDIO_BLOCK_FRAMES;
        }
        while (want) {
            size_t frames = want > AUDIO_CHUNK_FRAMES ? AUDIO_CHUNK_FRAMES : want;
            if (!read_raw(rx, raw, frames, deadline)) {
                err = ESP_ERR_INVALID_STATE;
                goto out;
            }
            for (size_t i = 0; i < frames; i++) {
                cap[got + i] = raw[i * AUDIO_SLOTS + AUDIO_SLOT_MIC];
            }
            got += frames;
            want -= frames;
        }
    }

    /* ref holds the newest PROBE_WINDOW written samples; pairing cap[j] with ref[j + DMAX - lag]
     * gives exactly the delay convention aec_ref_tail() uses for the live call. */
    aec_ref_tail(ref, PROBE_WINDOW, 0);
    long best_score = -1;
    int best_lag = 0;
    for (int lag = 0; lag <= AEC_DELAY_MAX; lag += PROBE_LAG_STEP) {
        long long dot = 0, e_mic = 0, e_ref = 0;
        const int16_t *r = ref + (AEC_DELAY_MAX - lag);
        for (size_t i = 0; i < PROBE_CAPTURE; i += 4) {     /* decimate: the chirp is low-pass */
            const long long m = cap[i] >> 3;
            const long long v = r[i] >> 3;
            dot += m * v;
            e_mic += m * m;
            e_ref += v * v;
        }
        const long long norm = (long long)sqrt((double)(e_mic | 1)) * (long long)sqrt((double)(e_ref | 1));
        const long score = norm > 0 ? (long)(dot * 100000 / norm) : 0;
        if (score > best_score) {
            best_score = score;
            best_lag = lag;
        }
    }
    /* Refine to one sample around the coarse peak. */
    const int lo = best_lag - PROBE_LAG_STEP > 0 ? best_lag - PROBE_LAG_STEP : 0;
    const int hi = best_lag + PROBE_LAG_STEP < AEC_DELAY_MAX ? best_lag + PROBE_LAG_STEP : AEC_DELAY_MAX;
    for (int lag = lo; lag <= hi; lag++) {
        long long dot = 0, e_mic = 0, e_ref = 0;
        const int16_t *r = ref + (AEC_DELAY_MAX - lag);
        for (size_t i = 0; i < PROBE_CAPTURE; i++) {
            const long long m = cap[i];
            const long long v = r[i];
            dot += m * v;
            e_mic += m * m;
            e_ref += v * v;
        }
        const double norm = sqrt((double)(e_mic | 1)) * sqrt((double)(e_ref | 1));
        const long score = norm > 0.0 ? (long)((double)dot * 100000.0 / norm) : 0;
        if (score > best_score) {
            best_score = score;
            best_lag = lag;
        }
    }
    *delay_samples = best_lag;
    printf("delay %d samples (%.1f ms), correlation %ld\n", best_lag,
           (double)best_lag * 1000.0 / (double)AUDIO_SAMPLE_RATE, best_score);

out:
    heap_caps_free(cap);
    heap_caps_free(ref);
    read_end();
    audio_play_stop();
    if (!was_running) {
        audio_stop();
    }
    return err;
}
