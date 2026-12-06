/*
 * Wake word service: listens for the configured wake word (wake_model.h) while OS_SETTING_MIC
 * and OS_SETTING_ASSISTANT are both on.
 *
 * One long-lived "voice" task (core 0, prio 2, 4 KB internal stack) owns the audio capture,
 * the feature frontend and the streaming model. The UI task only enqueues a command; the heavy
 * work (ES7210/I2S start, AllocateTensors, inference) runs on the service task, so a mic toggle
 * never stalls a frame. The task and its queue are created lazily by the first enable: a boot
 * with either setting off costs no task, no audio and no model. Once created the task stays
 * resident — blocked on its queue while the service is off — so a later enable is a queue send
 * and no create/delete race exists; voice_set_enabled() stays a plain non-blocking call.
 *
 * Capture: audio_read() gives 160 mono int16 samples (10 ms). Each block goes to the frontend;
 * every feature frame (10 ms) goes to the model, which invokes every third frame (30 ms) and
 * returns a uint8 probability. Detection uses the mean of the last 5 probabilities against the
 * cutoff from wake_model.h, after a warm-up and with a cooldown.
 *
 * Calls: voice_pause(true) stops the reads for the duration of an assistant session. The model,
 * the feature frontend and the I2S capture stay initialised, so resume is instant (no
 * AllocateTensors, no ES7210 bring-up); audio_read() splits the stream between concurrent
 * readers, so leaving the wake word reading would chop the call's uplink to ~30 blocks/s.
 *
 * Internal buffers are deliberately tiny: the 320 B PCM block and the 40 B feature frame are
 * static, the 5-byte probability window is static; no WAV-sized arrays live on the stack.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "os_internal.h"
#include "voice_features.h"
#include "voice_model.h"
#include "wake_model.h"

/* The selected wake model from components/os/CMakeLists.txt EMBED_FILES (target_add_binary_data).
 * The same symbols are read here rather than in voice_model.cc, because the service decides which
 * model an instance gets (the wake word or, for a replay, the stop model). */
extern const uint8_t wake_model_start[] WAKE_MODEL_START_SYMBOL;
extern const uint8_t wake_model_end[] WAKE_MODEL_END_SYMBOL;
extern const uint8_t stop_model_start[] STOP_MODEL_START_SYMBOL;
extern const uint8_t stop_model_end[] STOP_MODEL_END_SYMBOL;

#define TAG                 "os.voice"

#define BLOCK_SAMPLES       160                 /* 10 ms at 16 kHz */
#define BLOCK_BYTES         (BLOCK_SAMPLES * 2)
#define WINDOW_SIZE         5                   /* manifest "sliding_window_size" */
#define READ_TIMEOUT_MS     100

/* §1.5: ESPHome ignores the first MIN_SLICES_BEFORE_DETECTION = 100 inferences, i.e. 3 s at one
 * inference per 30 ms. The window is still filled meanwhile. */
#define WARMUP_INFERENCES   100

/* After a detection the same 100-inference "cool-off" is needed; the service uses the shorter
 * ~2 s asked for by the service spec: 2000 ms / 30 ms = 67 inferences. */
#define COOLDOWN_INFERENCES 67

#define QUEUE_DEPTH         4
#define VOICE_PATH_MAX      128                 /* replay path, a queue payload */
#define START_RETRY_US      (30 * 1000 * 1000)  /* back off after a failed start (no ES7210) */

typedef enum {
    VOICE_OFF,
    VOICE_LISTENING,
    VOICE_REPLAY,
} voice_state_t;

typedef enum {
    VOICE_CMD_SET,                              /* reconcile to s_want */
    VOICE_CMD_REPLAY,
    VOICE_CMD_PAUSE,                            /* wake the task when s_paused changed */
} voice_cmd_type_t;

typedef struct {
    voice_cmd_type_t type;
    bool stop;                                  /* replay: run the stop model, not the wake model */
    char path[PATH_MAX];
} voice_cmd_t;

static const char *state_name(voice_state_t state);
static void listen_start(void);
static void listen_stop(void);
static void listen_block(void);
static void replay_run(const char *path, bool stop_word);
static void inference_result(int p, bool replay, int cutoff);

/* Command queue: the only way into the service task from the UI/console tasks. */
static QueueHandle_t s_queue;
static TaskHandle_t s_task;

/* Shared with the UI/console tasks (single word reads/writes are atomic on the ESP32). */
static volatile bool s_want;                    /* MIC && ASSISTANT (last requested state) */
static volatile bool s_paused;                  /* a call owns the capture: do not read audio */
static volatile voice_state_t s_state;
static volatile int s_cutoff = WAKE_MODEL_CUTOFF;
static volatile bool s_log;                     /* print p and the activity level */
static volatile bool s_abort_replay;            /* mic turned off while replaying */
static volatile uint32_t s_inferences;
static volatile uint32_t s_detections;
static volatile uint32_t s_frames;
static volatile int s_last_avg;
static volatile size_t s_arena_used;
static int64_t s_retry_at_us;                   /* earliest automatic start retry */
/* Frontend and model instances, owned by the service task: the wake word while listening, a
 * temporary stop-word detector during `voice replay ... stop`. Both live in PSRAM. */
static vf_t *s_vf;
static vm_t *s_vm;
/* Owned by the service task only; the resident internal RAM is 320 + 40 + 5 B. */
static int16_t s_pcm[BLOCK_SAMPLES];            /* one 10 ms block, also the replay read buffer */
static int8_t s_frame[40];                      /* one frontend frame */
static uint8_t s_window[WINDOW_SIZE];
static int s_window_pos;
static int s_warmup;
static int s_cooldown;
static int s_fail_streak;
static bool s_fail_logged;
static uint32_t s_replay_base;                  /* s_frames when the current replay started */

/* ---- helpers ---- */

static uint16_t rd_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static const char *state_name(voice_state_t state)
{
    switch (state) {
    case VOICE_LISTENING:
        return "listening";
    case VOICE_REPLAY:
        return "replay";
    default:
        return "off";
    }
}

static void reset_session(void)
{
    memset(s_window, 0, sizeof s_window);
    s_window_pos = 0;
    s_warmup = WARMUP_INFERENCES;
    s_cooldown = 0;
    s_fail_streak = 0;
    s_fail_logged = false;
}

/* Probability from the model: slide the window, count warm-up/cool-off and detect. */
static void inference_result(int p, bool replay, int cutoff)
{
    if (p < 0) {
        return;
    }
    s_inferences++;

    s_window[s_window_pos] = (uint8_t)p;
    s_window_pos = (s_window_pos + 1) % WINDOW_SIZE;
    unsigned sum = 0;
    for (int i = 0; i < WINDOW_SIZE; i++) {
        sum += s_window[i];
    }
    int avg = (int)(sum / WINDOW_SIZE);
    s_last_avg = avg;

    if (replay || s_log) {
        ESP_LOGI(TAG, "voice p=%d avg=%d", p, avg);
    }

    if (s_warmup > 0) {
        s_warmup--;
        return;
    }
    if (s_cooldown > 0) {
        s_cooldown--;
        return;
    }

    if (cutoff < 0) {
        cutoff = 0;
    } else if (cutoff > 255) {
        cutoff = 255;
    }
    if (sum >= (unsigned)cutoff * WINDOW_SIZE) {
        s_detections++;
        if (replay) {
            ESP_LOGI(TAG, "voice detect frame=%u avg=%d",
                     (unsigned)(s_frames - s_replay_base), avg);
        } else {
            os_event_t ev = { .id = OS_EVT_WAKE_WORD, .value = avg };
            memcpy(ev.key, WAKE_MODEL_KEY, sizeof WAKE_MODEL_KEY);
            os_publish(&ev);
            ESP_LOGI(TAG, "detected avg=%d", avg);
        }
        s_cooldown = COOLDOWN_INFERENCES;
        memset(s_window, 0, sizeof s_window);
        s_window_pos = 0;
        vm_reset(s_vm);
    }
}

/* ---- listening ---- */

static void listen_start(void)
{
    esp_err_t err = audio_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "microphone: %s; service stays off", esp_err_to_name(err));
        s_retry_at_us = esp_timer_get_time() + START_RETRY_US;
        return;
    }
    vf_t *vf = vf_open();
    vm_t *vm = vf ? vm_open(wake_model_start, (size_t)(wake_model_end - wake_model_start),
                            WAKE_MODEL_ARENA_SIZE)
                  : NULL;
    if (!vf || !vm) {
        ESP_LOGE(TAG, "%s: no memory", vf ? "model" : "frontend");
        vm_close(vm);
        vf_close(vf);
        audio_stop();
        s_retry_at_us = esp_timer_get_time() + START_RETRY_US;
        return;
    }
    s_vf = vf;
    s_vm = vm;
    s_arena_used = vm_arena_used(s_vm);
    reset_session();
    s_state = VOICE_LISTENING;
    s_retry_at_us = 0;
    ESP_LOGI(TAG, "listening (%s, cutoff %d, warm-up %d inferences)", WAKE_MODEL_WORD, s_cutoff,
             WARMUP_INFERENCES);
}

/* Reverse order of the start: model, features, capture. */
static void listen_stop(void)
{
    vm_close(s_vm);
    s_vm = NULL;
    vf_close(s_vf);
    s_vf = NULL;
    audio_stop();
    s_state = VOICE_OFF;
    s_warmup = 0;
    s_cooldown = 0;
    memset(s_window, 0, sizeof s_window);
    s_window_pos = 0;
    ESP_LOGI(TAG, "stopped");
}

/*
 * Speech activity for apps (the assistant closes when nobody speaks).
 *
 * A fixed level cannot work: the ES7210 gain and the room set the scale, so the detector tracks a
 * noise floor instead. The floor is a per-block EMA of the level with a slow (~2 s) rise and a fast
 * (~0.2 s) fall, so it follows the quiet room and drops as soon as the room goes quiet. The rise is
 * skipped inside a speech run: with an unconditional 2 s rise the floor climbed past level / 2.5
 * after ~0.65 s of non-stop speech, which is exactly the "closes although the user talks" bug.
 * Speech must beat 2.5x the floor, or ACTIVITY_MIN for a digitally silent room, for ACTIVITY_HITS
 * blocks inside a sliding ~100 ms window, which rejects single clicks. Events go out at most every
 * 250 ms while speech lasts; with the voice log on the three numbers print every 250 ms so the
 * thresholds can be tuned on a board. All state is static and O(1).
 */
#define ACTIVITY_MIN        8           /* mean |sample|: digital-silence guard. Board: quiet room 2-3, speech 10-45 */
#define ACTIVITY_HITS       3           /* above-threshold blocks needed inside the window */
#define ACTIVITY_WINDOW     10          /* window length in 10 ms blocks, i.e. ~100 ms */
#define ACTIVITY_PERIOD_US  250000      /* event (and log) period while speech lasts */
#define FLOOR_RISE_BLOCKS   200         /* 200 * 10 ms ~ 2 s: learn the room, but not inside speech */
#define FLOOR_FALL_BLOCKS   20          /* 20 * 10 ms ~ 0.2 s: drop once the room goes quiet */
#define FLOOR_SHIFT         8           /* the floor is kept in Q8, i.e. in 1/256 level units */

static void activity(const int16_t *pcm)
{
    static uint32_t floor_q8 = (uint32_t)ACTIVITY_MIN << FLOOR_SHIFT; /* noise floor, Q8 of level */
    static uint16_t hits_mask;          /* bit n: block n ago was above the threshold */
    static int hits;                    /* set bits in hits_mask */
    static int64_t event_us;
    static int64_t log_us;
    uint32_t sum = 0;
    for (int i = 0; i < BLOCK_SAMPLES; i++) {
        sum += (uint32_t)(pcm[i] < 0 ? -pcm[i] : pcm[i]);
    }
    const uint32_t level = sum / BLOCK_SAMPLES;

    /* 2.5x the floor; Q8 means floor * 5 / 512 is exactly 2.5 / 256. */
    uint32_t thr = floor_q8 * 5u / 512u;
    if (thr < ACTIVITY_MIN) {
        thr = ACTIVITY_MIN;
    }

    /* Slide the ~100 ms window: bit ACTIVITY_WINDOW is the block that just fell out of it. */
    const unsigned above = level > thr;
    hits_mask = (uint16_t)((hits_mask << 1) | above);
    hits += (int)above - (int)((hits_mask >> ACTIVITY_WINDOW) & 1u);
    const bool speech = hits >= ACTIVITY_HITS;

    /* Follow the room: rise slowly, but never while speaking; fall fast either way. */
    const uint32_t target = level << FLOOR_SHIFT;
    if (target > floor_q8) {
        if (!speech) {
            floor_q8 += (target - floor_q8) / FLOOR_RISE_BLOCKS;
        }
    } else {
        floor_q8 -= (floor_q8 - target) / FLOOR_FALL_BLOCKS;
    }

    const int64_t now = esp_timer_get_time();
    if (s_log && now - log_us >= ACTIVITY_PERIOD_US) {
        log_us = now;
        ESP_LOGI(TAG, "voice level=%lu floor=%lu speech=%d", (unsigned long)level,
                 (unsigned long)(floor_q8 >> FLOOR_SHIFT), speech ? 1 : 0);
    }
    if (!speech || now - event_us < ACTIVITY_PERIOD_US) {
        return;
    }
    event_us = now;
    os_publish(&(os_event_t){ .id = OS_EVT_VOICE_ACTIVITY, .value = (int32_t)(level > 255 * 64 ? 255 : level / 64) });
}

/* One 10 ms block: read, features, model. A failed read is logged once per streak and backed
 * off so a missing/stopped capture does not flood the log or spin the task. */
static void listen_block(void)
{
    if (!audio_read(s_pcm, BLOCK_SAMPLES, READ_TIMEOUT_MS)) {
        if (!s_fail_logged) {
            ESP_LOGW(TAG, "audio read failed; retrying");
            s_fail_logged = true;
        }
        if (s_fail_streak < 5) {
            s_fail_streak++;
        }
        vTaskDelay(pdMS_TO_TICKS(20U << (unsigned)s_fail_streak));
        return;
    }
    s_fail_logged = false;
    s_fail_streak = 0;

    activity(s_pcm);
    if (vf_feed(s_vf, s_pcm, s_frame)) {
        s_frames++;
        inference_result(vm_push(s_vm, s_frame), false, s_cutoff);
    }
}

/* ---- replay ---- */

/* Position f at the first PCM byte of a 16 kHz mono 16-bit WAV; false when the file is not one
 * (or is broken). Unknown-size data chunks (0xFFFFFFFF) are accepted and read to EOF. */
static bool wav_seek_data(FILE *f, uint32_t *data_size)
{
    uint8_t hdr[12];
    if (fread(hdr, 1, sizeof hdr, f) != sizeof hdr || memcmp(hdr, "RIFF", 4) != 0 ||
        memcmp(hdr + 8, "WAVE", 4) != 0) {
        ESP_LOGE(TAG, "replay: not a RIFF/WAVE file");
        return false;
    }
    bool have_fmt = false;
    for (;;) {
        uint8_t ch[8];
        if (fread(ch, 1, sizeof ch, f) != sizeof ch) {
            ESP_LOGE(TAG, "replay: truncated WAV");
            return false;
        }
        uint32_t len = rd_u32(ch + 4);
        if (memcmp(ch, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            if (len < sizeof fmt || fread(fmt, 1, sizeof fmt, f) != sizeof fmt) {
                ESP_LOGE(TAG, "replay: bad fmt chunk");
                return false;
            }
            uint16_t tag = rd_u16(fmt);
            uint16_t channels = rd_u16(fmt + 2);
            uint32_t rate = rd_u32(fmt + 4);
            uint16_t align = rd_u16(fmt + 12);
            uint16_t bits = rd_u16(fmt + 14);
            if (tag != 1 || channels != 1 || rate != 16000 || align != 2 || bits != 16) {
                ESP_LOGE(TAG, "replay: need 16 kHz mono 16-bit PCM (tag %u, %u ch, %u Hz, %u bit)",
                         tag, channels, (unsigned)rate, bits);
                return false;
            }
            have_fmt = true;
            long skip = (long)(len - sizeof fmt) + (long)(len & 1U);
            if (skip != 0 && fseek(f, skip, SEEK_CUR) != 0) {
                return false;
            }
        } else if (memcmp(ch, "data", 4) == 0) {
            if (!have_fmt) {
                ESP_LOGE(TAG, "replay: data chunk before fmt");
                return false;
            }
            *data_size = len;
            return true;
        } else {
            long skip = (long)len + (long)(len & 1U);
            if (skip != 0 && fseek(f, skip, SEEK_CUR) != 0) {
                return false;
            }
        }
    }
}

/* Run a WAV through exactly the live path (frontend -> frame -> model -> window), pausing the
 * microphone. `stop_word` selects the stop model and its manifest cutoff instead of the wake
 * model, so the test clips under /storage/test can be scored without the call. Runs on the
 * service task; each inference is printed. Detections are counted and printed but not published,
 * so a replay cannot launch the assistant app. */
static void replay_run(const char *path, bool stop_word)
{
    const bool was_listening = (s_state == VOICE_LISTENING);
    if (was_listening) {
        audio_stop();                           /* pause capture; features/model are rebuilt */
    }
    vm_close(s_vm);
    s_vm = NULL;
    vf_close(s_vf);
    s_vf = NULL;

    s_state = VOICE_REPLAY;
    s_abort_replay = false;

    const uint8_t *model_start = stop_word ? stop_model_start : wake_model_start;
    const uint8_t *model_end = stop_word ? stop_model_end : wake_model_end;
    const size_t arena = stop_word ? STOP_MODEL_ARENA_SIZE : WAKE_MODEL_ARENA_SIZE;
    const int cutoff = stop_word ? STOP_MODEL_CUTOFF : s_cutoff;

    vf_t *vf = vf_open();
    vm_t *vm = vf ? vm_open(model_start, (size_t)(model_end - model_start), arena) : NULL;
    if (!vf || !vm) {
        ESP_LOGE(TAG, "replay: init failed (%s)", vf ? "model" : "frontend");
        vm_close(vm);
        vf_close(vf);
        s_state = VOICE_OFF;
        if (was_listening && s_want) {
            listen_start();
        }
        return;
    }
    s_vf = vf;
    s_vm = vm;
    s_arena_used = vm_arena_used(s_vm);

    FILE *f = fopen(path, "rb");
    if (!f) {
        ESP_LOGE(TAG, "replay: cannot open %s", path);
        vm_close(s_vm);
        s_vm = NULL;
        vf_close(s_vf);
        s_vf = NULL;
        s_state = VOICE_OFF;
        if (was_listening && s_want) {
            listen_start();
        }
        return;
    }

    memset(s_window, 0, sizeof s_window);
    s_window_pos = 0;
    s_warmup = 0;                               /* a test clip is shorter than the 3 s warm-up */
    s_cooldown = 0;
    s_abort_replay = false;
    s_replay_base = s_frames;
    vm_reset(s_vm);

    uint32_t data_size = 0;
    uint32_t left = 0;
    bool unlimited = false;
    uint32_t triggers = s_detections;
    if (!wav_seek_data(f, &data_size)) {
        fclose(f);
        goto done;
    }
    unlimited = (data_size == 0xFFFFFFFFU);
    left = data_size;
    ESP_LOGI(TAG, "replay %s%s (%s)", stop_word ? "stop: " : "", path,
             unlimited ? "until EOF" : "PCM");

    /* The ESP32 is little-endian, so fread() into int16_t is already WAV sample order. */
    while (!s_abort_replay) {
        if (!unlimited && left < BLOCK_BYTES) {
            break;
        }
        if (fread(s_pcm, 1, BLOCK_BYTES, f) != BLOCK_BYTES) {
            break;
        }
        if (!unlimited) {
            left -= BLOCK_BYTES;
        }
        if (vf_feed(s_vf, s_pcm, s_frame)) {
            s_frames++;
            inference_result(vm_push(s_vm, s_frame), true, cutoff);
        }
    }
    fclose(f);

    ESP_LOGI(TAG, "voice replay: frames=%u triggers=%u%s",
             (unsigned)(s_frames - s_replay_base), (unsigned)(s_detections - triggers),
             s_abort_replay ? " (aborted)" : "");

done:
    vm_close(s_vm);
    s_vm = NULL;
    vf_close(s_vf);
    s_vf = NULL;
    memset(s_window, 0, sizeof s_window);
    s_window_pos = 0;
    s_warmup = 0;
    s_cooldown = 0;
    s_state = VOICE_OFF;
    s_abort_replay = false;
    if (was_listening && s_want) {
        listen_start();                         /* mic was on: resume with fresh state */
    }
}

/* ---- task ---- */

static void voice_handle(const voice_cmd_t *cmd)
{
    switch (cmd->type) {
    case VOICE_CMD_SET:
        s_retry_at_us = 0;
        if (!s_want) {
            if (s_state == VOICE_LISTENING) {
                listen_stop();
            }
        } else if (s_state == VOICE_OFF) {
            listen_start();
        }
        break;
    case VOICE_CMD_REPLAY:
        replay_run(cmd->path, cmd->stop);
        break;
    case VOICE_CMD_PAUSE:
        break;                          /* the s_paused flag carries the state; this wakes us */
    }
}

static void voice_task(void *arg)
{
    (void)arg;
    for (;;) {
        voice_cmd_t cmd;
        if (s_state == VOICE_OFF) {
            /* Commands wake us. While the service is off there is nothing else to do, so the
             * task sleeps on the queue; a wanted-but-failed start retries slowly instead. */
            const TickType_t wait = s_want ? pdMS_TO_TICKS(500) : portMAX_DELAY;
            if (xQueueReceive(s_queue, &cmd, wait) == pdTRUE) {
                voice_handle(&cmd);
                continue;
            }
            if (s_state == VOICE_OFF && s_want && esp_timer_get_time() >= s_retry_at_us) {
                listen_start();
            }
            continue;
        }

        while (xQueueReceive(s_queue, &cmd, 0) == pdTRUE) {
            voice_handle(&cmd);
        }
        if (s_state == VOICE_LISTENING) {
            if (!s_want) {
                listen_stop();
                continue;
            }
            if (s_paused) {
                /* A call owns the microphone. Keep the model and the capture as they are and
                 * wait for the resume command (voice_pause also posts one). */
                if (xQueueReceive(s_queue, &cmd, pdMS_TO_TICKS(20)) == pdTRUE) {
                    voice_handle(&cmd);
                }
                continue;
            }
            listen_block();
        }
    }
}

/* ---- public API ---- */

/* Creates the service task and its queue once, on the first enable. Called from the shell task
 * (the single writer of the setting), so no lock is needed for the `s_queue` check. */
static bool service_create(void)
{
    if (s_queue) {
        return true;
    }
    QueueHandle_t queue = xQueueCreate(QUEUE_DEPTH, sizeof(voice_cmd_t));
    if (!queue) {
        ESP_LOGE(TAG, "cannot create the command queue");
        return false;
    }
    s_queue = queue;                            /* the task reads it immediately when it starts */
    TaskHandle_t task = NULL;
    if (xTaskCreatePinnedToCore(voice_task, "voice", 4096, NULL, 2, &task, 0) != pdPASS) {
        ESP_LOGE(TAG, "cannot create the task");
        s_queue = NULL;
        vQueueDelete(queue);
        return false;
    }
    s_task = task;
    ESP_LOGI(TAG, "service started");
    return true;
}

void voice_start(void)
{
    /* Seed audio.c's cached volume here, on the boot task (an internal stack): the playback path
     * must not read NVS, because the assistant and playback tasks run on PSRAM stacks and an NVS
     * read there trips the cache-disabled stack assert. Later changes arrive through
     * os_setting_set() -> audio_set_volume(). This runs even when the service stays off. */
    audio_set_volume((int)os_setting_get(OS_SETTING_VOLUME, OS_VOLUME_DEFAULT));
    /* The initial state is mic && assistant. With either off nothing is created here: no task,
     * no audio, no model; the first enable creates the service. */
    voice_set_enabled(os_setting_get(OS_SETTING_MIC, 1) != 0 &&
                      os_setting_get(OS_SETTING_ASSISTANT, 1) != 0);
}

/* Non-blocking: a call owns the capture. Nothing is freed — the model, the frontend and the I2S
 * capture stay as they are, so the wake word is back the moment the call ends; only the reads
 * stop (one block at most, ~10 ms, before the task sees the flag). */
void voice_pause(bool paused)
{
    if (s_paused == paused) {
        return;
    }
    s_paused = paused;
    if (!s_queue) {
        return;
    }
    const voice_cmd_t cmd = { .type = VOICE_CMD_PAUSE };
    if (xQueueSend(s_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full");
    }
    ESP_LOGI(TAG, "%s", paused ? "paused (call)" : "resumed");
}

/* Non-blocking: the service task owns starting/stopping the microphone and the model. The task
 * is created on the first enable; disabling before that only records the wanted state. */
void voice_set_enabled(bool on)
{
    s_want = on;
    if (!s_queue) {
        if (!on || !service_create()) {
            return;
        }
    }
    if (!on && s_state == VOICE_REPLAY) {
        s_abort_replay = true;
    }
    const voice_cmd_t cmd = { .type = VOICE_CMD_SET };
    if (xQueueSend(s_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "command queue full");
    }
}

/* Runtime cutoff override, 0..255 (the console "voice cutoff" test knob). */
void voice_set_cutoff(int c255)
{
    if (c255 < 0) {
        c255 = 0;
    } else if (c255 > 255) {
        c255 = 255;
    }
    s_cutoff = c255;
}

/* Print every inference probability ("voice p=NNN avg=NNN") and, every 250 ms,
 * "voice level=L floor=F speech=S" for tuning the activity thresholds. */
void voice_set_log(bool on)
{
    s_log = on;
}

void voice_status(char *out, size_t n)
{
    snprintf(out, n, "%s inferences=%lu detections=%lu avg=%d arena=%u cutoff=%d log=%d",
             state_name(s_state), (unsigned long)s_inferences, (unsigned long)s_detections,
             s_last_avg, (unsigned)(s_state == VOICE_OFF ? 0 : s_arena_used), s_cutoff,
             s_log ? 1 : 0);
}

/* For the power line: "off" with the model and the capture released, "listening", "replay" */
const char *voice_state_name(void)
{
    return state_name(s_state);
}

/* Queue a WAV replay (16 kHz mono 16-bit PCM). `stop_word` runs the stop model with its manifest
 * cutoff instead of the wake model (console: `voice replay <path> stop`). Returns after queueing;
 * the log carries the per-inference probabilities, the detections and the summary line. */
esp_err_t voice_replay(const char *wav_path, bool stop_word)
{
    if (!wav_path || !wav_path[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t len = strlen(wav_path);
    if (len >= VOICE_PATH_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    voice_cmd_t cmd = { .type = VOICE_CMD_REPLAY, .stop = stop_word };
    memcpy(cmd.path, wav_path, len + 1);
    if (xQueueSend(s_queue, &cmd, 0) != pdTRUE) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
