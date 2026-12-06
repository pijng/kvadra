#include "cst9220.h"

#include <string.h>

#include "board.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "cst9220";

#define REG_REPORT          0xD000
#define REG_CMD_MODE        0xD101
#define REG_NORMAL_MODE     0xD109
#define REG_RESOLUTION      0xD1F8
#define REG_CHECKCODE       0xD1FC
#define REG_PROJECT_ID      0xD204

#define REPORT_LEN          10
#define REPORT_ACK          0xAB
#define STATUS_PRESSED      0x06
#define LIFT_TIMEOUT_US     60000
#define I2C_TIMEOUT_MS      20
#define TASK_PRIO           (configMAX_PRIORITIES - 3)
#define TASK_STACK          3072
#define TASK_CORE           0

static struct {
    i2c_master_dev_handle_t dev;
    TaskHandle_t task;
    volatile int64_t irq_t_us;
    portMUX_TYPE mux;
    void (*volatile report_hook)(void);
    bool have_latest;
    cst9220_sample_t latest;
    cst9220_sample_t ring[CST9220_HISTORY_LEN];
    size_t ring_head;                   /* next write slot */
    size_t ring_count;
    uint32_t reports;
} s = {
    .mux = portMUX_INITIALIZER_UNLOCKED,
};

void cst9220_set_report_hook(void (*hook)(void))
{
    s.report_hook = hook;
}

static void IRAM_ATTR int_isr(void *arg)
{
    (void)arg;
    s.irq_t_us = esp_timer_get_time();
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s.task, &woken);
    if (woken) {
        portYIELD_FROM_ISR();
    }
}

static esp_err_t read_reg(uint16_t reg, uint8_t *buf, size_t n)
{
    const uint8_t addr[2] = { reg >> 8, reg & 0xFF };
    return i2c_master_transmit_receive(s.dev, addr, sizeof(addr), buf, n, I2C_TIMEOUT_MS);
}

static esp_err_t write_cmd(uint16_t reg)
{
    const uint8_t b[2] = { reg >> 8, reg & 0xFF };
    return i2c_master_transmit(s.dev, b, sizeof(b), I2C_TIMEOUT_MS);
}

static void publish(const cst9220_sample_t *smp, bool counted)
{
    portENTER_CRITICAL(&s.mux);
    s.latest = *smp;
    s.have_latest = true;
    s.ring[s.ring_head] = *smp;
    s.ring_head = (s.ring_head + 1) % CST9220_HISTORY_LEN;
    if (s.ring_count < CST9220_HISTORY_LEN) {
        s.ring_count++;
    }
    if (counted) {
        s.reports++;
    }
    portEXIT_CRITICAL(&s.mux);
    /* Wake the UI loop (it idles while the screen is asleep); outside the lock */
    void (*hook)(void) = s.report_hook;
    if (hook) {
        hook();
    }
}

static int16_t clamp_coord(int v);

void cst9220_inject(int x, int y, bool down)
{
    const cst9220_sample_t smp = { .x = clamp_coord(x), .y = clamp_coord(y), .down = down,
                                   .t_us = esp_timer_get_time() };
    publish(&smp, false);
}

static int16_t clamp_coord(int v)
{
    return (int16_t)(v < 0 ? 0 : v > BOARD_LCD_WIDTH - 1 ? BOARD_LCD_WIDTH - 1 : v);
}

static void reader_task(void *arg)
{
    (void)arg;
    bool down = false;
    int16_t last_x = 0, last_y = 0;
    int64_t last_report_us = 0;
    uint32_t errors = 0;

    for (;;) {
        TickType_t wait = portMAX_DELAY;
        if (down) {
            int64_t left_us = last_report_us + LIFT_TIMEOUT_US - esp_timer_get_time();
            wait = left_us > 0 ? pdMS_TO_TICKS((left_us + 999) / 1000) : 0;
            if (wait == 0 && left_us > 0) {
                wait = 1;
            }
        }
        if (ulTaskNotifyTake(pdTRUE, wait) == 0) {
            if (down && esp_timer_get_time() - last_report_us >= LIFT_TIMEOUT_US) {
                down = false;
                const cst9220_sample_t lift = {
                    .x = last_x, .y = last_y, .down = false, .t_us = esp_timer_get_time(),
                };
                publish(&lift, false);
            }
            continue;
        }

        const int64_t t_us = s.irq_t_us;
        uint8_t b[REPORT_LEN];
        esp_err_t err = read_reg(REG_REPORT, b, sizeof(b));
        if (err == ESP_OK) {
            static const uint8_t ack[3] = { REG_REPORT >> 8, REG_REPORT & 0xFF, REPORT_ACK };
            err = i2c_master_transmit(s.dev, ack, sizeof(ack), I2C_TIMEOUT_MS);
        }
        if (err != ESP_OK || b[6] != REPORT_ACK) {
            if ((errors++ & 0xFF) == 0) {
                ESP_LOGW(TAG, "bad report (%s, b6=0x%02x), %lu so far", esp_err_to_name(err),
                         err == ESP_OK ? b[6] : 0, (unsigned long)errors);
            }
            continue;
        }

        const bool pressed = (b[0] & 0x0F) == STATUS_PRESSED && (b[5] & 0x7F) > 0;
        cst9220_sample_t smp = { .t_us = t_us, .down = pressed };
        if (pressed) {
            const int x_raw = (b[1] << 4) | (b[3] >> 4);
            const int y_raw = (b[2] << 4) | (b[3] & 0x0F);
            /* Panel mounting as on the board: the picture is turned a quarter turn (MADCTL
             * 0x00, co5300.c), which puts the controller's raw axes along the picture axes.
             * The former base mapping (x = W-1-y_raw, y = x_raw) composed with the
             * three-quarter turn it needed in the old orientation is the identity
             * (x = x_raw, y = y_raw). */
            last_x = clamp_coord(x_raw);
            last_y = clamp_coord(y_raw);
        }
        smp.x = last_x;
        smp.y = last_y;
        down = pressed;
        last_report_us = t_us;
        publish(&smp, true);
    }
}

static esp_err_t read_chip_info(void)
{
    uint8_t code[4], res[4], id[4];

    ESP_RETURN_ON_ERROR(write_cmd(REG_CMD_MODE), TAG, "no answer at 0x%02x", BOARD_I2C_ADDR_CST9220);
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(read_reg(REG_CHECKCODE, code, sizeof(code)), TAG, "checkcode");
    ESP_RETURN_ON_ERROR(read_reg(REG_RESOLUTION, res, sizeof(res)), TAG, "resolution");
    ESP_RETURN_ON_ERROR(read_reg(REG_PROJECT_ID, id, sizeof(id)), TAG, "project id");
    ESP_RETURN_ON_ERROR(write_cmd(REG_NORMAL_MODE), TAG, "normal mode");

    const uint32_t checkcode = code[0] | (code[1] << 8) | (code[2] << 16) | ((uint32_t)code[3] << 24);
    ESP_LOGI(TAG, "checkcode 0x%08lx%s, resolution %ux%u, project 0x%04x, chip 0x%04x",
             (unsigned long)checkcode, (checkcode & 0xFFFF0000u) == 0xCACA0000u ? "" : " (unexpected)",
             res[0] | (res[1] << 8), res[2] | (res[3] << 8), id[0] | (id[1] << 8), id[2] | (id[3] << 8));
    return ESP_OK;
}

esp_err_t cst9220_init(i2c_master_bus_handle_t bus)
{
    ESP_RETURN_ON_FALSE(bus && !s.dev, ESP_ERR_INVALID_STATE, TAG, "no bus or already initialised");

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BOARD_I2C_ADDR_CST9220,
        .scl_speed_hz = BOARD_I2C_HZ,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &dev_cfg, &s.dev), TAG, "add device");

    const gpio_config_t rst = {
        .pin_bit_mask = 1ULL << BOARD_TP_RESET,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&rst);
    gpio_set_level(BOARD_TP_RESET, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(BOARD_TP_RESET, 1);
    vTaskDelay(pdMS_TO_TICKS(50));

    esp_err_t err = read_chip_info();
    if (err != ESP_OK) {
        i2c_master_bus_rm_device(s.dev);
        s.dev = NULL;
        return err;
    }

    if (xTaskCreatePinnedToCore(reader_task, "cst9220", TASK_STACK, NULL, TASK_PRIO, &s.task, TASK_CORE) != pdPASS) {
        i2c_master_bus_rm_device(s.dev);
        s.dev = NULL;
        return ESP_ERR_NO_MEM;
    }

    const gpio_config_t irq = {
        .pin_bit_mask = 1ULL << BOARD_TP_INT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&irq), TAG, "int gpio");
    err = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
    ESP_RETURN_ON_FALSE(err == ESP_OK || err == ESP_ERR_INVALID_STATE, err, TAG, "isr service");
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(BOARD_TP_INT, int_isr, NULL), TAG, "isr handler");
    return ESP_OK;
}

bool cst9220_get_latest(cst9220_sample_t *out)
{
    portENTER_CRITICAL(&s.mux);
    const bool have = s.have_latest;
    *out = s.latest;
    portEXIT_CRITICAL(&s.mux);
    return have;
}

size_t cst9220_get_history(cst9220_sample_t *out, size_t max)
{
    portENTER_CRITICAL(&s.mux);
    const size_t n = max < s.ring_count ? max : s.ring_count;
    size_t idx = (s.ring_head + CST9220_HISTORY_LEN - n) % CST9220_HISTORY_LEN;
    for (size_t i = 0; i < n; i++) {
        out[i] = s.ring[idx];
        idx = (idx + 1) % CST9220_HISTORY_LEN;
    }
    portEXIT_CRITICAL(&s.mux);
    return n;
}

uint32_t cst9220_report_count(void)
{
    portENTER_CRITICAL(&s.mux);
    const uint32_t n = s.reports;
    portEXIT_CRITICAL(&s.mux);
    return n;
}
