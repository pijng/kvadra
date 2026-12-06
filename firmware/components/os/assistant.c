/*
 * Voice assistant session over the relay (docs/research/chatgpt-voice.md §8).
 *
 * The board cannot terminate WebRTC (TLS fingerprint, RAM), so a relay on the user's VPS is the
 * WebRTC peer; this service speaks a small protocol with it over one pinned-certificate WSS:
 *
 *   board -> relay  hello JSON once, then PCM16 LE 16 kHz mono, 20 ms (640 B) frames, always
 *   relay -> board  PCM16 LE 16 kHz mono, 20 ms frames, paced in real time, and state/error JSON
 *   board -> relay  {"type":"stop_speaking"} (barge-in), {"type":"end"} (hang up)
 *
 * Threading: one resident assistant task (prio 2, core 0) owns the session — it reads the
 * microphone, sends frames, drains the WebSocket and turns barge-in requests into actions — and
 * sleeps on a task notification while there is no call. A second playback task (prio 6, core 0)
 * turns the received frames into I2S writes: audio_play_write() blocks while the TX DMA is full,
 * so one 20 ms block per call paces the downlink without a clock; it preempts the assistant only
 * for the moment a block is due and runs off the UI core. A third task (assist.stop, prio 1,
 * core 1) runs the Stop model on a PSRAM ring of the pre-gate AEC output, so the inference never
 * holds up the 50 blocks/s uplink; it reports a detection through one atomic flag. The tasks
 * share the 1 s jitter ring (assistant writes, playback reads) and the 400 ms stop ring
 * (assistant writes, stop reads), the cue flags and a few atomics; the state is one atomic int
 * plus a bus event.
 *
 * Call start/stop: assistant_start() refuses at once (ESP_ERR_INVALID_STATE, no task, no state
 * change) while OS_SETTING_ASSISTANT is off; otherwise it reads the relay settings (NVS, on the
 * caller) and hands the request to the service task; assistant_stop() only raises a flag. The
 * service task sends "end", plays hangup.pcm to the end, frees the session and publishes idle. A
 * start requested while the previous session is still tearing down is queued and begins when that
 * teardown ends, so the UI task (andromeda create/destroy) never waits. The wake word service is
 * paused for the whole call (voice_pause), so the call has the only capture reader and the uplink
 * keeps its full 50 blocks/s (audio_read splits the stream between concurrent readers).
 *
 * Barge-in has two triggers. While the downlink plays, the echo gate's double-talk verdict (the
 * barge_in slider, 0..100, 0 = off = default) and the microWakeWord «Stop» model (fed the AEC
 * output before the gate, wake_model.h) both end the answer through barge_action(): stop_speaking
 * to the relay, a flush request and an 800 ms mute request, back to listening. barge_action()
 * only posts atomics: the playback task (the sole TX owner) performs the ring reset and the
 * audio_play_stop()/audio_play_start() pair itself, because the assistant task must never wait
 * on s_tx_lock inside the prio-2 call loop. The stop word is always active; detections are
 * ignored while a call cue is playing and for 300 ms after it.
 *
 * Call cues: connected.pcm is mixed into the playback stream (summed with the downlink, saturated)
 * for its whole 1.5 s starting at the first listening state, so it is heard even while the relay
 * has not sent a frame yet; hangup.pcm plays when a connected session ends (relay ended/error/
 * close or the user stop). Both are embedded from firmware/assets/sounds and read straight from
 * flash; they never go to the relay. The playback task drains the hangup cue before it exits and
 * the teardown waits for that, so quitting the app cannot cut it.
 *
 * Memory: the task stacks, the jitter ring, the stop ring, the text assembly buffer and the
 * config copies are in PSRAM. No PSRAM-stack task here calls NVS/FATFS/partition/OTA or spi_flash:
 * the relay settings are read on the caller (assistant_start) and the volume is cached by
 * audio.c. Internal RAM cost is the task control blocks and the mutexes.
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aec.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "os_internal.h"
#include "voice_features.h"
#include "voice_model.h"
#include "wake_model.h"

/* The stop model from components/os/CMakeLists.txt EMBED_FILES (target_add_binary_data). */
extern const uint8_t stop_model_start[] STOP_MODEL_START_SYMBOL;
extern const uint8_t stop_model_end[] STOP_MODEL_END_SYMBOL;

#define TAG                 "os.assist"

#define SAMPLE_RATE         16000
#define BLOCK_SAMPLES       320                 /* 20 ms at 16 kHz */
#define BLOCK_MS            20
#define BLOCK_BYTES         (BLOCK_SAMPLES * 2)
#define JBUF_BYTES          (50 * BLOCK_BYTES)  /* 1 s of downlink audio, PSRAM */
#define JBUF_BLOCKS_MAX     (JBUF_BYTES / BLOCK_BYTES)
#define JBUF_PREFILL_BYTES  (8 * BLOCK_BYTES)   /* 160 ms: the latency target */
#define JBUF_HIGH_MS        320                 /* above this the ring is congested */
#define JBUF_LOW_MS         200                 /* drop down to this ... */
#define JBUF_HIGH_US        500000              /* ... after this long above JBUF_HIGH_MS */
#define DL_LOG_US           (5 * 1000 * 1000)   /* one downlink line per 5 s of a call */
#define TEXT_MAX            2048                /* one relay JSON message, assembled from chunks */
#define HELLO_EXTRA         256
#define HANGUP_WAIT_MS      2000                /* teardown bound: hangup.pcm is ~1.6 s */

/* Local call cues: raw PCM16 LE 16 kHz mono from firmware/assets/sounds, kept in flash by the
 * EMBED_FILES lines in CMakeLists.txt — the playback task reads them in place, no RAM copy. */
extern const uint8_t _binary_connected_pcm_start[] asm("_binary_connected_pcm_start");
extern const uint8_t _binary_connected_pcm_end[] asm("_binary_connected_pcm_end");
extern const uint8_t _binary_hangup_pcm_start[] asm("_binary_hangup_pcm_start");
extern const uint8_t _binary_hangup_pcm_end[] asm("_binary_hangup_pcm_end");

#define ASSIST_STACK        8192                /* PSRAM: cJSON, the hello buffer, the loop */
#define PLAY_STACK          6144                /* PSRAM: 3 x 20 ms blocks + one I2S write */
#define ASSIST_PRIO         2                   /* same as voice/power/net, below the UI and BT */
#define PLAY_PRIO           6                   /* above assist/voice/net/BT, below Wi-Fi */
#define ASSIST_CORE         0                   /* the UI runs on core 1 */

/* Speech activity for the app while the wake word service is paused (see voice_pause): the same
 * scale and period as voice.c, computed on the AEC output so the assistant's own voice does not
 * keep andromeda's quiet timer alive. */
#define ACTIVITY_MIN        8                   /* mean |sample|: digital-silence guard */
#define ACTIVITY_PERIOD_US  250000              /* at most ~4 events per second of speech */

/* Uplink digital gain: mic_gain_db (0..36, default 24) boosts the captured block before it goes to
 * the relay. The ES7210 PGA alone (24 dB) leaves speech near -60 dBFS, far below what the server
 * VAD needs. The gain applies to the send copy only, so barge-in keeps its raw scale. */
#define MIC_GAIN_DB_DEFAULT 24                  /* the same default as assistant_setup.c */
#define MIC_GAIN_DB_MAX     36
#define GAIN_Q8_ONE         256                 /* linear gain in Q8: 256 = 0 dB */
#define LIMIT_KNEE          16384               /* soft limiter knee, -6 dBFS */
#define UPLINK_LOG_US       (5 * 1000 * 1000)   /* one uplink level line per 5 s of a call */

#define READ_TIMEOUT_MS     100
#define CONNECT_TIMEOUT_US  (20 * 1000 * 1000)  /* TCP/TLS/handshake */
#define STATE_TIMEOUT_US    (20 * 1000 * 1000)  /* first state after hello (WebRTC setup) */

#define RELAY_URL_CAP       192
#define RELAY_KEY_CAP       129
#define RELAY_CERT_CAP      4097
#define COOKIE_CAP          4097
#define VOICE_CAP           32
#define LANGUAGE_CAP        16

/* Barge-in: the echo gate already separates the user from ChatGPT's own voice, so the verdict
 * itself is the detector. While the downlink plays (reference active), BARGE_USER_MS of USER
 * blocks inside a BARGE_WINDOW_MS window (one echo/pass gap tolerated) is a barge-in. After the
 * stop, arriving downlink is discarded for BARGE_MUTE_MS or until the relay leaves speaking,
 * whichever comes first, so the audio already in flight is not played.
 * The stop word is a second, independent trigger (see below): barge_in = 0 (the default) turns
 * this level detector off, the stop word stays active. */
#define BARGE_USER_MS       200
#define BARGE_WINDOW_MS     300
#define BARGE_MUTE_MS       800
#define BARGE_USER_BLOCKS   (BARGE_USER_MS / BLOCK_MS)      /* 10 */
#define BARGE_WINDOW_BLOCKS (BARGE_WINDOW_MS / BLOCK_MS)    /* 15 */
#define BARGE_MUTE_TICKS    (BARGE_MUTE_MS / 10)            /* in 10 ms ticks */

/* Stop word: the microWakeWord «Stop» model (wake_model.h) on the AEC output, in parallel with
 * the call. One inference per 30 ms (three feature frames), the mean of STOP_MODEL_WINDOW
 * probabilities against STOP_MODEL_CUTOFF. The streaming state needs a second of audio before it
 * is meaningful (warm-up after open and after every reset) and a detection costs the model a
 * reset plus 1.5 s of cool-off. A detection acts as barge-in only while ChatGPT is audible
 * (state SPEAKING, reference active or downlink still queued). The detector is always on: it is
 * not tied to the barge_in slider.
 *
 * It runs on its own task (core 1, prio 1 — below the UI) fed through a PSRAM ring of the
 * pre-gate AEC output: the prio-2 assistant loop must not spend its budget on the inference.
 * The ring holds 400 ms, well above the 30 ms inference cadence, so a scheduling delay on the
 * UI core does not lose audio; on overflow the oldest block is dropped and counted. */
#define STOP_FEED_SAMPLES       160                 /* one frontend step: 10 ms */
#define STOP_WARMUP_INFERENCES  34                  /* 1.02 s at one inference per 30 ms */
#define STOP_COOLDOWN_INFERENCES 50                 /* 1.5 s */
#define STOP_LOG_US             (5 * 1000 * 1000)   /* one stop-word line per 5 s of a call */
#define STOP_RING_BLOCKS        20                  /* 400 ms of raw AEC output, PSRAM */
#define STOP_RING_SAMPLES       (STOP_RING_BLOCKS * BLOCK_SAMPLES)
#define STOP_TASK_STACK         8192                /* PSRAM: frontend + TFLM interpreter */
#define STOP_TASK_PRIO          1                   /* below the UI tasks on core 1 */
#define STOP_TASK_CORE          1

/* The connected/hangup cue leaks through the AEC (the reference is the mixed stream), so a
 * detection while it plays, and for CUE_GUARD_TAIL_MS after it ends, is not the user. */
#define CUE_GUARD_TAIL_MS       300
#define CUE_GUARD_TAIL_TICKS    (CUE_GUARD_TAIL_MS / 10)

/* Session config, read on the caller (NVS) and handed to the service task. A request that
 * arrives while the previous session is tearing down waits in s_pending, so it never shares the
 * buffers the ending session still owns. */
typedef struct {
    char *url;
    char *key;
    char *cert;
    char *cookie;
    char *voice;
    char *lang;
    int barge;
    int gain_db;
    int32_t gain_q8;
    int aec_delay;                  /* playback -> capture delay in samples (software reference) */
} assist_cfg_t;

static volatile bool s_session;                 /* a session is owned: running or tearing down */
static volatile bool s_stop_req;                /* the caller asked the session to end */
static volatile bool s_run;                     /* the session loop may run */
static volatile bool s_pb_run;
static volatile bool s_pb_error;                /* the playback task could not start the TX path */
static TaskHandle_t s_task;                     /* the resident service task */
static TaskHandle_t s_pb_task;
static volatile int s_state = OS_ASSIST_IDLE;
static volatile int s_ws_id = -1;

/* 10 ms monotonic ticks: the cross-task mute/cue deadlines are 32-bit atomics (lock-free on the
 * Xtensa), which a 64-bit microsecond value would not be. They wrap after ~497 days. */
static inline uint32_t now_ticks(void)
{
    return (uint32_t)(esp_timer_get_time() / 10000);
}

/* Serialises start/stop and the idle decision; the service task takes it between sessions. */
static portMUX_TYPE s_gate_mux = portMUX_INITIALIZER_UNLOCKED;
static StaticSemaphore_t s_gate_buf;
static SemaphoreHandle_t s_gate;

static assist_cfg_t *volatile s_pending;        /* a start request not yet picked up */
static assist_cfg_t *s_cfg;                     /* service task: the running session's config */

static SemaphoreHandle_t s_jlock;               /* the jitter ring */
static uint8_t *s_jbuf;
static size_t s_jbuf_used;
static size_t s_jbuf_tail;

static char *s_text;                            /* incoming JSON, assembled from text chunks */
static size_t s_text_len;

static int s_mic_gain_db;                       /* mic_gain_db in force for this session */
static int32_t s_mic_gain_q8 = GAIN_Q8_ONE;     /* the same as linear gain, Q8 */
static int64_t s_up_log_at;                     /* level log cadence */
static uint32_t s_up_sum;                       /* mean |x| of what the relay received */
static uint32_t s_up_blocks;

/* Downlink counters: the assistant task and the playback task both add, the playback task
 * snapshots and resets them once per DL_LOG_US (atomics, an advisory log). */
static uint32_t s_dl_bytes_in;
static uint32_t s_dl_bytes_drop;
static uint32_t s_dl_frames_played;
static uint32_t s_dl_underruns;
static uint32_t s_dl_latency_drops;

/* Call cues. The request flags cross tasks; the cursor belongs to the playback task. */
static volatile bool s_cue_connected;           /* connected.pcm has been requested */
static volatile bool s_cue_hangup;              /* hangup.pcm must drain before the tasks exit */
static bool s_connected;                        /* this session reached LISTENING */
static bool s_hangup_done;                      /* hangup already requested for this session */
static const uint8_t *s_cue_pcm;                /* playback task: cursor into the flash cue */
static size_t s_cue_bytes;                      /* playback task: cue bytes left */
static uint32_t s_cue_guard_ticks;              /* 10 ms ticks; stop detections ignored until */

/* Barge-in state. The history/armed/level flags belong to the assistant task; the mute deadline,
 * the flush request and the cue guard are atomics because the playback task executes them. */
static uint16_t s_barge_hist;                   /* USER bits of the last BARGE_WINDOW_BLOCKS */
static bool s_barge_armed;                      /* one barge-in per ChatGPT speaking turn */
static bool s_barge_level;                      /* barge_in > 0: the echo-gate level detector */
static uint32_t s_barge_mute_ticks;             /* 10 ms ticks; downlink dropped until then */
static volatile bool s_barge_flush;             /* playback task: flush the ring, restart TX */
static int64_t s_dl_high_since;                 /* playback task: latency above JBUF_HIGH_MS */

/* Assistant loop timing since the last 5 s line (one task, plain counters). */
static int64_t s_loop_log_at;
static uint32_t s_loop_max_us;
static uint64_t s_loop_sum_us;
static uint32_t s_loop_n;
static uint64_t s_aec_sum_us;
static uint32_t s_aec_n;
static uint64_t s_send_sum_us;
static uint32_t s_send_n;
static uint64_t s_drain_sum_us;
static uint32_t s_drain_n;

/* Stop-word detector: its own task and ring. The window is STOP_MODEL_WINDOW probabilities of
 * the mean; vm is NULL when the model could not be opened (the call runs without it). The stop
 * task owns the fields except vf/vm, which open/close on the service task around its lifetime. */
typedef struct {
    vf_t *vf;
    vm_t *vm;
    uint8_t window[STOP_MODEL_WINDOW];
    int pos;
    int warmup;                                 /* inferences left before detections count */
    int cooldown;                               /* inferences left after a detection */
    int max_avg;                                /* max window mean since the last 5 s line */
    uint32_t detections;                        /* detections since the last 5 s line */
    uint64_t infer_us;                          /* inference time since the last 5 s line */
    uint32_t infer_blocks;                      /* blocks inferred since the last 5 s line */
    int64_t log_at;
} stop_det_t;

static stop_det_t s_stop;

/* The ring is fed by the assistant task and drained by assist.stop (400 ms, PSRAM). */
static SemaphoreHandle_t s_stop_lock;
static SemaphoreHandle_t s_stop_sem;
static int16_t *s_stop_ring;
static size_t s_stop_tail;
static size_t s_stop_used;
static volatile bool s_stop_task_run;
static TaskHandle_t s_stop_task;
static uint32_t s_stop_ring_drops;             /* blocks dropped on ring overflow, per interval */
static volatile bool s_stop_hit;               /* a detection the assistant must act on */
static int s_stop_hit_avg;                     /* the window mean of that detection */

/* Guard against a connection to a cue: the cue is summed into the downlink, so it is also in the
 * AEC reference and can push the Stop model over its cutoff. */
static bool cue_guard_active(void)
{
    const uint32_t until = __atomic_load_n(&s_cue_guard_ticks, __ATOMIC_ACQUIRE);
    return until != 0 && (int32_t)(now_ticks() - until) < 0;
}

static const char *state_name(int state)
{
    switch (state) {
    case OS_ASSIST_CONNECTING: return "connecting";
    case OS_ASSIST_LISTENING:  return "listening";
    case OS_ASSIST_THINKING:   return "thinking";
    case OS_ASSIST_SPEAKING:   return "speaking";
    case OS_ASSIST_ENDED:      return "ended";
    case OS_ASSIST_ERROR:      return "error";
    default:                   return "idle";
    }
}

/* Publish on every change; the error code rides in the event key for the app's caption. */
static void state_set(int state, const char *code)
{
    const int prev = __atomic_exchange_n(&s_state, state, __ATOMIC_ACQ_REL);
    if (prev == state) {
        return;
    }
    if (state == OS_ASSIST_LISTENING && !s_connected) {
        s_connected = true;             /* the relay accepted the call: hangup will play too */
        __atomic_store_n(&s_cue_connected, true, __ATOMIC_RELEASE);
    }
    os_event_t ev = { .id = OS_EVT_ASSISTANT, .value = state };
    if (code && *code) {
        size_t n = strlen(code);
        if (n > sizeof(ev.key) - 1) {
            n = sizeof(ev.key) - 1;
        }
        memcpy(ev.key, code, n);
        ev.key[n] = '\0';
    }
    os_publish(&ev);
    if (code && *code) {
        ESP_LOGI(TAG, "state %s (%s)", state_name(state), code);
    } else {
        ESP_LOGI(TAG, "state %s", state_name(state));
    }
}

int assistant_state(void)
{
    return __atomic_load_n(&s_state, __ATOMIC_ACQUIRE);
}

/* ---- jitter ring: assistant task writes, playback task reads ---- */

static void jbuf_reset(void)
{
    if (!s_jlock) {
        return;
    }
    xSemaphoreTake(s_jlock, portMAX_DELAY);
    s_jbuf_used = 0;
    s_jbuf_tail = 0;
    xSemaphoreGive(s_jlock);
}

/* While muted, everything the relay sends is stale audio from the stopped turn. The playback
 * task sets the deadline when it executes a flush request; jbuf_put (assistant task) only reads
 * it, so the atomic keeps both off s_tx_lock. */
static bool barge_muted(void)
{
    const uint32_t until = __atomic_load_n(&s_barge_mute_ticks, __ATOMIC_ACQUIRE);
    return until != 0 && (int32_t)(now_ticks() - until) < 0;
}

static void barge_mute_start(void)
{
    __atomic_store_n(&s_barge_mute_ticks, now_ticks() + BARGE_MUTE_TICKS, __ATOMIC_RELEASE);
}

static void barge_mute_clear(void)
{
    __atomic_store_n(&s_barge_mute_ticks, 0, __ATOMIC_RELEASE);
}

static void jbuf_put(const uint8_t *pcm, size_t len)
{
    if (!s_jlock || !s_jbuf || !len) {
        return;
    }
    if (len > JBUF_BYTES) {
        pcm += len - JBUF_BYTES;        /* real time: keep the newest audio */
        len = JBUF_BYTES;
    }
    if (barge_muted()) {
        __atomic_add_fetch(&s_dl_bytes_in, (uint32_t)len, __ATOMIC_RELAXED);
        return;                         /* the stopped answer: never reach the DAC */
    }
    xSemaphoreTake(s_jlock, portMAX_DELAY);
    if (s_jbuf_used + len > JBUF_BYTES) {
        const size_t drop = s_jbuf_used + len - JBUF_BYTES;
        s_jbuf_tail = (s_jbuf_tail + drop) % JBUF_BYTES;   /* overflow: drop the oldest */
        s_jbuf_used -= drop;
        __atomic_add_fetch(&s_dl_bytes_drop, (uint32_t)drop, __ATOMIC_RELAXED);
    }
    size_t head = (s_jbuf_tail + s_jbuf_used) % JBUF_BYTES;
    for (size_t i = 0; i < len; i++) {
        s_jbuf[head] = pcm[i];
        head = (head + 1) % JBUF_BYTES;
    }
    s_jbuf_used += len;
    xSemaphoreGive(s_jlock);
    __atomic_add_fetch(&s_dl_bytes_in, (uint32_t)len, __ATOMIC_RELAXED);
}

static size_t jbuf_level(void)
{
    if (!s_jlock || !s_jbuf) {
        return 0;
    }
    xSemaphoreTake(s_jlock, portMAX_DELAY);
    const size_t used = s_jbuf_used;
    xSemaphoreGive(s_jlock);
    return used;
}

/* One whole 20 ms block, or false while fewer than min_bytes are queued (never a partial frame:
 * the PCM is a byte stream and a half block would shift every later sample). */
static bool jbuf_take_block(uint8_t *out, size_t min_bytes)
{
    bool ok = false;
    if (!s_jlock || !s_jbuf) {
        return false;
    }
    if (min_bytes > JBUF_BYTES) {
        min_bytes = JBUF_BYTES;
    }
    xSemaphoreTake(s_jlock, portMAX_DELAY);
    if (s_jbuf_used >= BLOCK_BYTES && s_jbuf_used >= min_bytes) {
        for (size_t i = 0; i < BLOCK_BYTES; i++) {
            out[i] = s_jbuf[s_jbuf_tail];
            s_jbuf_tail = (s_jbuf_tail + 1) % JBUF_BYTES;
        }
        s_jbuf_used -= BLOCK_BYTES;
        ok = true;
    }
    xSemaphoreGive(s_jlock);
    return ok;
}

/* One line per 5 s of a call: what the relay sent, what reached the DAC and how deep the ring is.
 * Runs on the playback task; the counters are interval values, like the uplink line. */
static void downlink_stats(int64_t *log_at)
{
    const int64_t now = esp_timer_get_time();
    const int64_t elapsed = now - *log_at;
    if (elapsed < DL_LOG_US) {
        return;
    }
    const uint32_t in = __atomic_exchange_n(&s_dl_bytes_in, 0, __ATOMIC_RELAXED);
    const uint32_t drop = __atomic_exchange_n(&s_dl_bytes_drop, 0, __ATOMIC_RELAXED);
    const uint32_t played = __atomic_exchange_n(&s_dl_frames_played, 0, __ATOMIC_RELAXED);
    const uint32_t under = __atomic_exchange_n(&s_dl_underruns, 0, __ATOMIC_RELAXED);
    const uint32_t latency = __atomic_exchange_n(&s_dl_latency_drops, 0, __ATOMIC_RELAXED);
    const size_t level = jbuf_level();
    ESP_LOGI(TAG, "downlink %lds: frames_in %u, played %u, underruns %u, overflow_drops %u, "
             "latency_drops %u, level_ms %u",
             (long)(elapsed / 1000000), (unsigned)(in / BLOCK_BYTES), (unsigned)played,
             (unsigned)under, (unsigned)(drop / BLOCK_BYTES), (unsigned)latency,
             (unsigned)(level * BLOCK_MS / BLOCK_BYTES));
    *log_at = now;
}

/* ---- relay JSON ---- */

static int map_state(const char *name)
{
    if (!strcmp(name, "connecting")) {
        return OS_ASSIST_CONNECTING;
    }
    if (!strcmp(name, "listening")) {
        return OS_ASSIST_LISTENING;
    }
    if (!strcmp(name, "thinking")) {
        return OS_ASSIST_THINKING;
    }
    if (!strcmp(name, "speaking")) {
        return OS_ASSIST_SPEAKING;
    }
    if (!strcmp(name, "ended")) {
        return OS_ASSIST_ENDED;
    }
    if (!strcmp(name, "error")) {
        return OS_ASSIST_ERROR;
    }
    return -1;
}

static const char *error_code(const char *code)
{
    if (code) {
        if (!strcmp(code, "auth") || !strcmp(code, "quota") || !strcmp(code, "network") ||
            !strcmp(code, "internal")) {
            return code;
        }
    }
    return "internal";
}

static void handle_message(const cJSON *root)
{
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (!cJSON_IsString(type) || !type->valuestring) {
        return;
    }
    if (!strcmp(type->valuestring, "state")) {
        const cJSON *st = cJSON_GetObjectItemCaseSensitive(root, "state");
        const cJSON *detail = cJSON_GetObjectItemCaseSensitive(root, "detail");
        if (cJSON_IsString(st) && st->valuestring) {
            const int v = map_state(st->valuestring);
            if (v == OS_ASSIST_ERROR) {
                const char *code = cJSON_IsString(detail) && detail->valuestring
                                       ? error_code(detail->valuestring)
                                       : "internal";
                state_set(OS_ASSIST_ERROR, code);
            } else if (v >= 0) {
                if (v == OS_ASSIST_SPEAKING) {
                    s_barge_armed = true;   /* a new turn: allow one barge-in */
                } else if (barge_muted()) {
                    barge_mute_clear();     /* relay left speaking: the stale audio is over */
                }
                state_set(v, NULL);
            }
        }
        if (cJSON_IsString(detail) && detail->valuestring && detail->valuestring[0]) {
            ESP_LOGI(TAG, "relay: %.80s", detail->valuestring);
        }
    } else if (!strcmp(type->valuestring, "error")) {
        const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
        const cJSON *msg = cJSON_GetObjectItemCaseSensitive(root, "message");
        const char *c = error_code(cJSON_IsString(code) ? code->valuestring : NULL);
        state_set(OS_ASSIST_ERROR, c);
        if (cJSON_IsString(msg) && msg->valuestring) {
            ESP_LOGE(TAG, "relay error %s: %.120s", c, msg->valuestring);
        }
    } else if (!strcmp(type->valuestring, "transcript")) {
        const cJSON *role = cJSON_GetObjectItemCaseSensitive(root, "role");
        const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
        if (cJSON_IsString(text) && text->valuestring) {
            ESP_LOGI(TAG, "%s: %.120s",
                     cJSON_IsString(role) && role->valuestring ? role->valuestring : "?", text->valuestring);
        }
    }
}

/* Text chunks may split a JSON message (the WebSocket client buffer is 1024 B): append and parse
 * as soon as a complete value is in the buffer. A broken partial is dropped when the next chunk
 * would overflow it. */
static void text_feed(const uint8_t *data, size_t len)
{
    if (!s_text || !len) {
        return;
    }
    if (len > TEXT_MAX) {
        data += len - TEXT_MAX;
        len = TEXT_MAX;
    }
    if (s_text_len + len > TEXT_MAX) {
        s_text_len = 0;
    }
    memcpy(s_text + s_text_len, data, len);
    s_text_len += len;
    for (;;) {
        const char *end = NULL;
        cJSON *root = cJSON_ParseWithLengthOpts(s_text, s_text_len, &end, false);
        if (!root) {
            return;
        }
        handle_message(root);
        cJSON_Delete(root);
        size_t used = end && end > s_text ? (size_t)(end - s_text) : s_text_len;
        if (used > s_text_len || used == 0) {
            used = s_text_len;
        }
        memmove(s_text, s_text + used, s_text_len - used);
        s_text_len -= used;
        if (s_text_len == 0) {
            return;
        }
    }
}

static size_t add_str(char *buf, size_t cap, size_t at, const char *s)
{
    size_t n = strlen(s);
    if (at + n >= cap) {
        n = cap - 1 - at;
    }
    memcpy(buf + at, s, n);
    at += n;
    buf[at] = '\0';
    return at;
}

static size_t add_json_str(char *buf, size_t cap, size_t at, const char *s)
{
    for (; s && *s; s++) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            at = add_str(buf, cap, at, c == '"' ? "\\\"" : "\\\\");
        } else if (c >= 0x20) {
            if (at + 1 >= cap) {
                break;
            }
            buf[at++] = (char)c;
            buf[at] = '\0';
        }
    }
    return at;
}

static char *build_hello(void)
{
    const size_t cap = HELLO_EXTRA + (s_cfg->voice ? strlen(s_cfg->voice) : 0) +
                       (s_cfg->lang ? strlen(s_cfg->lang) : 0) +
                       (s_cfg->cookie ? 2 * strlen(s_cfg->cookie) : 0);
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!buf) {
        return NULL;
    }
    size_t at = 0;
    buf[0] = '\0';
    at = add_str(buf, cap, at, "{\"type\":\"hello\",\"v\":1,\"voice\":\"");
    at = add_json_str(buf, cap, at, s_cfg->voice ? s_cfg->voice : "cove");
    at = add_str(buf, cap, at, "\",\"language\":\"");
    at = add_json_str(buf, cap, at, s_cfg->lang ? s_cfg->lang : "ru");
    at = add_str(buf, cap, at, "\"");
    if (s_cfg->cookie && s_cfg->cookie[0]) {
        at = add_str(buf, cap, at, ",\"cookie\":\"");
        at = add_json_str(buf, cap, at, s_cfg->cookie);
        at = add_str(buf, cap, at, "\"");
    }
    add_str(buf, cap, at, "}");
    return buf;
}

/* ---- barge-in ---- */

static uint32_t mean_abs(const int16_t *pcm, size_t n)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < n; i++) {
        sum += (uint32_t)(pcm[i] < 0 ? -pcm[i] : pcm[i]);
    }
    return n ? sum / (uint32_t)n : 0;
}

/* ---- jitter latency control ---- */

typedef union {
    uint8_t b[BLOCK_BYTES];
    int16_t s[BLOCK_SAMPLES];
} jbuf_block_t;

/* Whole-block access through the ring wrap; the caller holds s_jlock. */
static void jbuf_block_read(uint8_t *dst, size_t block)
{
    const size_t off = (s_jbuf_tail + block * BLOCK_BYTES) % JBUF_BYTES;
    const size_t first = JBUF_BYTES - off;
    if (first >= BLOCK_BYTES) {
        memcpy(dst, s_jbuf + off, BLOCK_BYTES);
    } else {
        memcpy(dst, s_jbuf + off, first);
        memcpy(dst + first, s_jbuf, BLOCK_BYTES - first);
    }
}

static void jbuf_block_write(const uint8_t *src, size_t block)
{
    const size_t off = (s_jbuf_tail + block * BLOCK_BYTES) % JBUF_BYTES;
    const size_t first = JBUF_BYTES - off;
    if (first >= BLOCK_BYTES) {
        memcpy(s_jbuf + off, src, BLOCK_BYTES);
    } else {
        memcpy(s_jbuf + off, src, first);
        memcpy(s_jbuf, src + first, BLOCK_BYTES - first);
    }
}

static uint32_t jbuf_block_mean(size_t block)
{
    jbuf_block_t blk;
    jbuf_block_read(blk.b, block);
    return mean_abs(blk.s, BLOCK_SAMPLES);
}

/* Cut the ring down to target_bytes by dropping the quietest whole blocks: on a network burst
 * the gaps between words are what can be lost without being heard. Returns the blocks dropped. */
static size_t jbuf_trim(size_t target_bytes)
{
    if (!s_jlock || !s_jbuf) {
        return 0;
    }
    if (target_bytes > JBUF_BYTES) {
        target_bytes = JBUF_BYTES;
    }
    const size_t target_blocks = target_bytes / BLOCK_BYTES;
    size_t dropped = 0;
    xSemaphoreTake(s_jlock, portMAX_DELAY);
    const size_t blocks = s_jbuf_used / BLOCK_BYTES;
    if (blocks > target_blocks) {
        bool drop[JBUF_BLOCKS_MAX];
        uint32_t energy[JBUF_BLOCKS_MAX];
        for (size_t i = 0; i < blocks; i++) {
            energy[i] = jbuf_block_mean(i);
            drop[i] = false;
        }
        for (size_t need = blocks - target_blocks; need > 0; need--) {
            size_t pick = blocks;
            uint32_t lowest = UINT32_MAX;
            for (size_t i = 0; i < blocks; i++) {
                if (!drop[i] && energy[i] <= lowest) {
                    lowest = energy[i];
                    pick = i;
                }
            }
            if (pick >= blocks) {
                break;
            }
            drop[pick] = true;
        }
        /* Compact the kept blocks in order. read >= write, so each block is read before its
         * destination can overwrite it; the block read/write helpers handle the ring wrap. */
        jbuf_block_t blk;
        size_t write = 0;
        for (size_t read = 0; read < blocks; read++) {
            if (drop[read]) {
                continue;
            }
            if (write != read) {
                jbuf_block_read(blk.b, read);
                jbuf_block_write(blk.b, write);
            }
            write++;
        }
        const size_t leftover = s_jbuf_used - blocks * BLOCK_BYTES;
        for (size_t i = 0; i < leftover; i++) {
            s_jbuf[(s_jbuf_tail + write * BLOCK_BYTES + i) % JBUF_BYTES] =
                s_jbuf[(s_jbuf_tail + blocks * BLOCK_BYTES + i) % JBUF_BYTES];
        }
        s_jbuf_used = write * BLOCK_BYTES + leftover;
        dropped = blocks - write;
    }
    xSemaphoreGive(s_jlock);
    return dropped;
}

/* Called once per playback loop: a ring that stays above JBUF_HIGH_MS for JBUF_HIGH_US is a
 * network burst that would add its whole length to the playback latency, so cut it back to
 * JBUF_LOW_MS by dropping the quietest frames. */
static void jbuf_latency_control(void)
{
    if (!s_jlock || !s_jbuf) {
        return;
    }
    const size_t high = (size_t)JBUF_HIGH_MS * BLOCK_BYTES / BLOCK_MS;
    const size_t level = jbuf_level();
    const int64_t now = esp_timer_get_time();
    if (level <= high) {
        s_dl_high_since = 0;
        return;
    }
    if (!s_dl_high_since) {
        s_dl_high_since = now;
        return;
    }
    if (now - s_dl_high_since < JBUF_HIGH_US) {
        return;
    }
    const size_t low = (size_t)JBUF_LOW_MS * BLOCK_BYTES / BLOCK_MS;
    const size_t dropped = jbuf_trim(low);
    if (dropped) {
        __atomic_add_fetch(&s_dl_latency_drops, (uint32_t)dropped, __ATOMIC_RELAXED);
    }
    s_dl_high_since = 0;
}

/* ---- uplink gain ---- */

static int32_t gain_q8_from_db(int db)
{
    db = db < 0 ? 0 : db > MIC_GAIN_DB_MAX ? MIC_GAIN_DB_MAX : db;
    return (int32_t)lroundf(powf(10.0f, (float)db / 20.0f) * (float)GAIN_Q8_ONE);
}

/* Q8 gain, then a soft knee above -6 dBFS: the slope is 1 at the knee and falls towards 0 at full
 * scale, so loud speech is compressed instead of hard-clipped; the final cast saturates. */
static int16_t uplink_sample(int16_t s)
{
    int32_t v = ((int32_t)s * s_mic_gain_q8) >> 8;
    int32_t a = v < 0 ? -v : v;
    if (a > LIMIT_KNEE) {
        const int64_t excess = (int64_t)a - LIMIT_KNEE;
        const int32_t head = 32767 - LIMIT_KNEE;
        a = LIMIT_KNEE + (int32_t)(excess * head / (excess + head));
        v = v < 0 ? -a : a;
    }
    if (v > 32767) {
        v = 32767;
    } else if (v < -32768) {
        v = -32768;
    }
    return (int16_t)v;
}

/* One trio of lines per 5 s of a call: the AEC chain (raw levels and ERLE from aec.c, counted
 * over the blocks with the reference playing), the echo gate verdicts, and what the relay
 * actually received after the gate and the digital gain. `delay` is the software-reference delay
 * in force, so a bad D is visible in the log. */
static void call_stats(uint32_t up_level)
{
    s_up_sum += up_level;
    s_up_blocks++;
    const int64_t now = esp_timer_get_time();
    if (now - s_up_log_at < UPLINK_LOG_US) {
        return;
    }
    aec_stats_t st;
    aec_stats_take(&st);
    ESP_LOGI(TAG, "aec 5s: ref|x| %u, mic|x| %u, out|x| %u, erle_db %.1f, delay %d",
             (unsigned)st.ref, (unsigned)st.mic, (unsigned)st.out, (double)st.erle_db,
             s_cfg ? s_cfg->aec_delay : AEC_DELAY_DEFAULT);
    ESP_LOGI(TAG, "echo gate 5s: echo_blocks %u, user_blocks %u, pass_blocks %u, coupling %.2f",
             (unsigned)st.gate_echo, (unsigned)st.gate_user, (unsigned)st.gate_pass,
             (double)st.coupling);
    ESP_LOGI(TAG, "uplink 5s: %u blocks, out|x| %u -> %u (gain %d dB)",
             (unsigned)s_up_blocks, (unsigned)st.gate_out,
             (unsigned)(s_up_sum / s_up_blocks), s_mic_gain_db);
    s_up_sum = 0;
    s_up_blocks = 0;
    s_up_log_at = now;
}

/* One line per 5 s: the worst and mean wall time of an assistant-loop iteration and the mean
 * time spent in each blocking stage, so a starved uplink (fewer than ~250 blocks in 5 s) is
 * directly visible next to the AEC counters. All values in whole milliseconds. */
static void loop_stats(void)
{
    const int64_t now = esp_timer_get_time();
    if (now - s_loop_log_at < UPLINK_LOG_US) {
        return;
    }
    const uint64_t n = s_loop_n ? s_loop_n : 1;
    const uint32_t max_ms = (uint32_t)((s_loop_max_us + 500) / 1000);
    const uint32_t avg_ms = (uint32_t)((s_loop_sum_us + 500 * n) / (1000 * n));
    const uint32_t aec_ms =
        s_aec_n ? (uint32_t)((s_aec_sum_us + 500u * s_aec_n) / (1000ull * s_aec_n)) : 0;
    const uint32_t send_ms =
        s_send_n ? (uint32_t)((s_send_sum_us + 500u * s_send_n) / (1000ull * s_send_n)) : 0;
    const uint32_t drain_ms =
        s_drain_n ? (uint32_t)((s_drain_sum_us + 500u * s_drain_n) / (1000ull * s_drain_n)) : 0;
    ESP_LOGI(TAG, "loop 5s: max_ms %u, avg_ms %u, aec_avg_ms %u, send_avg_ms %u, "
             "drain_avg_ms %u",
             (unsigned)max_ms, (unsigned)avg_ms, (unsigned)aec_ms, (unsigned)send_ms,
             (unsigned)drain_ms);
    s_loop_max_us = 0;
    s_loop_sum_us = 0;
    s_loop_n = 0;
    s_aec_sum_us = 0;
    s_aec_n = 0;
    s_send_sum_us = 0;
    s_send_n = 0;
    s_drain_sum_us = 0;
    s_drain_n = 0;
    s_loop_log_at = now;
}

/* The barge_in slider (1..100) tunes the gate's double-talk threshold: 1 = least sensitive
 * (4.96x the learned coupling), 50 = the 3.0 default, 100 = 1.8 (picks up quieter speech).
 * 0 disables this level detector (barge_feed), not the stop word. */
static float barge_dt_ratio(int barge)
{
    if (barge < 1) {
        barge = 1;                      /* 0 is handled by the caller as "off" */
    } else if (barge > 100) {
        barge = 100;
    }
    if (barge <= 50) {
        return 5.0f - 0.04f * (float)barge;
    }
    return 3.0f - 0.024f * (float)(barge - 50);
}

/* The barge-in action, shared by the echo-gate level detector and the stop word: tell the relay,
 * ask the playback task to drop what is queued ahead and mute the answer still in flight, and
 * go back to listening. The flush request is an atomic because the playback task owns the TX
 * path (ring reset, audio_play_stop/start) and the assistant task must never block on
 * s_tx_lock in the prio-2 call loop. */
static void barge_action(int id)
{
    static const char stop[] = "{\"type\":\"stop_speaking\"}";
    (void)os_net_ws_send(id, stop, sizeof(stop) - 1, false);
    __atomic_store_n(&s_barge_flush, true, __ATOMIC_RELEASE);
    s_barge_hist = 0;
    s_barge_armed = false;              /* one barge-in per ChatGPT turn */
    state_set(OS_ASSIST_LISTENING, NULL);
}

static void barge_now(int id, unsigned user_ms, uint32_t out_level, uint32_t ref_level)
{
    barge_action(id);
    ESP_LOGI(TAG, "barge-in: user %u ms, out|x| %u, ref|x| %u",
             user_ms, (unsigned)out_level, (unsigned)ref_level);
}

/* Feed one 20 ms block's gate verdict. `pcm` is the gated AEC output, `ref_active` says the
 * downlink was sounding. Echo/pass blocks are gaps in the USER window, not a reset. */
static void barge_feed(const int16_t *pcm, size_t n, uint32_t ref_level, aec_gate_t gate,
                       bool ref_active, int id)
{
    if (!s_barge_level || !n || !ref_active || assistant_state() != OS_ASSIST_SPEAKING) {
        s_barge_hist = 0;               /* only judge while ChatGPT is audible, and if enabled */
        return;
    }
    const uint32_t out_level = mean_abs(pcm, n);
    s_barge_hist = (uint16_t)(((s_barge_hist << 1) | (gate == AEC_GATE_USER ? 1u : 0u)) &
                              ((1u << BARGE_WINDOW_BLOCKS) - 1u));
    const unsigned users = (unsigned)__builtin_popcount((unsigned)s_barge_hist);
    if (s_barge_armed && gate == AEC_GATE_USER && users >= BARGE_USER_BLOCKS) {
        barge_now(id, users * BLOCK_MS, out_level, ref_level);
    }
}

/* ---- stop word (barge-in by voice) ---- */

static void stop_word_open(void)
{
    memset(&s_stop, 0, sizeof s_stop);
    s_stop.vf = vf_open();
    s_stop.vm = s_stop.vf ? vm_open(stop_model_start,
                                    (size_t)(stop_model_end - stop_model_start),
                                    STOP_MODEL_ARENA_SIZE)
                          : NULL;
    if (!s_stop.vf || !s_stop.vm) {
        ESP_LOGW(TAG, "stop word: %s unavailable, call without it",
                 s_stop.vf ? "model" : "frontend");
        vm_close(s_stop.vm);
        vf_close(s_stop.vf);
        memset(&s_stop, 0, sizeof s_stop);
        return;
    }
    s_stop.warmup = STOP_WARMUP_INFERENCES;
    s_stop.log_at = esp_timer_get_time();
    ESP_LOGI(TAG, "stop word %s: model %u B, arena used %u of %u B, cutoff %d",
             STOP_MODEL_WORD, (unsigned)(stop_model_end - stop_model_start),
             (unsigned)vm_arena_used(s_stop.vm), (unsigned)STOP_MODEL_ARENA_SIZE,
             STOP_MODEL_CUTOFF);
}

static void stop_word_close(void)
{
    vm_close(s_stop.vm);
    vf_close(s_stop.vf);
    memset(&s_stop, 0, sizeof s_stop);
}

/* ChatGPT is audible: the relay says SPEAKING, the playback reference is still sounding, or
 * downlink audio is queued (the Stop model is English, so a stray word in silence is ignored). */
static bool stop_speaking(void)
{
    return assistant_state() == OS_ASSIST_SPEAKING || aec_ref_active() || jbuf_level() != 0;
}

/* One model probability: slide the window, count warm-up/cool-off, detect. A detection is not
 * acted on here — the stop task must not touch the relay, the call state or the TX path; it only
 * posts the hit for the assistant task to turn into barge_action(). The cue guard drops the
 * detections the local connected/hangup cue itself causes. */
static void stop_word_result(int p)
{
    if (p < 0) {
        return;
    }
    s_stop.window[s_stop.pos] = (uint8_t)p;
    s_stop.pos = (s_stop.pos + 1) % STOP_MODEL_WINDOW;
    unsigned sum = 0;
    for (int i = 0; i < STOP_MODEL_WINDOW; i++) {
        sum += s_stop.window[i];
    }
    const int avg = (int)(sum / STOP_MODEL_WINDOW);
    if (avg > s_stop.max_avg) {
        s_stop.max_avg = avg;
    }

    if (s_stop.warmup > 0) {
        s_stop.warmup--;
        return;
    }
    if (s_stop.cooldown > 0) {
        s_stop.cooldown--;
        return;
    }
    if (sum < (unsigned)STOP_MODEL_CUTOFF * STOP_MODEL_WINDOW) {
        return;
    }

    s_stop.detections++;
    if (cue_guard_active()) {
        ESP_LOGI(TAG, "stop word ignored (cue)");
    } else {
        __atomic_store_n(&s_stop_hit_avg, avg, __ATOMIC_RELAXED);
        __atomic_store_n(&s_stop_hit, true, __ATOMIC_RELEASE);
    }
    vm_reset(s_stop.vm);
    memset(s_stop.window, 0, sizeof s_stop.window);
    s_stop.pos = 0;
    s_stop.warmup = STOP_WARMUP_INFERENCES;
    s_stop.cooldown = STOP_COOLDOWN_INFERENCES;
}

/* Feed the pre-gate AEC output: two 10 ms frontend steps per 20 ms call block. */
static void stop_word_feed(const int16_t *pcm, size_t n)
{
    if (!s_stop.vf || !s_stop.vm || !pcm) {
        return;
    }
    int8_t frame[40];
    for (size_t off = 0; off + STOP_FEED_SAMPLES <= n; off += STOP_FEED_SAMPLES) {
        if (vf_feed(s_stop.vf, pcm + off, frame)) {
            stop_word_result(vm_push(s_stop.vm, frame));
        }
    }
}

/* ---- stop ring: assistant task writes 20 ms blocks, the stop task drains them ---- */

static void stop_ring_put(const int16_t *pcm, size_t n)
{
    if (!s_stop_lock || !s_stop_ring || !n) {
        return;
    }
    if (n > STOP_RING_SAMPLES) {
        pcm += n - STOP_RING_SAMPLES;   /* real time: keep the newest */
        n = STOP_RING_SAMPLES;
    }
    xSemaphoreTake(s_stop_lock, portMAX_DELAY);
    if (s_stop_used + n > STOP_RING_SAMPLES) {
        size_t drop = s_stop_used + n - STOP_RING_SAMPLES;
        drop -= drop % BLOCK_SAMPLES;   /* blocks are the unit: keep the ring aligned */
        s_stop_tail = (s_stop_tail + drop) % STOP_RING_SAMPLES;
        s_stop_used -= drop;
        __atomic_add_fetch(&s_stop_ring_drops, (uint32_t)(drop / BLOCK_SAMPLES), __ATOMIC_RELAXED);
    }
    size_t head = (s_stop_tail + s_stop_used) % STOP_RING_SAMPLES;
    for (size_t i = 0; i < n; i++) {
        s_stop_ring[head] = pcm[i];
        head = (head + 1) % STOP_RING_SAMPLES;
    }
    s_stop_used += n;
    xSemaphoreGive(s_stop_lock);
    xSemaphoreGive(s_stop_sem);
}

static size_t stop_ring_take(int16_t *out, size_t max)
{
    if (!s_stop_lock || !s_stop_ring) {
        return 0;
    }
    size_t got = 0;
    xSemaphoreTake(s_stop_lock, portMAX_DELAY);
    got = s_stop_used < max ? s_stop_used : max;
    for (size_t i = 0; i < got; i++) {
        out[i] = s_stop_ring[s_stop_tail];
        s_stop_tail = (s_stop_tail + 1) % STOP_RING_SAMPLES;
    }
    s_stop_used -= got;
    xSemaphoreGive(s_stop_lock);
    return got;
}

/* Once per 5 s of the call: the loudest window mean, the detections, the average inference cost
 * and how many blocks the ring lost because this task could not keep up. Runs on assist.stop. */
static void stop_word_stats(void)
{
    if (!s_stop.vm) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (now - s_stop.log_at < STOP_LOG_US) {
        return;
    }
    const uint32_t drops = __atomic_exchange_n(&s_stop_ring_drops, 0, __ATOMIC_RELAXED);
    const double infer_ms = s_stop.infer_blocks
                                ? (double)s_stop.infer_us / ((double)s_stop.infer_blocks * 1000.0)
                                : 0.0;
    ESP_LOGI(TAG, "stop 5s: max_avg %d, detections %u, infer_avg_ms %.1f, ring_drops %u",
             s_stop.max_avg, (unsigned)s_stop.detections, infer_ms, (unsigned)drops);
    s_stop.max_avg = 0;
    s_stop.detections = 0;
    s_stop.infer_us = 0;
    s_stop.infer_blocks = 0;
    s_stop.log_at = now;
}

/*
 * The stop detector task: waits for a block from the ring, runs the frontend and (every third
 * frame) the model, records how long that took, then loops. Core 1, priority 1: it must not
 * compete with the UI for CPU (the earliest the user can hear an answer is well after the model
 * would have run), and it never touches flash/NVS, so a PSRAM stack is safe. A detection is
 * posted through s_stop_hit; the assistant task checks it once per 20 ms block.
 */
static void stop_task(void *arg)
{
    (void)arg;
    int16_t pcm[BLOCK_SAMPLES];
    while (s_stop_task_run) {
        if (xSemaphoreTake(s_stop_sem, pdMS_TO_TICKS(100)) != pdTRUE) {
            stop_word_stats();
            continue;
        }
        for (;;) {
            const size_t n = stop_ring_take(pcm, BLOCK_SAMPLES);
            if (!n) {
                break;
            }
            const int64_t t0 = esp_timer_get_time();
            stop_word_feed(pcm, n);
            s_stop.infer_us += (uint64_t)(esp_timer_get_time() - t0);
            s_stop.infer_blocks++;
            if (!s_stop_task_run) {
                break;
            }
        }
        stop_word_stats();
    }
    s_stop_task = NULL;
    vTaskDelete(NULL);
}

/* Create the ring and the task for this session. False leaves the call running without the
 * detector, exactly as when the model itself is unavailable. */
static bool stop_task_create(void)
{
    if (!s_stop.vf || !s_stop.vm || s_stop_task) {
        return false;
    }
    s_stop_lock = xSemaphoreCreateMutex();
    s_stop_sem = xSemaphoreCreateBinary();
    s_stop_ring = heap_caps_malloc(STOP_RING_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!s_stop_lock || !s_stop_sem || !s_stop_ring) {
        goto fail;
    }
    s_stop_tail = 0;
    s_stop_used = 0;
    __atomic_store_n(&s_stop_ring_drops, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_stop_hit, false, __ATOMIC_RELAXED);
    s_stop_task_run = true;
    if (xTaskCreatePinnedToCoreWithCaps(stop_task, "assist.stop", STOP_TASK_STACK, NULL,
                                        STOP_TASK_PRIO, &s_stop_task, STOP_TASK_CORE,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        s_stop_task_run = false;
        goto fail;
    }
    return true;

fail:
    if (s_stop_lock) {
        vSemaphoreDelete(s_stop_lock);
        s_stop_lock = NULL;
    }
    if (s_stop_sem) {
        vSemaphoreDelete(s_stop_sem);
        s_stop_sem = NULL;
    }
    heap_caps_free(s_stop_ring);
    s_stop_ring = NULL;
    return false;
}

/* Quit the task and free the ring; the caller closes the model afterwards. */
static void stop_task_destroy(void)
{
    if (s_stop_task) {
        s_stop_task_run = false;
        xSemaphoreGive(s_stop_sem);
        for (int i = 0; i < 100 && s_stop_task; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (s_stop_task) {
            /* One inference cannot outlive a second; do not free memory under it anyway. */
            ESP_LOGW(TAG, "stop task still running, ring kept");
            return;
        }
    } else {
        s_stop_task_run = false;
    }
    if (s_stop_lock) {
        vSemaphoreDelete(s_stop_lock);
        s_stop_lock = NULL;
    }
    if (s_stop_sem) {
        vSemaphoreDelete(s_stop_sem);
        s_stop_sem = NULL;
    }
    heap_caps_free(s_stop_ring);
    s_stop_ring = NULL;
    s_stop_tail = 0;
    s_stop_used = 0;
}

/* The wake word service is paused for the call, so its OS_EVT_VOICE_ACTIVITY is silent; publish
 * the same coarse event from the AEC output while the relay listens. That is what resets
 * andromeda's 6 s quiet timer, so it still closes only when the call is listening and silent. */
static void call_activity(uint32_t level)
{
    static int64_t last_us;
    if (level <= ACTIVITY_MIN || assistant_state() != OS_ASSIST_LISTENING) {
        return;
    }
    const int64_t now = esp_timer_get_time();
    if (now - last_us < ACTIVITY_PERIOD_US) {
        return;
    }
    last_us = now;
    os_publish(&(os_event_t){ .id = OS_EVT_VOICE_ACTIVITY,
                              .value = (int32_t)(level > 255 * 64 ? 255 : level / 64) });
}

/* ---- call cues ---- */

static void cue_begin(const uint8_t *start, const uint8_t *end)
{
    s_cue_pcm = start;
    s_cue_bytes = (size_t)(end - start);
    /* The cue is summed into the downlink, so it is also in the AEC reference: ignore Stop
     * detections for its whole length plus the acoustic tail. Bytes/320 = ticks (1000/32 us
     * per byte, 10 ms ticks). */
    __atomic_store_n(&s_cue_guard_ticks,
                     now_ticks() + (uint32_t)(s_cue_bytes / 320) + CUE_GUARD_TAIL_TICKS,
                     __ATOMIC_RELEASE);
}

/* Next block of the active cue as samples, or 0 once it is finished. */
static size_t cue_take(int16_t *out)
{
    const size_t bytes = s_cue_bytes < BLOCK_BYTES ? s_cue_bytes : BLOCK_BYTES;
    if (!bytes) {
        return 0;
    }
    memcpy(out, s_cue_pcm, bytes);      /* flash may be unaligned: copy, never cast */
    s_cue_pcm += bytes;
    s_cue_bytes -= bytes;
    return bytes / 2;                   /* both files hold whole 16-bit samples */
}

/* ---- tasks ---- */

/*
 * The playback task owns the TX path for the whole session: audio_play_write(), and the
 * audio_play_stop()/audio_play_start() pair a barge-in needs. It writes one 20 ms block per loop,
 * so the I2S DMA paces the downlink; while the TX DMA is full (almost always) the task sleeps in
 * i2s_channel_write(), which is what lets priority 6 coexist with everything else on core 0. A
 * barge-in from the assistant task only sets s_barge_flush: this task then mutes the in-flight
 * answer, drops the ring and restarts the DAC, so the prio-2 call loop never waits on s_tx_lock.
 * The ring is only started (and restarted after an underrun) once JBUF_PREFILL_BYTES are queued,
 * so a bursty tunnel does not turn into a chopped answer; the connected cue is summed into the
 * stream instead of borrowing the silence slots, so it is heard in full even when the relay has
 * not sent a frame yet.
 */
static void playback_task(void *arg)
{
    (void)arg;
    int16_t cue[BLOCK_SAMPLES];
    int16_t dl[BLOCK_SAMPLES];
    int16_t out[BLOCK_SAMPLES];
    bool playing = false;               /* the ring is running (prefilled) */
    int64_t log_at = esp_timer_get_time();

    /* The task that writes the TX path is also the one that opens it. audio_play_start() takes
     * s_tx_lock, so it must not run on the prio-2 assistant task where a slow codec bring-up
     * would push the uplink behind real time. */
    if (audio_play_start() != ESP_OK) {
        __atomic_store_n(&s_pb_error, true, __ATOMIC_RELEASE);
        s_pb_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    while (s_pb_run) {
        if (__atomic_exchange_n(&s_barge_flush, false, __ATOMIC_ACQ_REL)) {
            barge_mute_start();         /* refuse the answer still in flight */
            jbuf_reset();               /* drop everything queued ahead of the user */
            playing = false;
            audio_play_stop();          /* also clears the 30 ms in the TX DMA */
            if (s_pb_run && audio_play_start() != ESP_OK) {
                __atomic_store_n(&s_pb_error, true, __ATOMIC_RELEASE);
            }
        }
        jbuf_latency_control();
        if (__atomic_exchange_n(&s_cue_connected, false, __ATOMIC_ACQ_REL)) {
            cue_begin(_binary_connected_pcm_start, _binary_connected_pcm_end);
            ESP_LOGI(TAG, "cue connected");
        }
        const size_t cue_n = cue_take(cue);
        bool have_dl = false;

        if (cue_n) {
            /* The cue plays for its whole 1.5 s with whatever the relay has sent so far; the
             * downlink restarts only after a fresh prefill once the cue is over. */
            have_dl = jbuf_take_block((uint8_t *)dl, BLOCK_BYTES);
            playing = false;
        } else if (jbuf_level() >= (playing ? BLOCK_BYTES : JBUF_PREFILL_BYTES)) {
            have_dl = jbuf_take_block((uint8_t *)dl, BLOCK_BYTES);
            playing = have_dl;
        } else if (playing) {
            playing = false;            /* underrun: silence now, play again after a prefill */
            __atomic_add_fetch(&s_dl_underruns, 1, __ATOMIC_RELAXED);
        }

        if (cue_n) {
            for (size_t i = 0; i < BLOCK_SAMPLES; i++) {
                const int32_t a = i < cue_n ? cue[i] : 0;
                const int32_t b = have_dl ? dl[i] : 0;
                const int32_t v = a + b;
                out[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            }
            if (have_dl) {
                __atomic_add_fetch(&s_dl_frames_played, 1, __ATOMIC_RELAXED);
            }
        } else if (have_dl) {
            memcpy(out, dl, BLOCK_BYTES);
            __atomic_add_fetch(&s_dl_frames_played, 1, __ATOMIC_RELAXED);
        } else {
            memset(out, 0, BLOCK_BYTES);    /* prefill wait or underrun: keep the DMA fed */
        }

        if (audio_play_write(out, BLOCK_SAMPLES, 100) == 0) {
            vTaskDelay(pdMS_TO_TICKS(10));  /* stopped or muted: do not spin */
        }
        downlink_stats(&log_at);
    }
    /* Hangup is drained on this task, which owns audio_play_write; teardown waits for the task,
     * so a quit cannot cut the sound. */
    if (__atomic_exchange_n(&s_cue_hangup, false, __ATOMIC_ACQ_REL)) {
        cue_begin(_binary_hangup_pcm_start, _binary_hangup_pcm_end);
        ESP_LOGI(TAG, "cue hangup");
        size_t n;
        bool ok = true;
        while ((n = cue_take(cue)) != 0) {
            if (audio_play_write(cue, n, 100) != n) {
                ok = false;             /* playback stopped under us: the sound cannot play */
                break;
            }
        }
        if (ok) {
            /* Two blocks of silence push the cue out of the 30 ms TX DMA before teardown mutes
             * the codec, so the tail of the sound is not cut (and the looped DMA would repeat
             * it otherwise). */
            memset(out, 0, BLOCK_BYTES);
            (void)audio_play_write(out, BLOCK_SAMPLES, 100);
            (void)audio_play_write(out, BLOCK_SAMPLES, 100);
        }
    }
    s_cue_pcm = NULL;
    s_cue_bytes = 0;
    /* The task that owns the TX path also closes it; the assistant's teardown never calls
     * audio_play_stop() itself. */
    audio_play_stop();
    s_pb_task = NULL;
    vTaskDelete(NULL);
}

static void drain_ws(int id)
{
    uint8_t buf[1024];
    for (int guard = 0; guard < 64; guard++) {
        bool binary = false;
        const int got = os_net_ws_recv(id, buf, sizeof(buf), &binary);
        if (got <= 0) {
            return;
        }
        if (binary) {
            jbuf_put(buf, (size_t)got);
        } else {
            text_feed(buf, (size_t)got);
        }
    }
}

/* ---- session config (read on the caller: NVS is not allowed on a PSRAM stack) ---- */

static void cfg_free(assist_cfg_t *cfg)
{
    if (!cfg) {
        return;
    }
    heap_caps_free(cfg->url);
    heap_caps_free(cfg->key);
    heap_caps_free(cfg->cert);
    heap_caps_free(cfg->cookie);
    heap_caps_free(cfg->voice);
    heap_caps_free(cfg->lang);
    heap_caps_free(cfg);
}

/* Missing relay settings are published here, on the caller, exactly as before: andromeda keeps
 * its old tap-to-talk behaviour when the assistant is not configured. */
static assist_cfg_t *cfg_load(esp_err_t *err)
{
    assist_cfg_t *c = heap_caps_calloc(1, sizeof *c, MALLOC_CAP_SPIRAM);
    if (!c) {
        *err = ESP_ERR_NO_MEM;
        state_set(OS_ASSIST_ERROR, "internal");
        return NULL;
    }
    c->url = heap_caps_malloc(RELAY_URL_CAP, MALLOC_CAP_SPIRAM);
    c->key = heap_caps_malloc(RELAY_KEY_CAP, MALLOC_CAP_SPIRAM);
    c->cert = heap_caps_malloc(RELAY_CERT_CAP, MALLOC_CAP_SPIRAM);
    c->cookie = heap_caps_malloc(COOKIE_CAP, MALLOC_CAP_SPIRAM);
    c->voice = heap_caps_malloc(VOICE_CAP, MALLOC_CAP_SPIRAM);
    c->lang = heap_caps_malloc(LANGUAGE_CAP, MALLOC_CAP_SPIRAM);
    if (!c->url || !c->key || !c->cert || !c->cookie || !c->voice || !c->lang) {
        cfg_free(c);
        *err = ESP_ERR_NO_MEM;
        state_set(OS_ASSIST_ERROR, "internal");
        return NULL;
    }
    c->url[0] = c->key[0] = c->cert[0] = c->cookie[0] = '\0';
    c->voice[0] = c->lang[0] = '\0';

    const bool url_set = assist_cfg_get_str("relay_url", c->url, RELAY_URL_CAP) && c->url[0];
    if (!url_set) {
        cfg_free(c);
        ESP_LOGI(TAG, "no relay configured");
        state_set(OS_ASSIST_IDLE, NULL);    /* not configured: the face keeps the old behaviour */
        *err = ESP_ERR_INVALID_STATE;
        return NULL;
    }
    const bool key_set = assist_cfg_get_str("relay_key", c->key, RELAY_KEY_CAP) && c->key[0];
    const bool cert_set = assist_cfg_get_str("relay_cert", c->cert, RELAY_CERT_CAP) && c->cert[0];
    if (!key_set || !cert_set) {
        cfg_free(c);
        ESP_LOGE(TAG, "relay configured without %s", !key_set ? "key" : "certificate");
        state_set(OS_ASSIST_ERROR, "internal");
        *err = ESP_ERR_INVALID_STATE;
        return NULL;
    }
    if (!assist_cfg_get_str("chatgpt_cookie", c->cookie, COOKIE_CAP)) {
        c->cookie[0] = '\0';            /* the relay may keep it; a cookie here overrides */
    }
    if (!assist_cfg_get_str("voice", c->voice, VOICE_CAP) || !c->voice[0]) {
        memcpy(c->voice, "cove", 5);
    }
    if (!assist_cfg_get_str("language", c->lang, LANGUAGE_CAP) || !c->lang[0]) {
        memcpy(c->lang, "ru", 3);
    }
    c->barge = assist_cfg_get_int("barge_in", 0);   /* 0: level detector off, stop word only */
    if (c->barge < 0) {
        c->barge = 0;                   /* 0 disables the level-based barge-in */
    } else if (c->barge > 100) {
        c->barge = 100;
    }
    c->gain_db = assist_cfg_get_int("mic_gain_db", MIC_GAIN_DB_DEFAULT);
    c->gain_q8 = gain_q8_from_db(c->gain_db);
    c->aec_delay = assist_cfg_get_int("aec_delay", AEC_DELAY_DEFAULT);
    if (c->aec_delay < 0) {
        c->aec_delay = 0;
    } else if (c->aec_delay > AEC_DELAY_MAX) {
        c->aec_delay = AEC_DELAY_MAX;
    }
    *err = ESP_OK;
    return c;
}

/* Called between sessions on the service task: everything the session allocated is freed here. */
static void session_teardown(void)
{
    s_run = false;
    /* A call that reached LISTENING gets the hangup cue; it is requested before the playback task
     * is told to leave, and that task drains it on its way out. Wait long enough for the ~1.6 s
     * sound, so a quit from andromeda.c cannot cut it. */
    const bool hangup = s_connected && !s_hangup_done;
    if (hangup) {
        s_hangup_done = true;
        __atomic_store_n(&s_cue_hangup, true, __ATOMIC_RELEASE);
    }
    s_pb_run = false;
    for (int i = 0; i < (hangup ? HANGUP_WAIT_MS : 1000) / 10 && s_pb_task; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_pb_task) {
        ESP_LOGW(TAG, "playback task still running");
    }
    /* The playback task closes the TX path on its own exit; the assistant task never calls
     * audio_play_stop()/start() (they take s_tx_lock). */
    stop_task_destroy();                /* the stop task uses the ring and the model below */
    if (s_ws_id >= 0) {
        os_net_ws_close(s_ws_id);
        os_net_free(s_ws_id);           /* the worker frees the slot and the pinned cert */
        s_ws_id = -1;
    }
    if (s_jlock) {
        vSemaphoreDelete(s_jlock);
        s_jlock = NULL;
    }
    heap_caps_free(s_jbuf);
    s_jbuf = NULL;
    heap_caps_free(s_text);
    s_text = NULL;
    s_text_len = 0;
    stop_word_close();                  /* the stop model and frontend belong to the session */
    aec_close();                        /* the AEC and its FIFOs belong to the session */
    cfg_free(s_cfg);
    s_cfg = NULL;
}

static void fail(const char *code)
{
    ESP_LOGE(TAG, "session failed: %s", code);
    state_set(OS_ASSIST_ERROR, code);
}

/* True while the session should keep running: assistant_stop() clears it within one block. */
static bool session_live(void)
{
    return s_run && !s_stop_req;
}

/* One call, on the service task. Returns true when the state must stay as the relay left it
 * (ended/error), false for a user stop, which ends in idle. */
static bool session_run(void)
{
    bool keep_state = false;
    int id = -1;
    const int64_t started = esp_timer_get_time();

    s_mic_gain_db = s_cfg->gain_db;
    s_mic_gain_q8 = s_cfg->gain_q8;
    s_up_sum = 0;
    s_up_blocks = 0;
    s_up_log_at = started;
    s_barge_hist = 0;
    s_barge_armed = false;
    s_barge_level = s_cfg->barge > 0;   /* 0: the level detector is off, the stop word is not */
    barge_mute_clear();
    __atomic_store_n(&s_barge_flush, false, __ATOMIC_RELAXED);
    __atomic_store_n(&s_cue_guard_ticks, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_stop_hit, false, __ATOMIC_RELAXED);
    __atomic_store_n(&s_pb_error, false, __ATOMIC_RELAXED);
    s_loop_log_at = started;
    s_loop_max_us = 0;
    s_loop_sum_us = 0;
    s_loop_n = 0;
    s_aec_sum_us = 0;
    s_aec_n = 0;
    s_send_sum_us = 0;
    s_send_n = 0;
    s_drain_sum_us = 0;
    s_drain_n = 0;
    s_dl_high_since = 0;
    s_text_len = 0;
    __atomic_store_n(&s_dl_bytes_in, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_dl_bytes_drop, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_dl_frames_played, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_dl_underruns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&s_dl_latency_drops, 0, __ATOMIC_RELAXED);

    /* Session buffers. Allocated here rather than in assistant_start(): PSRAM heap calls are
     * quick, and a failure is reported on the bus as ERROR. */
    s_jlock = xSemaphoreCreateMutex();
    s_jbuf = heap_caps_malloc(JBUF_BYTES, MALLOC_CAP_SPIRAM);
    s_text = heap_caps_malloc(TEXT_MAX, MALLOC_CAP_SPIRAM);
    jbuf_reset();
    if (!s_jlock || !s_jbuf || !s_text) {
        fail("internal");
        return true;                    /* keep ERROR on screen; there is nothing to retry */
    }

    /* Echo cancellation before the first uplink block: mic -> AEC(mic, ref) -> gain -> relay.
     * A failure here leaves ChatGPT's own voice in the uplink, so the call does not start. */
    aec_stats_t cleared;
    aec_stats_take(&cleared);           /* drop a previous session's interval counters */
    aec_set_gate_dt_ratio(barge_dt_ratio(s_cfg->barge));   /* the slider tunes the gate */
    if (aec_open(s_cfg->aec_delay) != ESP_OK) {
        fail("internal");
        return true;
    }
    aec_flush();

    /* The stop-word detector for this call: its own frontend and model instance, fed the raw AEC
     * output. A failure to allocate is logged and the call runs without it (the stop word is an
     * addition to the echo-gate barge-in, not a precondition). */
    stop_word_open();
    if (s_stop.vf && s_stop.vm && !stop_task_create()) {
        ESP_LOGW(TAG, "stop word: task unavailable, call without it");
    }

    state_set(OS_ASSIST_CONNECTING, NULL);

    char *headers = heap_caps_malloc(strlen(s_cfg->key) + 32, MALLOC_CAP_SPIRAM);
    if (headers) {
        static const char prefix[] = "Authorization: Bearer ";
        size_t at = 0;
        memcpy(headers, prefix, sizeof(prefix) - 1);
        at = sizeof(prefix) - 1;
        memcpy(headers + at, s_cfg->key, strlen(s_cfg->key));
        at += strlen(s_cfg->key);
        headers[at++] = '\r';
        headers[at++] = '\n';
        headers[at] = '\0';
    }
    id = headers ? os_net_ws_open_cert(s_cfg->url, headers, s_cfg->cert) : OS_NET_ERR_BUSY;
    heap_caps_free(headers);
    if (id < 0) {
        fail("network");
        return true;
    }
    s_ws_id = id;

    while (session_live()) {
        const os_net_ws_state_t wst = os_net_ws_state(id);
        if (wst == OS_NET_WS_OPEN) {
            break;
        }
        if (wst == OS_NET_WS_ERROR || wst == OS_NET_WS_CLOSED) {
            fail("network");
            keep_state = true;
            goto out;
        }
        if (esp_timer_get_time() - started > CONNECT_TIMEOUT_US) {
            fail("network");
            keep_state = true;
            goto out;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (!session_live()) {
        goto out;                       /* the app left while connecting: nothing was set up */
    }

    char *hello = build_hello();
    if (!hello || os_net_ws_send(id, hello, strlen(hello), false) < 0) {
        heap_caps_free(hello);
        fail("internal");
        keep_state = true;
        goto out;
    }
    heap_caps_free(hello);

    /* The playback task opens the TX path itself (it owns audio_play_start/write/stop): this
     * task never touches s_tx_lock during a call. It reports a failure through s_pb_error. */
    s_pb_run = true;
    if (xTaskCreatePinnedToCoreWithCaps(playback_task, "assist.pb", PLAY_STACK, NULL, PLAY_PRIO,
                                        &s_pb_task, ASSIST_CORE, MALLOC_CAP_SPIRAM) != pdPASS) {
        s_pb_run = false;
        fail("internal");
        keep_state = true;
        goto out;
    }

    int64_t state_wait_from = esp_timer_get_time();
    int16_t mic[BLOCK_SAMPLES];
    int16_t ref[BLOCK_SAMPLES];
    int16_t near[BLOCK_SAMPLES];
    int16_t up[BLOCK_SAMPLES];
    aec_gate_t gate = AEC_GATE_PASS;
    bool ref_active = false;
    uint32_t ref_level = 0;
    while (session_live()) {
        const int64_t iter0 = esp_timer_get_time();
#if AEC_REF_HW
        /* Hardware reference: ES7210 MIC3, the analog tap of the ES8311 output. Same frame, so
         * it is already aligned with the microphone samples. */
        const bool got = audio_read_ref(mic, ref, BLOCK_SAMPLES, READ_TIMEOUT_MS);
#else
        const bool got = audio_read(mic, BLOCK_SAMPLES, READ_TIMEOUT_MS);
        if (got) {
            /* Software reference: the samples written to the DAC, D samples behind the newest
             * capture. Filled by the playback task through audio_play_write(). */
            aec_ref_tail(ref, BLOCK_SAMPLES, s_cfg->aec_delay);
        }
#endif
        if (!got) {
            /* Capture is off (microphone setting) or starved: keep the session alive, keep
             * draining the downlink. */
            vTaskDelay(pdMS_TO_TICKS(20));
        } else {
            const int64_t t_aec = esp_timer_get_time();
            (void)aec_process_block(mic, ref, BLOCK_SAMPLES, near);
            s_aec_sum_us += (uint64_t)(esp_timer_get_time() - t_aec);
            s_aec_n++;
            gate = aec_last_gate();
            ref_active = aec_ref_active();
            ref_level = mean_abs(ref, BLOCK_SAMPLES);
            /* The stop word listens to the AEC output before the echo gate and before the
             * uplink gain: the user's voice intact, the echo reduced, the scale the model saw.
             * The copy crosses to assist.stop through a PSRAM ring; the inference never runs
             * here. */
            size_t raw_n = 0;
            const int16_t *raw = aec_raw_output(&raw_n);
            if (raw) {
                stop_ring_put(raw, raw_n);
            }
            /* An echo block's 30 dB residual can still sit above the activity level, so it does
             * not count for it: feed call_activity only pass/user blocks. */
            const uint32_t out_level =
                gate == AEC_GATE_ECHO ? 0 : mean_abs(near, BLOCK_SAMPLES);
            if (os_net_ws_state(id) == OS_NET_WS_OPEN) {
                for (size_t i = 0; i < BLOCK_SAMPLES; i++) {
                    up[i] = uplink_sample(near[i]);
                }
                const int64_t t_send = esp_timer_get_time();
                (void)os_net_ws_send(id, up, BLOCK_BYTES, true);
                s_send_sum_us += (uint64_t)(esp_timer_get_time() - t_send);
                s_send_n++;
                call_stats(mean_abs(up, BLOCK_SAMPLES));
            }
            call_activity(out_level);   /* the wake word service is paused: keep the app's timer */
        }
        const int64_t t_drain = esp_timer_get_time();
        drain_ws(id);
        s_drain_sum_us += (uint64_t)(esp_timer_get_time() - t_drain);
        s_drain_n++;
        /* A stop detection is only a flag here: this task owns the relay send, the state and
         * barge_action. The detector itself runs on assist.stop. */
        if (__atomic_exchange_n(&s_stop_hit, false, __ATOMIC_ACQ_REL)) {
            const int avg = __atomic_load_n(&s_stop_hit_avg, __ATOMIC_RELAXED);
            const bool guard = cue_guard_active();
            if (!guard && stop_speaking()) {
                ESP_LOGI(TAG, "stop word: avg %d", avg);
                barge_action(id);
            } else {
                ESP_LOGI(TAG, "stop word ignored (%s)", guard ? "cue" : "not speaking");
            }
        }
        /* The gate verdict is the barge-in detector: it judges the near-end while the downlink
         * plays, and echo blocks are gaps in the user window, not a reset. */
        barge_feed(near, got ? BLOCK_SAMPLES : 0, ref_level, gate, got && ref_active, id);

        const int64_t iter_us = esp_timer_get_time() - iter0;
        if (iter_us > (int64_t)s_loop_max_us) {
            s_loop_max_us = (uint32_t)iter_us;
        }
        s_loop_sum_us += (uint64_t)iter_us;
        s_loop_n++;
        loop_stats();

        if (!session_live()) {
            break;                      /* assistant_stop asked us to leave: end cleanly */
        }
        if (__atomic_load_n(&s_pb_error, __ATOMIC_ACQUIRE)) {
            fail("internal");           /* the playback task could not open the TX path */
            keep_state = true;
            break;
        }
        const int ast = assistant_state();
        if (ast == OS_ASSIST_ENDED || ast == OS_ASSIST_ERROR) {
            keep_state = true;          /* the relay finished the call (or reported an error) */
            break;
        }
        const os_net_ws_state_t wst = os_net_ws_state(id);
        if (wst == OS_NET_WS_ERROR) {
            if (assistant_state() != OS_ASSIST_ERROR) {
                fail("network");
            }
            keep_state = true;
            break;
        }
        if (wst == OS_NET_WS_CLOSED) {
            if (assistant_state() != OS_ASSIST_ERROR) {
                state_set(OS_ASSIST_ENDED, NULL);
            }
            keep_state = true;
            break;
        }
        if (assistant_state() == OS_ASSIST_CONNECTING &&
            esp_timer_get_time() - state_wait_from > STATE_TIMEOUT_US) {
            fail("network");            /* no state from the relay: WebRTC never came up */
            keep_state = true;
            break;
        }
    }

out:
    /* The user ended the call: tell the relay before the socket is closed in the teardown. */
    if (s_stop_req && s_ws_id >= 0 && os_net_ws_state(s_ws_id) == OS_NET_WS_OPEN) {
        static const char end[] = "{\"type\":\"end\"}";
        (void)os_net_ws_send(s_ws_id, end, sizeof(end) - 1, false);
    }
    return keep_state;
}

/* Resident service task: it sleeps on a notification while there is no call, runs one session,
 * and decides at the end of the teardown whether a start requested meanwhile begins a new one. */
static void assistant_task(void *arg)
{
    (void)arg;
    for (;;) {
        while (!s_pending) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
        s_cfg = __atomic_exchange_n(&s_pending, NULL, __ATOMIC_ACQ_REL);
        if (!s_cfg) {
            continue;
        }
        s_run = true;
        s_stop_req = false;
        s_pb_run = false;
        s_ws_id = -1;
        s_connected = false;            /* per session: one connected cue, one hangup cue */
        s_hangup_done = false;
        s_cue_pcm = NULL;
        s_cue_bytes = 0;
        __atomic_store_n(&s_cue_connected, false, __ATOMIC_RELEASE);
        __atomic_store_n(&s_cue_hangup, false, __ATOMIC_RELEASE);

        ESP_LOGI(TAG, "session start (voice %s, language %s, barge %d, mic gain %d dB)",
                 s_cfg->voice, s_cfg->lang, s_cfg->barge, s_cfg->gain_db);
        const bool keep_state = session_run();
        session_teardown();

        xSemaphoreTake(s_gate, portMAX_DELAY);
        if (s_pending) {
            xSemaphoreGive(s_gate);     /* a start arrived while tearing down: go again */
            continue;
        }
        s_session = false;
        s_run = false;
        voice_pause(false);             /* the call is gone: the wake word may listen again */
        if (!keep_state) {
            state_set(OS_ASSIST_IDLE, NULL);
        }
        xSemaphoreGive(s_gate);
    }
}

/* ---- public API ---- */

static void gate_init(void)
{
    portENTER_CRITICAL(&s_gate_mux);
    if (!s_gate) {
        s_gate = xSemaphoreCreateMutexStatic(&s_gate_buf);
    }
    portEXIT_CRITICAL(&s_gate_mux);
}

esp_err_t assistant_start(void)
{
    /* The assistant setting is off: no session, no task, no state change. The setting is read on
     * the caller, like the relay config (the service task must not touch NVS). */
    if (!os_setting_get(OS_SETTING_ASSISTANT, 1)) {
        return ESP_ERR_INVALID_STATE;
    }
    gate_init();
    xSemaphoreTake(s_gate, portMAX_DELAY);

    /* A live session is reused: the caller (andromeda's create) only wants a call, not a second
     * one. A session that is already ending (the user closed the app, or the relay hung up) is
     * replaced once its teardown is done: the request is queued for the service task, never
     * waited for on this caller. */
    const int st = assistant_state();
    if (s_session && !s_stop_req && st != OS_ASSIST_ENDED && st != OS_ASSIST_ERROR) {
        xSemaphoreGive(s_gate);
        return ESP_OK;
    }

    esp_err_t err = ESP_OK;
    assist_cfg_t *cfg = cfg_load(&err);         /* NVS reads are allowed on the caller only */
    if (!cfg) {
        xSemaphoreGive(s_gate);
        return err;
    }
    cfg_free(__atomic_exchange_n(&s_pending, cfg, __ATOMIC_ACQ_REL));  /* replaced request */

    s_session = true;
    state_set(OS_ASSIST_CONNECTING, NULL);      /* the app reads the state right after this call */
    diag_stage("call");
    voice_pause(true);                          /* the call gets the only capture reader */

    if (!s_task) {
        if (xTaskCreatePinnedToCoreWithCaps(assistant_task, "assist", ASSIST_STACK, NULL,
                                            ASSIST_PRIO, &s_task, ASSIST_CORE,
                                            MALLOC_CAP_SPIRAM) != pdPASS) {
            s_task = NULL;
            s_session = false;
            cfg_free(__atomic_exchange_n(&s_pending, NULL, __ATOMIC_ACQ_REL));
            voice_pause(false);
            state_set(OS_ASSIST_ERROR, "internal");
            xSemaphoreGive(s_gate);
            return ESP_ERR_NO_MEM;
        }
    } else {
        xTaskNotifyGive(s_task);
    }
    xSemaphoreGive(s_gate);
    return ESP_OK;
}

void assistant_stop(void)
{
    if (!s_task) {
        return;
    }
    gate_init();
    xSemaphoreTake(s_gate, portMAX_DELAY);
    if (s_pending) {
        /* The start was not picked up yet: cancel it here. Flagging the session instead would be
         * lost, because a new session clears the flag when it begins. */
        cfg_free(__atomic_exchange_n(&s_pending, NULL, __ATOMIC_ACQ_REL));
        if (!s_run) {
            s_session = false;
            voice_pause(false);
            state_set(OS_ASSIST_IDLE, NULL);
        }
        xSemaphoreGive(s_gate);
        return;
    }
    if (s_session) {
        /* Flag only: the service task sends "end", plays the hangup cue to the end, tears the
         * session down and publishes idle. andromeda's destroy returns at once (no black frame). */
        s_stop_req = true;
    }
    xSemaphoreGive(s_gate);
}
