/* Feature frontend instances: 16 kHz mono int16 PCM -> 40 int8 values every 10 ms, with exactly
 * the configuration the microWakeWord models were trained with (docs/research/wakeword.md,
 * «Что стоит на плате»).
 *
 * Every instance owns its own FrontendState and the ~11.4 KB of window/FFT/filterbank/PCAN/log
 * tables it allocates in PSRAM; two detectors (the wake word and the call's stop word) can run
 * side by side and reset independently. The int8 conversion (scale 26/255, zero point -128) is
 * part of the instance contract.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct vf vf_t;

/* Allocate the frontend and its tables (PSRAM). NULL when there is no memory. */
vf_t *vf_open(void);

/* Consume exactly 160 samples (10 ms) and write one 40-channel int8 frame. False when the
 * frontend is not running or the block did not produce a frame (a config drift, logged once). */
bool vf_feed(vf_t *vf, const int16_t pcm160[160], int8_t out[40]);

/* Free the tables and the instance; NULL is a no-op. */
void vf_close(vf_t *vf);
