/*
 * System bus: events published from any task, consumed on the UI task each frame.
 * (One consumer for now; services that get their own tasks will get their own queues.)
 */
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "os_internal.h"

#define BUS_DEPTH 32

static const char *TAG = "os.bus";
static QueueHandle_t s_queue;

esp_err_t bus_init(void)
{
    s_queue = xQueueCreate(BUS_DEPTH, sizeof(os_event_t));
    return s_queue ? ESP_OK : ESP_ERR_NO_MEM;
}

void os_publish(const os_event_t *event)
{
    if (!s_queue || xQueueSend(s_queue, event, 0) != pdTRUE) {
        ESP_LOGW(TAG, "event %u dropped (queue full)", event->id);
    }
    frame_wake();       /* the UI loop idles while the screen is asleep: an event is a reason to run */
}

bool bus_receive(os_event_t *out)
{
    return s_queue && xQueueReceive(s_queue, out, 0) == pdTRUE;
}
