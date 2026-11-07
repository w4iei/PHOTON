// Asks PHOTON for the latest values of every board while the page's switch is on. PHOTON says nothing about a key until its note-on, and its `trace` follows
// one sensor at a time, while `data <node>` answers with all of a board's. So this is how the page sees a key coming up, and draws a chord, without changing
// PHOTON's firmware: one reading per board per period, timed on arrival. Each answer is a frame on PHOTON's RS-485 bus and about 200 bytes on its console.
#include <stdatomic.h>
#include <stdio.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host_api.h"

static const char *TAG = "host_poll";

#define POLL_PERIOD_MS 10
#define POLL_CORE 1
#define POLL_PRIORITY 2  // With the log: everything MIDI needs is above this.
#define POLL_STACK 2560

static _Atomic uint32_t s_nodes;

void host_poll_set(uint32_t nodes)
{
    atomic_store_explicit(&s_nodes, nodes, memory_order_relaxed);
}

static void poll_task(void *arg)
{
    (void)arg;
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&last, pdMS_TO_TICKS(POLL_PERIOD_MS));
        const uint32_t nodes = atomic_load_explicit(&s_nodes, memory_order_relaxed);
        for (unsigned node = 1; node <= HOST_PHOTON_MAX_NODE; node++) {
            if ((nodes >> node) & 1u) {
                char line[12];
                snprintf(line, sizeof line, "data %u", node);
                bridge_photon_console_send(line);  // Never waits. A full queue only costs this reading.
            }
        }
    }
}

void host_poll_start(void)
{
    if (xTaskCreatePinnedToCore(poll_task, "host_poll", POLL_STACK, NULL, POLL_PRIORITY, NULL, POLL_CORE) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the poll task");
    }
}
