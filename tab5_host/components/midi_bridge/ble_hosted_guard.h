// Force-included into every esp_hosted source by this component's CMakeLists.txt, so the pinned 1.4.7 stays byte for
// byte what the registry serves. That version has no CONFIG_ESP_HOSTED_TRANSPORT_RESTART_ON_FAILURE: on a bus failure it
// calls esp_restart(), and it wraps SDIO register accesses in ESP_ERROR_CHECK. Here a radio failure must leave USB-A and
// USB-C running, so both turn into "this task stops and Bluetooth goes off". A restart can also loop (esp-hosted issue 240).
#pragma once

#include "esp_err.h"
#include "esp_system.h"

// In ble_midi_out.c. Parks the calling task for good, which keeps whatever bus lock it holds away from everyone else.
void bridge_ble_hosted_died(const char *what, esp_err_t err) __attribute__((noreturn));

#undef ESP_ERROR_CHECK
#define ESP_ERROR_CHECK(x)                        \
    do {                                          \
        const esp_err_t hosted_err_ = (x);        \
        if (hosted_err_ != ESP_OK) {              \
            bridge_ble_hosted_died(#x, hosted_err_); \
        }                                         \
    } while (0)

#define esp_restart() bridge_ble_hosted_died("restart request", ESP_FAIL)
