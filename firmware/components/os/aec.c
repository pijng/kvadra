/*
 * ESP-SR AEC wrapper (docs/research/chatgpt-voice.md «AEC»).
 *
 * The plain AEC API (esp_aec.h: aec_create_from_config / aec_process / aec_destroy) is used, not
 * the AFE: the AFE would bring WakeNet/MultiNet into the picture and has its own reference and
 * VAD plumbing. ESP-SR's FD low-cost mode is linear filtering plus its own NLP, i.e. what a
 * full-duplex conversation needs; its frame is 32 ms (512 samples at 16 kHz).
 *
 * Frame adaptation: the uplink works in 20 ms (320 sample) blocks, the library in 32 ms frames.
 * Three small FIFOs (microphone, reference, output), PSRAM, absorb the mismatch: every block
 * slides through, and a frame is processed as soon as 512 samples of both inputs are queued. The
 * output FIFO is primed with one frame of silence at open, so the caller always gets exactly as
 * many samples as it feeds and the stream never stalls; the algorithmic latency is one frame.
 *
 * Reference: audio.c appends every sample accepted by i2s_channel_write() to a PSRAM ring, so the
 * reference includes the downlink, the call cues and the silence that keeps the TX DMA fed. The
 * wrapper pairs a captured block with the ring content D samples behind the newest written sample
 * (D = TX DMA queue + codec + acoustics; measured with `audio delay`). With AEC_REF_HW=1 the
 * caller instead passes ES7210 MIC3, the analog tap of the ES8311 output.
 *
 * Memory: the ring (16 KB), the FIFOs (~6.6 KB), the frame scratch (~3 KB) and the AEC instance
 * itself all request PSRAM; the create falls back to internal heap and finally to aec_create()
 * if the config path is unavailable. Nothing here allocates per block.
 *
 * CPU: the library runs on the caller's task (the assistant, prio 2, core 0); see the research
 * note for the documented cost per frame.
 */
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "esp_aec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "aec.h"

#define TAG "os.aec"

#define AEC_SAMPLE_RATE     16000
#define AEC_FRAME_MAX       512             /* FD/SR: 512 (32 ms), VOIP: 256 (16 ms) */
#define AEC_BLOCK_MAX       320             /* our uplink block: 20 ms */
#define AEC_FIFO_SAMPLES    (2 * AEC_FRAME_MAX + 3 * AEC_BLOCK_MAX)   /* 1600, PSRAM */
#define AEC_FILTER_LENGTH   4               /* ESP-SR recommendation */
#define AEC_ALLOC_CAPS      (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

/* Gain ramp between gate states: 10 ms at the 16 kHz processing rate. */
#define AEC_GATE_RAMP_SAMPLES (AEC_GATE_RAMP_MS * AEC_SAMPLE_RATE / 1000)   /* 160 */

/* ---- software reference ring: audio.c writes, the assistant and the probe read ---- */

static int16_t *s_ref_ring;
static uint32_t s_ref_pos;                  /* samples appended since init; wraps at 2^32 (74 h) */

esp_err_t aec_ref_init(void)
{
    if (s_ref_ring) {
        return ESP_OK;
    }
    s_ref_ring = heap_caps_aligned_alloc(16, AEC_REF_RING_SAMPLES * sizeof(int16_t), AEC_ALLOC_CAPS);
    if (!s_ref_ring) {
        ESP_LOGE(TAG, "no PSRAM for the reference ring (%d KB)",
                 (int)(AEC_REF_RING_SAMPLES * sizeof(int16_t) / 1024));
        return ESP_ERR_NO_MEM;
    }
    __atomic_store_n(&s_ref_pos, 0, __ATOMIC_RELEASE);
    ESP_LOGI(TAG, "reference ring %d samples (%d ms, PSRAM)",
             AEC_REF_RING_SAMPLES, AEC_REF_RING_SAMPLES * 1000 / AEC_SAMPLE_RATE);
    return ESP_OK;
}

void aec_ref_free(void)
{
    heap_caps_free(s_ref_ring);
    s_ref_ring = NULL;
}

void aec_ref_put(const int16_t *pcm, size_t n)
{
    if (!s_ref_ring || !pcm || !n) {
        return;
    }
    const uint32_t pos = __atomic_load_n(&s_ref_pos, __ATOMIC_RELAXED);
    for (size_t i = 0; i < n; i++) {
        s_ref_ring[(pos + (uint32_t)i) & (AEC_REF_RING_SAMPLES - 1)] = pcm[i];
    }
    __atomic_store_n(&s_ref_pos, pos + (uint32_t)n, __ATOMIC_RELEASE);
}

uint32_t aec_ref_pos(void)
{
    return __atomic_load_n(&s_ref_pos, __ATOMIC_ACQUIRE);
}

void aec_ref_tail(int16_t *out, size_t n, int delay)
{
    if (!out || !n) {
        return;
    }
    if (!s_ref_ring) {
        memset(out, 0, n * sizeof(out[0]));
        return;
    }
    const uint32_t pos = __atomic_load_n(&s_ref_pos, __ATOMIC_ACQUIRE);
    const uint32_t oldest = pos > AEC_REF_RING_SAMPLES ? pos - AEC_REF_RING_SAMPLES : 0;
    uint32_t end = pos;
    if (delay > 0) {
        /* Before the stream started (or beyond the 32-bit counter) the samples are unknown. */
        end = (uint32_t)delay > pos ? 0 : pos - (uint32_t)delay;
    }
    if (end < oldest) {
        end = oldest;
    }
    uint32_t start = end > n ? end - (uint32_t)n : 0;
    if (start < oldest) {
        start = oldest;
    }
    const size_t have = end > start ? (size_t)(end - start) : 0;
    if (have < n) {
        memset(out, 0, (n - have) * sizeof(out[0]));
    }
    for (size_t i = 0; i < have; i++) {
        out[n - have + i] = s_ref_ring[(start + (uint32_t)i) & (AEC_REF_RING_SAMPLES - 1)];
    }
}

/* ---- library wrapper (assistant task) ---- */

static aec_handle_t *s_aec;
static int s_frame;                         /* aec_get_chunksize() */
static int s_delay = AEC_DELAY_DEFAULT;

/* Adaptive residual-echo gate, one verdict per 20 ms block. */
static float s_log_c;                       /* log(c) --- the EMA lives in the log domain */
static float s_coupling = 1.0f;             /* c = out/ref, residual echo per unit reference */
static float s_dt_ratio = AEC_GATE_DT_RATIO; /* out/ref/c threshold: the call's barge sensitivity */
static bool s_ref_active;                   /* the gate's verdict on the current block */
static float s_echo_gain = 0.0316228f;      /* linear gain for AEC_GATE_ATTEN_DB */
static int s_tail_blocks;                   /* hangover blocks left after the reference drops */
static int s_dt_blocks;                     /* consecutive double-talk blocks */
static int s_burst_blocks;                  /* blocks since the current downlink burst began */
static bool s_burst_on;
static aec_gate_t s_gate = AEC_GATE_PASS;
static float s_gain = 1.0f;                 /* gain at the end of the previous block */
static float s_gain_target = 1.0f;
static float s_ramp_from = 1.0f;
static size_t s_ramp;                       /* samples into the current transition */
static uint32_t s_gate_echo;
static uint32_t s_gate_user;
static uint32_t s_gate_pass;

static int16_t *s_mic_fifo;
static int16_t *s_ref_fifo;
static int16_t *s_out_fifo;
static size_t s_mic_len;
static size_t s_ref_len;
static size_t s_out_len;

static int16_t *s_frame_mic;
static int16_t *s_frame_ref;
static int16_t *s_frame_out;

/* The last block before the echo gate, for the assistant's stop-word frontend (640 B). */
static int16_t s_raw[AEC_BLOCK_MAX];
static size_t s_raw_len;

static uint32_t s_st_ref;
static uint32_t s_st_mic;
static uint32_t s_st_out;
static uint32_t s_st_gate_out;
static uint32_t s_st_blocks;
static uint32_t s_erle_mic;
static uint32_t s_erle_out;
static uint32_t s_erle_blocks;

static uint32_t mean_abs(const int16_t *pcm, size_t n)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < n; i++) {
        sum += (uint32_t)(pcm[i] < 0 ? -pcm[i] : pcm[i]);
    }
    return n ? sum / (uint32_t)n : 0;
}

/* ---- adaptive residual-echo gate ---- */

static void gate_reset(void)
{
    s_log_c = 0.0f;
    s_coupling = 1.0f;
    s_ref_active = false;
    s_echo_gain = powf(10.0f, -(float)AEC_GATE_ATTEN_DB / 20.0f);
    s_tail_blocks = 0;
    s_dt_blocks = 0;
    s_burst_blocks = 0;
    s_burst_on = false;
    s_gate = AEC_GATE_PASS;
    s_gain = 1.0f;
    s_gain_target = 1.0f;
    s_ramp_from = 1.0f;
    s_ramp = AEC_GATE_RAMP_SAMPLES;
    s_gate_echo = s_gate_user = s_gate_pass = 0;
}

/* Classify one block and adapt the coupling. `residual` is the raw AEC output level (after the
 * library NLP, before our gate); the verdict is applied to the output afterwards. */
static void gate_block(uint32_t ref_level, uint32_t residual)
{
    /* Reference activity, with the hangover that covers the echo still ringing in the room.
     * The tail is counted before it is decremented, so a drop gives exactly TAIL_BLOCKS more. */
    bool ref_active;
    if (ref_level > AEC_GATE_REF_ACTIVE) {
        s_tail_blocks = AEC_GATE_TAIL_BLOCKS;
        ref_active = true;
    } else {
        ref_active = s_tail_blocks > 0;
        if (s_tail_blocks > 0) {
            s_tail_blocks--;
        }
    }

    /* A new downlink burst learns fast for its first second. Short gaps inside speech stay
     * inside the hangover, so they do not restart the burst. */
    if (!ref_active) {
        s_burst_on = false;
    } else if (!s_burst_on) {
        s_burst_on = true;
        s_burst_blocks = 0;
    }

    if (!ref_active) {
        s_dt_blocks = 0;
        s_gate = AEC_GATE_PASS;
    } else {
        /* Double talk: the residual is far above what the learned coupling predicts. */
        const bool dt = ref_level > 0 &&
                        (float)residual > s_dt_ratio * s_coupling * (float)ref_level;
        if (dt) {
            if (s_dt_blocks < AEC_GATE_DT_HOLD_BLOCKS) {
                s_dt_blocks++;
            }
        } else {
            s_dt_blocks = 0;
        }
        s_gate = s_dt_blocks >= AEC_GATE_DT_HOLD_BLOCKS ? AEC_GATE_USER : AEC_GATE_ECHO;
    }

    /* Learn c = out/ref only from blocks that really are residual echo: the reference must be
     * measurably playing (not just in its tail), the block must be classed echo, and the AEC
     * output must have caught up with this reference (LEARN_SKIP). A block that already shows
     * double-talk evidence (during the DT hold, before it is called user) must not teach the
     * coupling, or loud near-end speech would raise the threshold that is meant to detect it. */
    if (s_gate == AEC_GATE_ECHO && s_dt_blocks == 0 && ref_level > AEC_GATE_REF_ACTIVE &&
        s_burst_blocks >= AEC_GATE_LEARN_SKIP_BLOCKS && residual > 0) {
        const float ratio = (float)residual / (float)ref_level;
        const float alpha = s_burst_blocks < AEC_GATE_FAST_BLOCKS ? AEC_GATE_ALPHA_FAST
                                                                  : AEC_GATE_ALPHA_SLOW;
        s_log_c += alpha * (logf(ratio) - s_log_c);
        s_coupling = expf(s_log_c);
        if (s_coupling < AEC_GATE_COUPLING_MIN) {
            s_coupling = AEC_GATE_COUPLING_MIN;
            s_log_c = logf(s_coupling);
        } else if (s_coupling > AEC_GATE_COUPLING_MAX) {
            s_coupling = AEC_GATE_COUPLING_MAX;
            s_log_c = logf(s_coupling);
        }
    }

    s_ref_active = ref_active;
    if (ref_active && s_burst_blocks < AEC_GATE_FAST_BLOCKS) {
        s_burst_blocks++;
    }

    if (s_gate == AEC_GATE_ECHO) {
        s_gate_echo++;
    } else if (s_gate == AEC_GATE_USER) {
        s_gate_user++;
    } else {
        s_gate_pass++;
    }
}

/* Apply the verdict with an AEC_GATE_RAMP_MS linear gain ramp at every state change. */
static void gate_apply(int16_t *out, size_t n)
{
    const float target = s_gate == AEC_GATE_ECHO ? s_echo_gain : 1.0f;
    if (target != s_gain_target) {
        s_ramp_from = s_gain;               /* continue from wherever the last block ended */
        s_gain_target = target;
        s_ramp = 0;
    }
    for (size_t i = 0; i < n; i++) {
        float g = s_gain_target;
        if (s_ramp < AEC_GATE_RAMP_SAMPLES) {
            g = s_ramp_from + (s_gain_target - s_ramp_from) *
                (float)(s_ramp + 1) / (float)AEC_GATE_RAMP_SAMPLES;
            s_ramp++;
        }
        out[i] = (int16_t)lrintf((float)out[i] * g);
        s_gain = g;
    }
}

aec_gate_t aec_last_gate(void)
{
    return s_gate;
}

const int16_t *aec_raw_output(size_t *n)
{
    if (n) {
        *n = s_raw_len;
    }
    return s_raw_len ? s_raw : NULL;
}

bool aec_ref_active(void)
{
    return s_ref_active;
}

/* The assistant task sets this once per session from the barge_in setting, before the first
 * block; the value survives aec_flush() so a mid-call reset keeps the tuned sensitivity. */
void aec_set_gate_dt_ratio(float ratio)
{
    if (!(ratio >= 1.2f)) {
        ratio = 1.2f;               /* also catches NaN */
    } else if (ratio > 8.0f) {
        ratio = 8.0f;
    }
    s_dt_ratio = ratio;
}

static void clamp_delay(void)
{
    if (s_delay < 0) {
        s_delay = 0;
    } else if (s_delay > AEC_DELAY_MAX) {
        s_delay = AEC_DELAY_MAX;
    }
}

int aec_delay(void)
{
    return s_delay;
}

void aec_set_delay(int samples)
{
    s_delay = samples;
    clamp_delay();
}

int aec_frame_size(void)
{
    return s_frame;
}

/* ---- frame FIFOs: linear buffers with the remainder moved down (at most a frame, once per
 * 32 ms, so the copy is negligible and the code stays obvious) ---- */

static void fifo_push(int16_t *fifo, size_t *len, const int16_t *src, size_t n)
{
    if (!n || *len + n > AEC_FIFO_SAMPLES) {
        return;                             /* cannot happen in a paced call: never overflow */
    }
    memcpy(fifo + *len, src, n * sizeof(src[0]));
    *len += n;
}

static void fifo_pop(int16_t *fifo, size_t *len, size_t n)
{
    if (n >= *len) {
        *len = 0;
        return;
    }
    memmove(fifo, fifo + n, (*len - n) * sizeof(fifo[0]));
    *len -= n;
}

/* Copy n samples out and consume them; zero-fill if the FIFO is short (only before the one-frame
 * priming, which aec_open() does, so a normal call never sees it). */
static void fifo_take(int16_t *fifo, size_t *len, int16_t *out, size_t n)
{
    const size_t have = *len < n ? *len : n;
    memcpy(out, fifo, have * sizeof(fifo[0]));
    if (have < n) {
        memset(out + have, 0, (n - have) * sizeof(out[0]));
    }
    fifo_pop(fifo, len, n);
}

static void fifo_reset(void)
{
    s_mic_len = s_ref_len = s_out_len = 0;
}

static void free_buffers(void)
{
    heap_caps_free(s_mic_fifo);
    heap_caps_free(s_ref_fifo);
    heap_caps_free(s_out_fifo);
    heap_caps_free(s_frame_mic);
    heap_caps_free(s_frame_ref);
    heap_caps_free(s_frame_out);
    s_mic_fifo = s_ref_fifo = s_out_fifo = NULL;
    s_frame_mic = s_frame_ref = s_frame_out = NULL;
    fifo_reset();
}

esp_err_t aec_open(int delay_samples)
{
    s_delay = delay_samples;
    clamp_delay();
    if (s_aec) {
        return ESP_OK;
    }

    aec_config_t cfg = {
        .mic_num = 1,
        .ref_num = 1,
        .out_num = 1,
        .filter_length = AEC_FILTER_LENGTH,
        .sample_rate = AEC_SAMPLE_RATE,
        .caps = AEC_ALLOC_CAPS,
        .mode = AEC_MODE_FD_LOW_COST,       /* linear + NLP: full-duplex conversation */
        .nlp_level = AEC_NLP_LEVEL_AGGR,
    };
    const char *mem = "psram";
    s_aec = aec_create_from_config(&cfg);
    if (!s_aec) {
        cfg.caps = MALLOC_CAP_8BIT;         /* some builds only honour the default heap */
        s_aec = aec_create_from_config(&cfg);
        mem = "internal";
    }
    if (!s_aec) {
        s_aec = aec_create(AEC_SAMPLE_RATE, AEC_FILTER_LENGTH, 1, AEC_MODE_FD_LOW_COST);
        mem = "internal (legacy create)";
    }
    if (!s_aec) {
        ESP_LOGE(TAG, "aec_create failed");
        return ESP_ERR_NO_MEM;
    }

    s_frame = aec_get_chunksize(s_aec);
    if (s_frame <= 0 || s_frame > AEC_FRAME_MAX) {
        ESP_LOGE(TAG, "unexpected frame size %d", s_frame);
        aec_destroy(s_aec);
        s_aec = NULL;
        return ESP_ERR_INVALID_STATE;
    }

    const size_t bytes = AEC_FIFO_SAMPLES * sizeof(int16_t);
    s_mic_fifo = heap_caps_aligned_alloc(16, bytes, AEC_ALLOC_CAPS);
    s_ref_fifo = heap_caps_aligned_alloc(16, bytes, AEC_ALLOC_CAPS);
    s_out_fifo = heap_caps_aligned_alloc(16, bytes, AEC_ALLOC_CAPS);
    s_frame_mic = heap_caps_aligned_alloc(16, (size_t)s_frame * sizeof(int16_t), AEC_ALLOC_CAPS);
    s_frame_ref = heap_caps_aligned_alloc(16, (size_t)s_frame * sizeof(int16_t), AEC_ALLOC_CAPS);
    s_frame_out = heap_caps_aligned_alloc(16, (size_t)s_frame * sizeof(int16_t), AEC_ALLOC_CAPS);
    if (!s_mic_fifo || !s_ref_fifo || !s_out_fifo || !s_frame_mic || !s_frame_ref || !s_frame_out) {
        ESP_LOGE(TAG, "no PSRAM for the frame FIFOs");
        free_buffers();
        aec_destroy(s_aec);
        s_aec = NULL;
        return ESP_ERR_NO_MEM;
    }
    fifo_reset();
    gate_reset();

    /* Prime the FIFOs with one frame of silence and run it, so the output FIFO already holds a
     * frame when the call starts and every later block yields exactly its own length. */
    memset(s_frame_mic, 0, (size_t)s_frame * sizeof(int16_t));
    memset(s_frame_ref, 0, (size_t)s_frame * sizeof(int16_t));
    fifo_push(s_mic_fifo, &s_mic_len, s_frame_mic, (size_t)s_frame);
    fifo_push(s_ref_fifo, &s_ref_len, s_frame_ref, (size_t)s_frame);
    aec_process(s_aec, s_frame_mic, s_frame_ref, s_frame_out);
    fifo_push(s_out_fifo, &s_out_len, s_frame_out, (size_t)s_frame);
    memset(s_frame_mic, 0, (size_t)s_frame * sizeof(int16_t));
    memset(s_frame_ref, 0, (size_t)s_frame * sizeof(int16_t));

    s_st_ref = s_st_mic = s_st_out = s_st_gate_out = s_st_blocks = 0;
    s_erle_mic = s_erle_out = s_erle_blocks = 0;

    char *desc = aec_get_config_string(s_aec);
    ESP_LOGI(TAG, "aec %s, frame %d samples (%d ms), delay %d samples (%.1f ms), "
             "echo gate %d dB, dt %.1fx", desc ? desc : "FD_LOW_COST", s_frame,
             s_frame * 1000 / AEC_SAMPLE_RATE, s_delay,
             (double)s_delay * 1000.0 / AEC_SAMPLE_RATE, AEC_GATE_ATTEN_DB,
             (double)s_dt_ratio);
    ESP_LOGI(TAG, "aec memory: instance in %s, FIFOs %d B x3 + frame %d B x3 (PSRAM)",
             mem, (int)bytes, (int)((size_t)s_frame * sizeof(int16_t)));
    return ESP_OK;
}

void aec_flush(void)
{
    fifo_reset();
    gate_reset();
    s_raw_len = 0;                          /* a new call has no previous block */
    if (s_aec && s_frame > 0) {
        /* Re-prime after a flush so the next block still yields its own length. */
        memset(s_frame_mic, 0, (size_t)s_frame * sizeof(int16_t));
        memset(s_frame_ref, 0, (size_t)s_frame * sizeof(int16_t));
        fifo_push(s_mic_fifo, &s_mic_len, s_frame_mic, (size_t)s_frame);
        fifo_push(s_ref_fifo, &s_ref_len, s_frame_ref, (size_t)s_frame);
        aec_process(s_aec, s_frame_mic, s_frame_ref, s_frame_out);
        fifo_push(s_out_fifo, &s_out_len, s_frame_out, (size_t)s_frame);
    }
}

void aec_close(void)
{
    if (!s_aec) {
        return;
    }
    free_buffers();
    aec_destroy(s_aec);
    s_aec = NULL;
    s_frame = 0;
    s_raw_len = 0;
    ESP_LOGI(TAG, "aec closed");
}

size_t aec_process_block(const int16_t *mic, const int16_t *ref, size_t n, int16_t *out)
{
    if (!mic || !ref || !out || !n || n > AEC_BLOCK_MAX) {
        return 0;
    }
    if (!s_aec) {
        memcpy(out, mic, n * sizeof(out[0]));   /* no AEC: never lose the uplink */
        memcpy(s_raw, out, n * sizeof(s_raw[0]));
        s_raw_len = n;
        return n;
    }

    const uint32_t ref_level = mean_abs(ref, n);
    const uint32_t mic_level = mean_abs(mic, n);
    fifo_push(s_mic_fifo, &s_mic_len, mic, n);
    fifo_push(s_ref_fifo, &s_ref_len, ref, n);

    while (s_mic_len >= (size_t)s_frame && s_ref_len >= (size_t)s_frame &&
           s_out_len + (size_t)s_frame <= AEC_FIFO_SAMPLES) {
        memcpy(s_frame_mic, s_mic_fifo, (size_t)s_frame * sizeof(int16_t));
        memcpy(s_frame_ref, s_ref_fifo, (size_t)s_frame * sizeof(int16_t));
        aec_process(s_aec, s_frame_mic, s_frame_ref, s_frame_out);
        fifo_pop(s_mic_fifo, &s_mic_len, (size_t)s_frame);
        fifo_pop(s_ref_fifo, &s_ref_len, (size_t)s_frame);
        fifo_push(s_out_fifo, &s_out_len, s_frame_out, (size_t)s_frame);
    }
    fifo_take(s_out_fifo, &s_out_len, out, n);

    /* Keep the pre-gate block for the stop-word frontend (the gate would suppress exactly the
     * echo it wants gone, but it must not see the 30 dB attenuation either). */
    memcpy(s_raw, out, n * sizeof(s_raw[0]));
    s_raw_len = n;

    const uint32_t residual = mean_abs(out, n);    /* raw AEC output, before the gate */
    gate_block(ref_level, residual);
    gate_apply(out, n);

    const uint32_t out_level = mean_abs(out, n);
    s_st_ref += ref_level;
    s_st_mic += mic_level;
    s_st_out += residual;                          /* raw: what the AEC itself left */
    s_st_gate_out += out_level;                    /* delivered: what the uplink gets */
    s_st_blocks++;
    if (ref_level > AEC_GATE_REF_ACTIVE) {
        s_erle_mic += mic_level;
        s_erle_out += residual;                    /* AEC quality, not the gate's doing */
        s_erle_blocks++;
    }
    return n;
}

void aec_stats_take(aec_stats_t *st)
{
    if (!st) {
        return;
    }
    memset(st, 0, sizeof(*st));
    st->blocks = s_st_blocks;
    st->erle_blocks = s_erle_blocks;
    st->gate_echo = s_gate_echo;
    st->gate_user = s_gate_user;
    st->gate_pass = s_gate_pass;
    st->coupling = s_coupling;
    if (s_st_blocks) {
        st->ref = s_st_ref / s_st_blocks;
        st->mic = s_st_mic / s_st_blocks;
        st->out = s_st_out / s_st_blocks;
        st->gate_out = s_st_gate_out / s_st_blocks;
    }
    if (s_erle_blocks) {
        const uint32_t mic = s_erle_mic / s_erle_blocks;
        const uint32_t out = s_erle_out / s_erle_blocks;
        if (out > 0 && mic > 0) {
            const float db = 20.0f * log10f((float)mic / (float)out);
            st->erle_db = db < 0.0f ? 0.0f : db > 100.0f ? 100.0f : db;
        }
    }
    s_st_ref = s_st_mic = s_st_out = s_st_gate_out = s_st_blocks = 0;
    s_erle_mic = s_erle_out = s_erle_blocks = 0;
    s_gate_echo = s_gate_user = s_gate_pass = 0;
}
