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
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "os_internal.h"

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
    printf("err usage: time <unix> | tz <minutes> | pace <0|1|2> | rowns <ns> | madctl <hex>\n");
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
    const bool usb_ok = usb_serial_jtag_is_driver_installed() || usb_serial_jtag_driver_install(&usb) == ESP_OK;
    const bool uart_ok = uart_is_driver_installed(UART_NUM_0) ||
                         uart_driver_install(UART_NUM_0, 256, 0, 0, NULL, 0) == ESP_OK;
    if (!(usb_ok && uart_ok) ||
        xTaskCreatePinnedToCore(console_task, "console", 3072, NULL, 1, NULL, 0) != pdPASS) {
        ESP_LOGW(TAG, "no service console");
    }
}
