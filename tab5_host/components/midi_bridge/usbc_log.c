// USB-C's log: an app's ESP_LOG lines to the Bluetooth UART and to a terminal on the CDC port. One pump for every app that takes
// USB-C as a device, so their lines are cut, queued and dropped alike. The ring and which task drains it stay the app's: PHOTON
// Host drains from a task of its own, and an app can drain from its LVGL task between console commands.
#include <stdatomic.h>

#include "midi_bridge.h"
#include "tusb.h"
#include "usbc_ring.h"

static usbc_ring_t s_ring;
static uint32_t s_offset;  // Only the draining task touches this.
static bool s_computer;    // Set before any producer or the draining task starts.
static _Atomic uint32_t s_no_terminal;
static _Atomic uint32_t s_ring_full;

void bridge_usbc_log_init(const bridge_usbc_log_config_t *config)
{
    s_computer = config->computer;
    usbc_ring_init(&s_ring, config->seq, config->slots, config->lines, config->line_bytes);
}

static void ring_vput(const char *fmt, va_list ap)
{
    if (!usbc_log_vput(&s_ring, fmt, ap)) {
        atomic_fetch_add_explicit(&s_ring_full, 1, memory_order_relaxed);
    }
}

// Every ESP_LOG line of the app, on whichever task logged it. It must never wait, because the USB client task logs too.
int bridge_usbc_log_vprintf(const char *fmt, va_list ap)
{
    va_list radio;
    va_copy(radio, ap);
    bridge_ble_uart_vlog(fmt, radio);
    va_end(radio);
    if (!s_computer) {
        return 0;
    }
    if (!tud_cdc_connected()) {
        atomic_fetch_add_explicit(&s_no_terminal, 1, memory_order_relaxed);
    } else {
        ring_vput(fmt, ap);
    }
    return 0;
}

void bridge_usbc_log_cdc_vlog(const char *fmt, va_list ap)
{
    if (s_computer && tud_cdc_connected()) {
        ring_vput(fmt, ap);
    }
}

static uint32_t cdc_write(const void *data, uint32_t len) { return tud_cdc_write(data, len); }

void bridge_usbc_log_drain(bool terminal)
{
    if (terminal) {
        usbc_log_drain(&s_ring, &s_offset, cdc_write);
        tud_cdc_write_flush();
    } else if (s_computer) {
        atomic_fetch_add_explicit(&s_no_terminal, usbc_log_discard(&s_ring, &s_offset), memory_order_relaxed);
    }
}

void bridge_usbc_log_stats(bridge_usbc_log_stats_t *out)
{
    out->ring_depth = usbc_ring_depth(&s_ring);
    out->ring_capacity = usbc_ring_capacity(&s_ring);
    out->ring_deepest = usbc_ring_deepest(&s_ring);
    out->no_terminal = atomic_load_explicit(&s_no_terminal, memory_order_relaxed);
    out->ring_full = atomic_load_explicit(&s_ring_full, memory_order_relaxed);
}
