/*
 * Service console: text commands over the serial lines — USB-Serial/JTAG on the board, UART0 in
 * the emulator. For bring-up and tools (tools/set_time.py), not for users.
 *
 *   time <unix seconds>     set the clock (system time and the RTC), UTC
 *   tz <minutes>            time zone offset east of UTC (setting "tz"), e.g. 180 for Moscow
 *   pace <0|1|2>            frame write pacing without a scan position: 0 burst, 1 at the scan
 *                           speed top-down (default), 2 bottom-up (bring-up experiments, not
 *                           persisted)
 *   rowns <ns>              assumed scan time of one line for pacing 1..2
 */
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "co5300.h"
#include "cst9220.h"
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "esp_attr.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "mbedtls/base64.h"
#if CONFIG_HEAP_TASK_TRACKING
#include "esp_heap_task_info.h"
#endif
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "os_internal.h"
#include "wake_model.h"

static const char *TAG = "os.console";

#define CONSOLE_LINE    96

static uint16_t wav_u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t wav_u32(const uint8_t *p)
{ return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static void run(char *line)
{
    char *arg = strchr(line, ' ');
    if (arg) {
        *arg++ = 0;
    }
    if (!strcmp(line, "time") && arg) {
        const long long t = strtoll(arg, NULL, 10);
        if (t > 1600000000LL) {
            clock_set((time_t)t);
            printf("ok time\n");
            return;
        }
    } else if (!strcmp(line, "tz") && arg) {
        const long m = strtol(arg, NULL, 10);
        if (m >= -720 && m <= 840) {
            os_setting_set(OS_SETTING_TZ, (int32_t)m);
            printf("ok tz\n");
            return;
        }
    } else if (!strcmp(line, "panel") && arg) {
        if (!strcmp(arg, "idle 0") || !strcmp(arg, "idle 1")) {
            co5300_set_idle(arg[5] == '1');
            printf("ok panel %s\n", arg);
            return;
        }
        printf("err usage: panel idle 0|1\n");
        return;
    } else if (!strcmp(line, "madctl") && arg) {
        co5300_set_madctl((uint8_t)strtol(arg, NULL, 16));
        printf("ok madctl\n");
        return;
    } else if (!strcmp(line, "shot")) {
        /* Screenshot: "shot W H" then base64 lines "S:..." of RGB565 (panel byte order), tools/shot.py */
        uint16_t *px = heap_caps_malloc((size_t)OS_SCREEN_W * OS_SCREEN_H * 2, MALLOC_CAP_SPIRAM);
        if (px && frame_capture(px, 1000) && usb_serial_jtag_is_driver_installed()) {
            /* Straight through the USB driver (blocking): stdout's VFS path drops bytes when the
             * host lags. The answer goes to USB only. */
            frame_quiet(true);
            /* No other task may write into the stream mid-line: mute the log while streaming */
            esp_log_level_set("*", ESP_LOG_NONE);
            fflush(stdout);
            char line[540];
            int n = snprintf(line, sizeof(line), "\nshot %d %d\n", OS_SCREEN_W, OS_SCREEN_H);
            usb_serial_jtag_write_bytes(line, (size_t)n, portMAX_DELAY);
            const uint8_t *b = (const uint8_t *)px;
            const size_t total = (size_t)OS_SCREEN_W * OS_SCREEN_H * 2, chunk = 384;
            for (size_t off = 0; off < total; off += chunk) {
                size_t len = 0;
                line[0] = 'S';
                line[1] = ':';
                mbedtls_base64_encode((unsigned char *)line + 2, sizeof(line) - 3, &len, b + off,
                                      total - off < chunk ? total - off : chunk);
                line[2 + len] = '\n';
                usb_serial_jtag_write_bytes(line, len + 3, portMAX_DELAY);
            }
            free(px);
            usb_serial_jtag_write_bytes("ok shot\n", 8, portMAX_DELAY);
            esp_log_level_set("*", ESP_LOG_INFO);   /* the project logs at INFO */
            frame_quiet(false);
            return;
        }
        free(px);
    } else if (!strcmp(line, "wifi")) {
        if (!arg || !strcmp(arg, "status")) {
            os_wifi_status_t st;
            os_wifi_get_status(&st);
            printf("state %d ssid '%s' rssi %d ip %s mac %s\n", st.state, st.ssid, st.rssi, st.ip, st.mac);
        } else if (!strcmp(arg, "scan")) {
            os_wifi_scan();
        } else if (!strcmp(arg, "list")) {
            static EXT_RAM_BSS_ATTR os_wifi_ap_t aps[32];
            const size_t n = os_wifi_scan_results(aps, 32);
            for (size_t i = 0; i < n; i++) {
                printf("%4d %s%s %s\n", aps[i].rssi, aps[i].secure ? "L" : "-", aps[i].saved ? "S" : "-", aps[i].ssid);
            }
        } else if (!strncmp(arg, "join ", 5)) {
            /* wifi join <ssid> [password]: the SSID must not contain spaces here */
            char *ssid = arg + 5, *pass = strchr(ssid, ' ');
            if (pass) {
                *pass++ = 0;
            }
            if (os_wifi_connect(ssid, pass) != ESP_OK) {
                printf("err wifi join\n");
                return;
            }
        } else if (!strncmp(arg, "forget ", 7)) {
            os_wifi_forget(arg + 7);
        } else if (!strncmp(arg, "period ", 7) || !strncmp(arg, "window ", 7)) {
            /* wifi period/window <seconds>: sleep-policy timing, for battery tests */
            const bool window = arg[0] == 'w';
            const int s = (int)strtol(arg + 7, NULL, 10);
            if (!wifi_set_sleep_timing(window, s)) {
                printf("err wifi %s <seconds>\n", window ? "window" : "period");
                return;
            }
            printf("ok wifi %s %d\n", window ? "window" : "period", s);
            return;
        } else {
            printf("err usage: wifi [status|scan|list|join <ssid> [pass]|forget <ssid>|period <s>|window <s>]\n");
            return;
        }
        printf("ok wifi\n");
        return;
    } else if (!strcmp(line, "bt")) {
        if (arg && !strcmp(arg, "scan")) {
            os_bt_scan(8);
        } else if (arg && !strcmp(arg, "list")) {
            static EXT_RAM_BSS_ATTR os_bt_device_t devs[48];
            const size_t n = os_bt_scan_results(devs, 48);
            for (size_t i = 0; i < n; i++) {
                printf("%4d %02x:%02x:%02x:%02x:%02x:%02x %s\n", devs[i].rssi, devs[i].addr[5], devs[i].addr[4],
                       devs[i].addr[3], devs[i].addr[2], devs[i].addr[1], devs[i].addr[0], devs[i].name);
            }
        } else {
            char addr[18];
            os_bt_get_address(addr);
            printf("address '%s'\n", addr);
        }
        printf("ok bt\n");
        return;
    } else if ((!strcmp(line, "tap") || !strcmp(line, "swipe")) && arg) {
        /* tap x y | swipe x0 y0 x1 y1 [ms]: synthetic touch, samples every 10 ms like the panel */
        int v[5] = { 0, 0, 0, 0, 300 };
        const int n = sscanf(arg, "%d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4]);
        if (n >= 2) {
            if (n < 4) {
                v[2] = v[0];
                v[3] = v[1];
                v[4] = 60;
            }
            const int steps = v[4] / 10 > 1 ? v[4] / 10 : 1;
            for (int i = 0; i <= steps; i++) {
                cst9220_inject(v[0] + (v[2] - v[0]) * i / steps, v[1] + (v[3] - v[1]) * i / steps, true);
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            cst9220_inject(v[2], v[3], false);
            printf("ok %s\n", line);
            return;
        }
    } else if (!strcmp(line, "audio") && arg) {
        /* audio tone <hz> <ms> | audio play <path.wav> | audio vol <0..100> | audio ref */
        if (!strncmp(arg, "tone ", 5)) {
            int hz = 0, ms = 0, db = AUDIO_TEST_DB;
            if (sscanf(arg + 5, "%d %d %d", &hz, &ms, &db) < 2 || hz < 20 || hz > 8000 || ms < 10 || ms > 10000) {
                printf("err usage: audio tone <20..8000 Hz> <10..10000 ms>\n");
                return;
            }
            if (audio_play_start() != ESP_OK) {
                printf("err audio tone start\n");
                return;
            }
            audio_set_test_level_db(db);          /* clamps to -20 dB or quieter */
            static int16_t pcm[320];
            const int total = ms * 16;      /* samples at 16 kHz */
            for (int done = 0; done < total; ) {
                const int frames = total - done > 320 ? 320 : total - done;
                for (int i = 0; i < frames; i++) {
                    const float t = (float)(done + i) * (float)hz / 16000.0f;
                    pcm[i] = (int16_t)(sinf(t * 6.2831853f) * 2000.0f);
                }
                const size_t n = audio_play_write(pcm, (size_t)frames, 1000);
                if (n == 0) {
                    printf("err audio tone write\n");
                    break;
                }
                done += (int)n;
            }
            audio_play_stop();
        } else if (!strncmp(arg, "play ", 5)) {
            FILE *f = fopen(arg + 5, "rb");
            if (!f) {
                printf("err audio play open '%s'\n", arg + 5);
                return;
            }
            uint8_t riff[12];
            bool ok = fread(riff, 1, sizeof(riff), f) == sizeof(riff) &&
                      !memcmp(riff, "RIFF", 4) && !memcmp(riff + 8, "WAVE", 4);
            bool fmt = false, played = false;
            if (ok && audio_play_start() != ESP_OK) {
                ok = false;
            }
            if (ok) {
                static int16_t pcm[320];
                while (ok) {
                    uint8_t ch[8];
                    if (fread(ch, 1, sizeof(ch), f) != sizeof(ch)) {
                        break;
                    }
                    const uint32_t len = wav_u32(ch + 4);
                    if (!memcmp(ch, "fmt ", 4)) {
                        uint8_t h[16];
                        if (len < 16 || fread(h, 1, 16, f) != 16) { ok = false; break; }
                        fmt = wav_u16(h) == 1 && wav_u16(h + 2) == 1 && wav_u32(h + 4) == 16000 &&
                              wav_u16(h + 14) == 16;
                        if (len > 16 && fseek(f, (long)(len - 16), SEEK_CUR) != 0) { ok = false; break; }
                    } else if (!memcmp(ch, "data", 4)) {
                        if (!fmt) { ok = false; break; }
                        played = true;
                        size_t left = len;
                        while (left >= sizeof(int16_t)) {
                            size_t n = left / sizeof(int16_t);
                            if (n > 320) { n = 320; }
                            if (fread(pcm, sizeof(int16_t), n, f) != n ||
                                audio_play_write(pcm, n, 1000) != n) { ok = false; break; }
                            left -= n * sizeof(int16_t);
                        }
                        break;
                    } else if (fseek(f, (long)len + (long)(len & 1u), SEEK_CUR) != 0) {
                        ok = false;
                    }
                }
                audio_play_stop();
            }
            fclose(f);
            if (!ok || !played) {
                printf("err audio play (need 16 kHz mono 16-bit PCM wav)\n");
                return;
            }
        } else if (!strcmp(arg, "ref")) {
            /* Play 1 kHz for 1 s and compare the microphone and the ES8311 tap. Run with the
             * microphone service idle: while voice runs, both share 10 ms RX blocks. */
            const bool was_running = audio_running();
            if (audio_start() != ESP_OK || audio_play_start() != ESP_OK) {
                printf("err audio ref start\n");
                if (!was_running) { audio_stop(); }
                return;
            }
            audio_set_test_level_db(AUDIO_TEST_DB);
            static int16_t mic[320], ref[320], pcm[320];
            long long sm = 0, sr = 0;
            size_t cnt = 0;
            for (int blk = 0; blk < 50 && cnt < 16000; blk++) {     /* 50 x 20 ms = 1 s */
                for (int i = 0; i < 320; i++) {
                    const float t = (float)(blk * 320 + i) * 1000.0f / 16000.0f;
                    pcm[i] = (int16_t)(sinf(t * 6.2831853f) * 2000.0f);
                }
                if (audio_play_write(pcm, 320, 1000) != 320 || !audio_read_ref(mic, ref, 320, 1000)) {
                    printf("err audio ref read\n");
                    break;
                }
                for (int i = 0; i < 320; i++) {
                    sm += mic[i] < 0 ? -mic[i] : mic[i];
                    sr += ref[i] < 0 ? -ref[i] : ref[i];
                }
                cnt += 320;
            }
            printf("ref mic %.1f ref %.1f (mean |x|, %u samples, 1 kHz tone)\n",
                   cnt ? (double)sm / (double)cnt : 0.0, cnt ? (double)sr / (double)cnt : 0.0, (unsigned)cnt);
            audio_play_stop();
            if (!was_running) { audio_stop(); }
        } else if (!strcmp(arg, "delay")) {
            if (assistant_state() != OS_ASSIST_IDLE) {
                printf("err audio delay (call active)\n");
                return;
            }
            int d = 0;
            if (audio_delay_probe(&d) != ESP_OK) {
                printf("err audio delay\n");
                return;
            }
            printf("delay %d samples (%.1f ms)\n", d, d * 1000.0 / 16000.0);
        } else if (!strcmp(arg, "slots") || !strncmp(arg, "slots ", 6)) {
            const int db = arg[5] ? atoi(arg + 6) : AUDIO_TEST_DB;
            if (audio_slot_levels(db) != ESP_OK) {
                printf("err audio slots\n");
                return;
            }
        } else if (!strncmp(arg, "vol ", 4)) {
            const int v = atoi(arg + 4);
            if (v < 0 || v > 100) {
                printf("err usage: audio vol <0..100>\n");
                return;
            }
            (void)os_setting_set(OS_SETTING_VOLUME, v);
            audio_set_volume(v);
        } else {
            printf("err usage: audio tone <hz> <ms> [db] | slots [db] | delay | play <path.wav> | vol <0..100> | ref\n");
            return;
        }
        printf("ok audio\n");
        return;
    } else if (!strcmp(line, "set") && arg) {
        /* set <key> <value>: any system setting (wifi, bt, autolock, bright, ...), as the UI would */
        char *val = strchr(arg, ' ');
        if (val) {
            *val++ = 0;
            if (os_setting_set(arg, (int32_t)strtol(val, NULL, 10)) == ESP_OK) {
                printf("ok set\n");
                return;
            }
        } else {
            /* set <key>: show the stored value, or that it was never written */
            if (os_setting_present(arg)) {
                printf("%s = %ld\n", arg, (long)os_setting_get(arg, 0));
            } else {
                printf("%s is not set\n", arg);
            }
            return;
        }
    } else if (!strcmp(line, "voice") && (!arg || strncmp(arg, "wake", 4))) {
        /* voice | voice log 0|1 | voice cutoff 0..255 | voice replay /storage/x.wav [stop] */
        if (!arg) {
            char st[160];
            voice_status(st, sizeof(st));
            printf("%s\n", st);
        } else if (!strncmp(arg, "log ", 4)) {
            voice_set_log(atoi(arg + 4) != 0);
        } else if (!strncmp(arg, "cutoff ", 7)) {
            voice_set_cutoff(atoi(arg + 7));
        } else if (!strncmp(arg, "replay ", 7)) {
            /* voice replay <path.wav> [stop]: `stop` runs the stop model, not the wake model */
            char *path = arg + 7;
            char *sep = strrchr(path, ' ');
            const bool stop = sep && !strcmp(sep + 1, "stop");
            if (stop) {
                *sep = '\0';
            }
            if (voice_replay(path, stop) != ESP_OK) {
                printf("err voice replay\n");
                return;
            }
        } else {
            printf("err usage: voice [log 0|1|cutoff N|replay PATH [stop]|wake]\n");
            return;
        }
        printf("ok voice\n");
        return;
    } else if (!strcmp(line, "voice") && arg && !strcmp(arg, "wake")) {
        /* As if the configured wake word was heard (also in the emulator): the assistant opens */
        os_event_t ev = { .id = OS_EVT_WAKE_WORD, .value = 255 };
        strncpy(ev.key, WAKE_MODEL_KEY, sizeof(ev.key) - 1);
        os_publish(&ev);
        printf("ok voice\n");
        return;
    } else if (!strcmp(line, "assistant") && arg) {
        /* assistant start | stop | state */
        if (!strcmp(arg, "start")) {
            const esp_err_t err = assistant_start();
            if (err != ESP_OK) {
                printf("err assistant start %s\n", esp_err_to_name(err));
                return;
            }
        } else if (!strcmp(arg, "stop")) {
            assistant_stop();
        } else if (!strcmp(arg, "state")) {
            printf("assistant state %d\n", assistant_state());
            return;
        } else {
            printf("err usage: assistant start|stop|state\n");
            return;
        }
        printf("ok assistant\n");
        return;
    } else if (!strcmp(line, "net") && arg) {
        /* net window | net get <url> | net ws <url> <text> */
        char *sub = arg;
        char *rest = strchr(sub, ' ');
        if (rest) {
            *rest++ = 0;
        }
        if (!strcmp(sub, "window") && !rest) {
            os_net_window_t w = { 0 };
            os_net_window(&w);
            if (w.open && w.ms_left < 0) {
                printf("window open, unrestricted\n");   /* station kept up: foreground or wifi_sleep=1 */
            } else if (w.open) {
                printf("window open, %d ms left\n", w.ms_left);
            } else {
                printf("window closed, next in %d ms\n", w.ms_next);
            }
            printf("ok net\n");
            return;
        }
        if (!strcmp(sub, "get") && rest) {
            const size_t in_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            const size_t ps_before = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
            const int id = os_net_request("GET", rest, NULL, NULL, 0);
            if (id < 0) {
                printf("err net get %d\n", id);
                return;
            }
            os_net_result_t res = { 0 };
            size_t in_low = in_before, ps_low = ps_before;
            for (int i = 0; i < 650 && !os_net_result(id, &res); i++) {   /* 65 s cap */
                const size_t in = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                const size_t ps = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
                in_low = in < in_low ? in : in_low;
                ps_low = ps < ps_low ? ps : ps_low;
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            if (res.status == 0) {
                printf("err net get timeout\n");
                os_net_free(id);
                return;
            }
            printf("status %d len %u truncated %d elapsed %u ms heap internal %+d psram %+d\n", res.status,
                   (unsigned)res.len, res.truncated, (unsigned)res.elapsed_ms,
                   -(int)(in_before - in_low), -(int)(ps_before - ps_low));
            char head[201];
            const size_t n = res.len < 200 ? res.len : 200;
            const char *b = res.body;
            for (size_t i = 0; i < n; i++) {
                head[i] = (b[i] >= 32 && b[i] < 127) || b[i] == '\n' || b[i] == '\t' ? b[i] : '.';
            }
            head[n] = 0;
            printf("%s\n", head);
            os_net_free(id);
            printf("ok net\n");
            return;
        }
        if (!strcmp(sub, "ws") && rest) {
            char *url = rest;
            char *text = strchr(url, ' ');
            if (text) {
                *text++ = 0;
            }
            const int id = os_net_ws_open(url, NULL);
            if (id < 0) {
                printf("err net ws %d\n", id);
                return;
            }
            for (int i = 0; i < 100 && os_net_ws_state(id) < OS_NET_WS_OPEN; i++) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            if (os_net_ws_state(id) != OS_NET_WS_OPEN) {
                printf("err net ws state %d\n", (int)os_net_ws_state(id));
                os_net_free(id);
                return;
            }
            if (text) {
                os_net_ws_send(id, text, strlen(text), false);
            }
            for (int i = 0; i < 50; i++) {
                char buf[512];
                bool binary = false;
                const int n = os_net_ws_recv(id, buf, sizeof(buf), &binary);
                if (n > 0) {
                    printf("ws %s %d '%.*s'\n", binary ? "bin" : "txt", n, n, buf);
                }
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            os_net_ws_close(id);
            os_net_free(id);
            printf("ok net\n");
            return;
        }
        printf("err usage: net window | net get <url> | net ws <url> <text>\n");
        return;
    } else if (!strcmp(line, "alarm") && arg) {
        /* alarm list | alarm set <id> <HH:MM> [days 0..127] | alarm del <id> | alarm test <id> */
        if (!strcmp(arg, "list")) {
            os_alarm_t a[OS_ALARM_MAX];
            const size_t n = os_alarm_list(a, OS_ALARM_MAX);
            for (size_t i = 0; i < n; i++) {
                printf("%u %02u:%02u %s days %02x '%s' snd %u vol %u\n", a[i].id, a[i].hour, a[i].minute,
                       a[i].enabled ? "on " : "off", a[i].days, a[i].label, a[i].sound, a[i].volume);
            }
            const int64_t next = os_alarm_next();
            printf("next %lld ringing %d\n", (long long)next, os_alarm_ringing());
        } else if (!strncmp(arg, "set ", 4)) {
            unsigned id = 0, hh = 0, mm = 0, days = 0;
            char label[24] = "";
            if (sscanf(arg + 4, "%u %u:%u %u %23[^\n]", &id, &hh, &mm, &days, label) < 3 || id >= OS_ALARM_MAX ||
                hh > 23 || mm > 59 || days > 127) {
                printf("err usage: alarm set <id> <HH:MM> [days] [label]\n");
                return;
            }
            os_alarm_t a = { .id = (uint8_t)id, .enabled = true, .hour = (uint8_t)hh, .minute = (uint8_t)mm,
                             .days = (uint8_t)days, .sound = 0, .snooze = true, .volume = 60 };
            snprintf(a.label, sizeof(a.label), "%s", label);
            if (os_alarm_set(&a) != ESP_OK) {
                printf("err alarm set\n");
                return;
            }
        } else if (!strncmp(arg, "del ", 4)) {
            os_alarm_delete((uint8_t)atoi(arg + 4));
        } else if (!strncmp(arg, "test ", 5)) {
            /* Ring an alarm now: set it to the current local minute, every day, and let the
             * 1 Hz scheduler pick it up */
            const time_t now = time(NULL) + (time_t)os_setting_get(OS_SETTING_TZ, OS_TZ_DEFAULT) * 60;
            const struct tm *lt = gmtime(&now);
            if (!lt) {
                printf("err alarm test (clock)\n");
                return;
            }
            /* Quiet by default: a test must not wake the house at night */
            os_alarm_t a = { .id = (uint8_t)atoi(arg + 5), .enabled = true, .hour = (uint8_t)lt->tm_hour,
                             .minute = (uint8_t)lt->tm_min, .days = 0x7F, .sound = 1, .snooze = true,
                             .volume = 12 };
            snprintf(a.label, sizeof(a.label), "Проверка");
            if (os_alarm_set(&a) != ESP_OK) {
                printf("err alarm test\n");
                return;
            }
        } else {
            printf("err usage: alarm list|set <id> <HH:MM> [days] [label]|del <id>|test <id>\n");
            return;
        }
        printf("ok alarm\n");
        return;
    } else if (!strcmp(line, "power") && arg && !strcmp(arg, "stats")) {
        char buf[256];
        frame_power_stats(buf, sizeof(buf));
        printf("%s\n", buf);
        printf("ok power stats\n");
        return;
    } else if (!strcmp(line, "weather")) {
        /* weather | weather refresh | weather city <имя> */
        if (!arg) {
            os_weather_t w;
            if (!os_weather_get(&w)) {
                printf("no data\n");
            } else {
                printf("%s %+d° %s, %d..%d°, updated %us ago\n", w.city, w.temp_c, os_weather_text(w.code), w.tmin_c,
                       w.tmax_c, (unsigned)w.updated_s);
            }
        } else if (!strcmp(arg, "refresh")) {
            os_weather_refresh();
        } else if (!strncmp(arg, "city ", 5)) {
            const esp_err_t err = os_weather_set_city(arg + 5);
            if (err != ESP_OK) {
                printf("err weather city %s\n", esp_err_to_name(err));
                return;
            }
        } else {
            printf("err usage: weather [refresh|city <имя>]\n");
            return;
        }
        printf("ok weather\n");
        return;
    } else if (!strcmp(line, "ota")) {
        /* ota [status|version|check|install] */
        if (!arg || !strcmp(arg, "status")) {
            char avail[16] = "";
            ota_available(avail, sizeof(avail));
            printf("state %d progress %d available '%s'\n", ota_state(), ota_progress(), avail);
        } else if (!strcmp(arg, "version")) {
            printf("%s\n", esp_app_get_description()->version);
        } else if (!strcmp(arg, "check")) {
            if (ota_check() != ESP_OK) {
                printf("err ota check\n");
                return;
            }
        } else if (!strcmp(arg, "install")) {
            if (ota_install() != ESP_OK) {
                printf("err ota install\n");
                return;
            }
        } else {
            printf("err usage: ota [status|version|check|install]\n");
            return;
        }
        printf("ok ota\n");
        return;
    } else if (!strcmp(line, "crash")) {
        /* crash [clear]: reset reason, RTC breadcrumbs, core dump image in flash */
        const bool clear = arg && !strcmp(arg, "clear");
        if (arg && !clear) {
            printf("err usage: crash [clear]\n");
            return;
        }
        diag_report(clear);
        printf("ok crash\n");
        return;
    } else if (!strcmp(line, "mem")) {
        static const struct { const char *name; uint32_t caps; } kinds[] = {
            { "internal", MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT }, { "dma", MALLOC_CAP_DMA },
            { "psram", MALLOC_CAP_SPIRAM },
        };
        for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
            printf("%-8s free %7u  largest %7u  min %7u  total %7u\n", kinds[i].name,
                   (unsigned)heap_caps_get_free_size(kinds[i].caps), (unsigned)heap_caps_get_largest_free_block(kinds[i].caps),
                   (unsigned)heap_caps_get_minimum_free_size(kinds[i].caps), (unsigned)heap_caps_get_total_size(kinds[i].caps));
        }
#if CONFIG_HEAP_TASK_TRACKING
        {   /* With CONFIG_HEAP_TASK_TRACKING (diagnostic builds): who holds internal RAM and PSRAM */
            static task_stat_t tasks[32];
            static heap_stat_t heaps[256];
            static heap_task_block_t blocks[1];
            heap_all_tasks_stat_t all = { .task_count = 32, .stat_arr = tasks, .heap_count = 256,
                                          .heap_stat_start = heaps, .alloc_count = 0, .alloc_stat_start = blocks };
            if (heap_caps_get_all_task_stat(&all) == ESP_OK) {
                for (size_t t = 0; t < all.task_count; t++) {
                    size_t in = 0, ps = 0;
                    for (size_t h = 0; h < tasks[t].heap_count; h++) {
                        if (tasks[t].heap_stat[h].caps & MALLOC_CAP_SPIRAM) {
                            ps += tasks[t].heap_stat[h].current_usage;
                        } else {
                            in += tasks[t].heap_stat[h].current_usage;
                        }
                    }
                    printf("task %-16s %s internal %7u psram %7u\n", tasks[t].name, tasks[t].is_alive ? "alive" : "dead ",
                           (unsigned)in, (unsigned)ps);
                }
            }
        }
#endif
        printf("ok mem\n");
        return;
    } else if (!strcmp(line, "bat")) {
        if (arg && !strcmp(arg, "clear")) {
            power_drain_reset();
            printf("ok bat clear\n");
            return;
        }
        int pct;
        bool charging;
        power_get(&pct, &charging);
        printf("bat %d%% %d mV %s\n", pct, power_vbat(), charging ? "charging" : "on battery");
        if (charging) {
            printf("(the drain below is from the last minutes on the battery)\n");
        }
        static const int win[3] = { 10, 30, 60 };
        for (int i = 0; i < 3; i++) {
            int span = 0;
            const float d = power_drain_span(win[i], &span);
            if (isnan(d)) {
                printf("drain %d min: — (needs %d min on the battery)\n", win[i], win[i]);
            } else {
                /* The AXP2101 has no current ADC, so the gauge over time is the measurement;
                 * the mA figure is that slope scaled by the battery capacity. One gauge step
                 * (1 %) over the window is the resolution: 60 / span minutes per hour. */
                printf("drain %d min: %.1f ± %.1f %% per hour over %d min, ~%.0f ± %.0f mA at %d mAh\n",
                       win[i], (double)d, span > 0 ? 60.0 / (double)span : 0.0, span,
                       (double)(d * (float)BAT_CAPACITY_MAH / 100.0f),
                       span > 0 ? 60.0 * (float)BAT_CAPACITY_MAH / 100.0f / (float)span : 0.0,
                       BAT_CAPACITY_MAH);
            }
        }
        int sspan = 0, drop = 0;
        const float sess = power_drain_session(&sspan, &drop);
        if (isnan(sess)) {
            printf("session: — (needs two minutes on the battery)\n");
        } else {
            printf("session: %d %% in %d min (%.1f %% per hour, ~%.0f mA at %d mAh)\n", drop, sspan,
                   (double)sess, (double)(sess * (float)BAT_CAPACITY_MAH / 100.0f), BAT_CAPACITY_MAH);
        }
        printf("ok bat\n");
        return;
    } else if (!strcmp(line, "pmuw") && arg) {
        unsigned reg = 0, val = 0;
        if (sscanf(arg, "%x %x", &reg, &val) == 2 && power_reg_write(reg, val)) {
            printf("ok pmuw %02x=%02x\n", reg, val);
        } else {
            printf("err usage: pmuw <reg hex> <value hex>\n");
        }
        return;
    } else if (!strcmp(line, "regs") && arg) {
        unsigned from = 0, to = 0;
        if (sscanf(arg, "%x %x", &from, &to) == 2) {
            power_dump_range(from, to);
            printf("ok regs\n");
        } else {
            printf("err usage: regs <from hex> <to hex>\n");
        }
        return;
    } else if (!strcmp(line, "pmu")) {
        power_dump();
        printf("ok pmu\n");
        return;
    } else if (!strcmp(line, "pace") && arg) {
        int mode, row_ns;
        frame_get_pacing(&mode, &row_ns);
        frame_set_pacing(atoi(arg), row_ns);
        frame_get_pacing(&mode, &row_ns);
        printf("ok pace %d rowns %d\n", mode, row_ns);
        return;
    } else if (!strcmp(line, "rowns") && arg) {
        int mode, row_ns;
        frame_get_pacing(&mode, &row_ns);
        frame_set_pacing(mode, atoi(arg));
        frame_get_pacing(&mode, &row_ns);
        printf("ok pace %d rowns %d\n", mode, row_ns);
        return;
    }
    printf("err usage: time <unix> | tz <minutes> | pace <0|1|2> | rowns <ns> | madctl <hex> | pmu | power stats | mem | ota ... | crash [clear] | shot"
           " | alarm ... | set <key> <value> | tap | swipe | wifi [period|window <s>] ... | bt [scan|list]\n");
}

/* Bytes from one line source into its line buffer; runs complete lines */
typedef struct {
    char buf[CONSOLE_LINE];
    int n;
} line_t;

static void feed(line_t *l, const uint8_t *b, int n)
{
    for (int i = 0; i < n; i++) {
        if (b[i] == '\n' || b[i] == '\r') {
            if (l->n) {
                l->buf[l->n] = 0;
                run(l->buf);
                l->n = 0;
            }
        } else if (l->n < CONSOLE_LINE - 1) {
            l->buf[l->n++] = (char)b[i];
        }
    }
}

static void console_task(void *arg)
{
    (void)arg;
    static line_t usb, uart;
    uint8_t b[64];
    for (;;) {
        int n = usb_serial_jtag_read_bytes(b, sizeof(b), pdMS_TO_TICKS(20));
        if (n > 0) {
            feed(&usb, b, n);
        }
        n = uart_read_bytes(UART_NUM_0, b, sizeof(b), pdMS_TO_TICKS(20));
        if (n > 0) {
            feed(&uart, b, n);
        }
    }
}

void console_start(void)
{
    usb_serial_jtag_driver_config_t usb = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    usb.tx_buffer_size = 4096;  /* screenshots ("shot") stream ~600 KB through the driver */
    const bool usb_ok = usb_serial_jtag_is_driver_installed() || usb_serial_jtag_driver_install(&usb) == ESP_OK;
    const bool uart_ok = uart_is_driver_installed(UART_NUM_0) ||
                         uart_driver_install(UART_NUM_0, 256, 0, 0, NULL, 0) == ESP_OK;
    if (!(usb_ok && uart_ok) ||
        /* Internal stack: commands read NVS and /storage, and flash access with the cache off
         * asserts on a PSRAM stack (esp_task_stack_is_sane_cache_disabled) */
        xTaskCreatePinnedToCore(console_task, "console", 6144, NULL, 1, NULL, 0) != pdPASS) {
        ESP_LOGW(TAG, "no service console");
    }
}
