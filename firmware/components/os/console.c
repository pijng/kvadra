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
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "co5300.h"
#include "cst9220.h"
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "esp_attr.h"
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
        } else {
            printf("err usage: wifi [status|scan|list|join <ssid> [pass]|forget <ssid>]\n");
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
    } else if (!strcmp(line, "set") && arg) {
        /* set <key> <value>: any system setting (wifi, bt, autolock, bright, ...), as the UI would */
        char *val = strchr(arg, ' ');
        if (val) {
            *val++ = 0;
            if (os_setting_set(arg, (int32_t)strtol(val, NULL, 10)) == ESP_OK) {
                printf("ok set\n");
                return;
            }
        }
    } else if (!strcmp(line, "voice") && (!arg || strncmp(arg, "wake", 4))) {
        /* voice | voice log 0|1 | voice cutoff 0..255 | voice replay /storage/x.wav */
        if (!arg) {
            char st[160];
            voice_status(st, sizeof(st));
            printf("%s\n", st);
        } else if (!strncmp(arg, "log ", 4)) {
            voice_set_log(atoi(arg + 4) != 0);
        } else if (!strncmp(arg, "cutoff ", 7)) {
            voice_set_cutoff(atoi(arg + 7));
        } else if (!strncmp(arg, "replay ", 7)) {
            if (voice_replay(arg + 7) != ESP_OK) {
                printf("err voice replay\n");
                return;
            }
        } else {
            printf("err usage: voice [log 0|1|cutoff N|replay PATH|wake]\n");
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
    } else if (!strcmp(line, "net") && arg) {
        /* net get <url> | net ws <url> <text> */
        char *sub = arg;
        char *rest = strchr(sub, ' ');
        if (rest) {
            *rest++ = 0;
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
        printf("err usage: net get <url> | net ws <url> <text>\n");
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
    printf("err usage: time <unix> | tz <minutes> | pace <0|1|2> | rowns <ns> | madctl <hex> | pmu | mem | shot"
           " | set <key> <value> | tap | swipe | wifi ... | bt [scan|list]\n");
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
        xTaskCreatePinnedToCoreWithCaps(console_task, "console", 6144, NULL, 1, NULL, 0,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGW(TAG, "no service console");
    }
}
