/*
 * Acoustic echo cancellation for the voice call: the ESP-SR AEC wrapper and the software
 * reference (the exact samples sent to the DAC, kept in a PSRAM ring by audio.c).
 *
 * The microphone of the board hears the speaker, so without cancellation ChatGPT's own voice
 * goes back to the relay and both the server VAD and the local barge-in detector treat it as the
 * user talking. The AEC removes the playback from the capture; the near-end result is what the
 * relay receives and what the barge-in/activity detectors look at.
 *
 * docs/research/chatgpt-voice.md «AEC» has the library facts, the memory/CPU figures and the
 * calibration procedure (`audio delay`).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* Reference source. 0 (default): software — the samples actually written by audio_play_write()
 * (downlink + call cues + the silence that keeps the DMA fed), in a PSRAM ring, paired with the
 * capture at a measured delay D. 1: hardware — ES7210 MIC3, the analog tap of the ES8311 output
 * through the board's AEC network. `audio ref` measured the tap at 1.8 mean |x| against 142 on
 * MIC1, so the software path is the default; the hardware one is kept for evaluation. */
#ifndef AEC_REF_HW
#define AEC_REF_HW 0
#endif

/* Playback -> capture delay D in samples, counted back from the newest written sample to the
 * sample paired with the newest captured one: TX DMA queue (3 x 10 ms) + codec + acoustics.
 * Measure it with `audio delay` and override with the `aec_delay` assist config key. */
#if AEC_REF_HW
#define AEC_DELAY_DEFAULT 32            /* the analog tap is ahead of the speaker path */
#else
/* 4 ms: must not exceed the real lag (a reference newer than the echo cannot be modelled); the
 * board measured 119..183 samples with `audio delay`, the 128 ms AEC filter covers the rest */
#define AEC_DELAY_DEFAULT 64
#endif
#define AEC_DELAY_MAX 2048              /* 128 ms: the largest lag the probe searches */

/* Adaptive residual-echo gate (replaces the simple NLP). On this board the speaker sits close
 * to the microphone and ESP-SR's FD low-cost NLP leaves only 7..14 dB ERLE (the echo in the AEC
 * output is as loud as, or louder than, the reference), so the server still hears itself. Per
 * 20 ms block, on the AEC output and before the digital gain:
 *   - the reference is active while its mean |x| exceeds AEC_GATE_REF_ACTIVE, plus
 *     AEC_GATE_ECHO_TAIL_MS of hangover for the echo still in the room;
 *   - the coupling c = out/ref of the residual is learned as a log-domain EMA on echo blocks
 *     (fast for the first second of a downlink burst, then slow);
 *   - sustained double talk (out > dt_ratio x c x ref for AEC_GATE_DT_HOLD_MS) is the user:
 *     the block passes at 0 dB; otherwise, while the reference is active, the block is
 *     echo and is attenuated by AEC_GATE_ATTEN_DB. dt_ratio defaults to AEC_GATE_DT_RATIO
 *     and aec_set_gate_dt_ratio() lets the assistant map the barge_in slider onto it;
 *   - an AEC_GATE_RAMP_MS gain ramp joins the two states, so transitions do not click.
 * The gate runs inside aec_process_block(), so the uplink, barge-in and call_activity all see
 * the gated signal. */
#define AEC_GATE_REF_ACTIVE 64          /* mean |x| of the reference block: playback present */
#define AEC_GATE_ECHO_TAIL_MS 200       /* keep gating this long after the reference drops */
#define AEC_GATE_ATTEN_DB 30
#define AEC_GATE_DT_RATIO 3.0f          /* out above this x c x ref is near-end speech */
#define AEC_GATE_DT_HOLD_MS 120
#define AEC_GATE_ALPHA_FAST 0.20f       /* coupling EMA, first second of a downlink burst */
#define AEC_GATE_ALPHA_SLOW 0.05f
#define AEC_GATE_FAST_MS 1000
#define AEC_GATE_COUPLING_MIN 0.05f
#define AEC_GATE_COUPLING_MAX 4.0f
#define AEC_GATE_RAMP_MS 10
/* The AEC output lags the reference by ~2 frames (32 ms each) after playback starts; learning
 * the coupling before the pipeline is full would see silence and drive c to its floor. */
#define AEC_GATE_LEARN_SKIP_MS 80

/* Derived counts over the 20 ms uplink block. */
#define AEC_GATE_BLOCK_MS 20
#define AEC_GATE_TAIL_BLOCKS (AEC_GATE_ECHO_TAIL_MS / AEC_GATE_BLOCK_MS)      /* 10 */
#define AEC_GATE_DT_HOLD_BLOCKS (AEC_GATE_DT_HOLD_MS / AEC_GATE_BLOCK_MS)      /* 6 */
#define AEC_GATE_FAST_BLOCKS (AEC_GATE_FAST_MS / AEC_GATE_BLOCK_MS)            /* 50 */
#define AEC_GATE_LEARN_SKIP_BLOCKS (AEC_GATE_LEARN_SKIP_MS / AEC_GATE_BLOCK_MS) /* 4 */

/* Verdict for one block, also reported per interval. */
typedef enum {
    AEC_GATE_PASS = 0,                  /* reference idle: block untouched */
    AEC_GATE_ECHO,                      /* residual echo: block attenuated */
    AEC_GATE_USER,                      /* double talk: block passed at 0 dB */
} aec_gate_t;

/* Statistics over one logging interval (5 s of a call). Levels are mean |x| per 20 ms block,
 * averaged over the interval; ERLE counts only the blocks with the reference playing and is
 * measured on the raw AEC output, before the gate (the same signal as `out`). */
typedef struct {
    uint32_t blocks;                    /* blocks in the interval */
    uint32_t ref;                       /* reference level */
    uint32_t mic;                       /* microphone level (AEC input) */
    uint32_t out;                       /* raw AEC output level (before the gate) */
    uint32_t gate_out;                  /* delivered AEC output level (after the gate) */
    uint32_t erle_blocks;               /* blocks with the reference active */
    float erle_db;                      /* 20 log10(mic/out) over those blocks, 0 when none */
    uint32_t gate_echo;                 /* blocks the gate classed as echo */
    uint32_t gate_user;                 /* blocks passed as double talk */
    uint32_t gate_pass;                 /* blocks with the reference idle */
    float coupling;                     /* current out/ref coupling estimate */
} aec_stats_t;

/* ---- library wrapper (assistant task) ---- */

/* Create the ESP-SR AEC (16 kHz, 1 mic, 1 reference, FD low-cost = 32 ms frames), the frame
 * FIFOs and the frame scratch, all in PSRAM, and set the delay. Idempotent. */
esp_err_t aec_open(int delay_samples);
void aec_close(void);
/* Drop the history of a previous call (new session, new playback start). */
void aec_flush(void);

int aec_delay(void);
void aec_set_delay(int samples);
int aec_frame_size(void);               /* 512 for FD/SR (32 ms), 256 for VOIP (16 ms) */

/* Feed one block of n (<= 320) microphone samples and its reference, and write n AEC output
 * samples to out. The wrapper absorbs the frame-length difference with small FIFOs (no
 * per-block allocation, no dropped block): a 512-sample frame is formed from 20 ms blocks. */
size_t aec_process_block(const int16_t *mic, const int16_t *ref, size_t n, int16_t *out);

/* Verdict for the block aec_process_block() just handled. The caller keeps the echo blocks out
 * of barge-in and the activity event (their 30 dB residual can still sit above those levels). */
aec_gate_t aec_last_gate(void);

/* The block aec_process_block() just produced before the echo gate: the user's voice with the
 * echo reduced but not suppressed, i.e. what the stop-word detector wants. Returns the samples
 * (owned by aec.c, valid until the next block or aec_flush/aec_close) and their count in *n, or
 * NULL before the first block of a session. */
const int16_t *aec_raw_output(size_t *n);

/* Whether the block just handled had the reference active (playing, word or tail). The
 * assistant uses it to run barge-in only while the downlink is actually sounding. */
bool aec_ref_active(void);

/* Double-talk threshold (out > ratio x coupling x ref => near-end speech). The assistant maps the
 * barge_in setting onto it once per session: 0 -> 5.0 (least sensitive), 100 -> 1.8. */
void aec_set_gate_dt_ratio(float ratio);

/* Snapshot the interval counters and reset them; erle_db is computed here. */
void aec_stats_take(aec_stats_t *st);

/* ---- software reference ring (audio.c writes, anywhere reads) ---- */

#define AEC_REF_RING_SAMPLES 8192       /* 512 ms at 16 kHz, PSRAM (16 KB) */

/* Allocate/free the ring. Called when the I2S port opens/closes; both are idempotent and every
 * other entry point below is a no-op or zero-fills while the ring is absent. */
esp_err_t aec_ref_init(void);
void aec_ref_free(void);

/* Append samples that were accepted by i2s_channel_write(): the reference must be what the codec
 * actually received, not what a caller intended to play. */
void aec_ref_put(const int16_t *pcm, size_t n);

/* Copy the n samples that end delay samples before the newest written one (mic/capture position
 * pairing; see AEC_DELAY_DEFAULT). Zero-fills whatever history the ring does not hold yet. */
void aec_ref_tail(int16_t *out, size_t n, int delay);

/* Number of samples written into the ring since it was created (may wrap; only differences and
 * the delay offset are meaningful). */
uint32_t aec_ref_pos(void);
