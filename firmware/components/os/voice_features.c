/* Feature frontend instances: 16 kHz mono int16 PCM -> 40 int8 values every 10 ms, exactly as in
 * training (docs/research/wakeword.md, «Что стоит на плате»).
 *
 * The frontend is the vendored esp-micro-speech-features v1.2.3 (components/micro_speech_features,
 * built with USE_ESP32): its window/FFT/filterbank/PCAN tables and scratch buffers are allocated
 * in PSRAM (~11.4 KB per instance), the FrontendState itself (~240 B) comes with the handle. No
 * mutable state is file-scope, so a caller can hold one instance for the wake word and one for
 * the call's stop word at the same time. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "frontend.h"
#include "frontend_util.h"

#include "voice_features.h"

#define VOICE_CHANNELS      40
#define VOICE_SAMPLES       160     /* 10 ms at 16 kHz */

#define VF_ALLOC_CAPS       (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

static const char *TAG = "voice_features";

struct vf {
    struct FrontendState state;
    bool bad_frame_logged;
};

/* The model input is int8 with scale 26/255 = 0.101960786 and zero point -128. The training
 * bench computes int8(data / scale + zp) with a truncating cast; for the unsigned raw feature
 * values that is (raw * 1275) / 3328 - 128 with integer division. Do not round: the ESPHome
 * formula (raw * 256 + 333) / 666 - 128 differs by +-1 for 282 of the 700 possible values. */
static int8_t feature_to_int8(uint16_t raw)
{
    int32_t q = (int32_t)(((uint32_t)raw * 1275u) / 3328u) - 128;
    if (q < -128) {
        q = -128;
    }
    if (q > 127) {
        q = 127;
    }
    return (int8_t)q;
}

/* The frontend keeps its big buffers in PSRAM; the handle is small but still asked of PSRAM so
 * the internal heap does not collect one per detector (fall back for builds without PSRAM). */
vf_t *vf_open(void)
{
    vf_t *vf = heap_caps_calloc(1, sizeof *vf, VF_ALLOC_CAPS);
    if (!vf) {
        vf = heap_caps_calloc(1, sizeof *vf, MALLOC_CAP_8BIT);
    }
    if (!vf) {
        ESP_LOGE(TAG, "frontend: no memory for the state");
        return NULL;
    }

    struct FrontendConfig cfg;
    FrontendFillConfigWithDefaults(&cfg);
    /* The training bench (pymicro-features 2.0.2) configuration. The defaults that differ are
     * the 25 ms window, 32 channels and PCAN off; everything else is spelled out so a frontend
     * change cannot silently alter the features. The remaining constants (Hann window and
     * filterbank 12-bit fixed point, 512-point FFT, 125/7500 Hz band) are compiled in. */
    cfg.window.size_ms = 30;
    cfg.window.step_size_ms = 10;
    cfg.filterbank.num_channels = VOICE_CHANNELS;
    cfg.filterbank.lower_band_limit = 125.0f;
    cfg.filterbank.upper_band_limit = 7500.0f;
    cfg.noise_reduction.smoothing_bits = 10;
    cfg.noise_reduction.even_smoothing = 0.025f;
    cfg.noise_reduction.odd_smoothing = 0.06f;
    cfg.noise_reduction.min_signal_remaining = 0.05f;
    cfg.pcan_gain_control.enable_pcan = 1;
    cfg.pcan_gain_control.strength = 0.95f;
    cfg.pcan_gain_control.offset = 80.0f;
    cfg.pcan_gain_control.gain_bits = 21;
    cfg.log_scale.enable_log = 1;
    cfg.log_scale.scale_shift = 6;

    if (!FrontendPopulateState(&cfg, &vf->state, 16000)) {
        ESP_LOGE(TAG, "frontend init failed (no memory)");
        FrontendFreeStateContents(&vf->state);
        heap_caps_free(vf);
        return NULL;
    }

    vf->bad_frame_logged = false;
    return vf;
}

void vf_close(vf_t *vf)
{
    if (!vf) {
        return;
    }
    FrontendFreeStateContents(&vf->state);
    heap_caps_free(vf);
}

bool vf_feed(vf_t *vf, const int16_t pcm160[160], int8_t out[40])
{
    if (!vf || pcm160 == NULL || out == NULL) {
        return false;
    }

    size_t read = 0;
    struct FrontendOutput frame = FrontendProcessSamples(&vf->state, pcm160, VOICE_SAMPLES, &read);
    /* With a 480-sample window and a 160-sample step every block is consumed whole and produces
     * at most one frame; anything else means the frontend config drifted. */
    if (read != VOICE_SAMPLES) {
        if (!vf->bad_frame_logged) {
            ESP_LOGW(TAG, "frontend consumed %u of %u samples", (unsigned)read,
                     (unsigned)VOICE_SAMPLES);
            vf->bad_frame_logged = true;
        }
        return false;
    }
    if (frame.size == 0) {
        return false;
    }
    if (frame.size != VOICE_CHANNELS || frame.values == NULL) {
        if (!vf->bad_frame_logged) {
            ESP_LOGW(TAG, "frontend returned %u channels", (unsigned)frame.size);
            vf->bad_frame_logged = true;
        }
        return false;
    }

    for (size_t i = 0; i < VOICE_CHANNELS; i++) {
        out[i] = feature_to_int8(frame.values[i]);
    }
    return true;
}
