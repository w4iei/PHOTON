// USB-C for this app: who it says it is to a computer, and its log on the CDC port. USB-Serial-JTAG has lost its PHY in this app, so this
// and the Bluetooth UART are the log's only ways out. PHOTON's MIDI going out on the same cable is midi_bridge's, and so is the log's pump,
// which other apps can share. With PHOTON itself on USB-C there is no computer and no TinyUSB, and only the Bluetooth UART is left.
//
//   usbc_log, core 1     Log ring to CDC, # DIAG, and whatever the computer sends goes in the bin.
#include <stdarg.h>
#include <stdatomic.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host_api.h"
#include "tinyusb.h"
#include "tusb.h"
#include "usbc_ring.h"

static const char *TAG = "host_usbc";

#define USBC_PID 0x003A  // PHOTON itself is 0x0039. Distinct, so a computer can tell the Tab5 from the board behind it.

static const bridge_usbc_config_t CONFIG = {
    .vid = BRIDGE_PHOTON_VID,
    .pid = USBC_PID,
    .manufacturer = "PHOTON",
    .product = "PHOTON Host",  // Also the port name a Mac shows.
    .cdc_name = "PHOTON Host Log",
    // The same as PHOTON's. CoreMIDI does not use it: this Mac's MIDI registry names PHOTON's boards "PHOTON Node", their product
    // string, and never "PHOTON MIDI".
    .midi_name = "PHOTON MIDI",
};

// Long enough for an ordinary log line, which comes out marked if it is cut. About 12 KB.
#define LOG_RING_SLOTS 64
#define LOG_SLOT_BYTES 192
_Static_assert((LOG_RING_SLOTS & (LOG_RING_SLOTS - 1)) == 0, "the ring needs a power of two");
_Static_assert(LOG_SLOT_BYTES <= 256, "the slot's length byte has to reach its end");
static _Atomic uint32_t s_log_seq[LOG_RING_SLOTS];
// In PSRAM, so the other apps keep this 12 KB of internal RAM. Plain bytes; the sequence words above order them.
EXT_RAM_BSS_ATTR static uint8_t s_log_slots[LOG_RING_SLOTS * LOG_SLOT_BYTES];

static bool s_computer;  // USB-C is ours to offer a computer. If not, TinyUSB never starts, and no tud_* call is valid. Set before the task starts.

static const char *link_name(bridge_link_t link)
{
    switch (link) {
        case BRIDGE_LINK_NOTHING: return "nothing";
        case BRIDGE_LINK_STARTING: return "starting";
        case BRIDGE_LINK_READY: return "ready";
        case BRIDGE_LINK_MIDI_ONLY: return "midi-only";
        case BRIDGE_LINK_OTHER_DEVICE: return "other-device";
        case BRIDGE_LINK_FAILED: return "failed";
        default: return "?";
    }
}

static const char *ble_name(bridge_ble_state_t state)
{
    switch (state) {
        case BRIDGE_BLE_OFF: return "off";
        case BRIDGE_BLE_ADVERTISING: return "advertising";
        case BRIDGE_BLE_CONNECTED: return "connected";
        default: return "?";
    }
}

static void diag_ring_put(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void diag_ring_put(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    bridge_usbc_log_cdc_vlog(fmt, ap);
    va_end(ap);
    // Only with a central listening. Every 5 s with nobody there, these would soon push out the lines worth keeping for it.
    if (bridge_ble_uart_open()) {
        va_start(ap, fmt);
        bridge_ble_uart_vlog(fmt, ap);
        va_end(ap);
    }
}

// Only ever while a terminal or the Bluetooth UART is reading, so a # DIAG line that is missing means the app has stopped, not that it is quiet.
static void diag_print(void)
{
    static host_snapshot_t model;  // About 700 bytes, so not on this task's stack. Only this task touches it.
    host_model_snapshot(&model);
    bridge_usbc_stats_t usbc;
    bridge_usbc_stats(&usbc);

    const char *const usbc_state =
        !s_computer ? "photon" : (!tud_midi_mounted() ? "unmounted" : (tud_suspended() ? "suspended" : "mounted"));
    diag_ring_put("# DIAG up=%lus photon=%s on %s usb-c=%s ble=%s/%uus\n", (unsigned long)(esp_timer_get_time() / 1000000),
                  link_name(bridge_photon_link_state()), host_photon_port() == BRIDGE_PHOTON_PORT_USB_C ? "usb-c" : "usb-a", usbc_state,
                  ble_name(bridge_ble_state()), (unsigned)bridge_ble_interval_us());
    diag_ring_put("# DIAG midi on=%lu off=%lu usb-c sent=%lu owed=%lu drop=%lu reject=%lu ring=%lu/%lu deepest=%lu "
                  "fifo-full=%lu ble drop=%lu\n",
                  (unsigned long)model.notes_on, (unsigned long)model.notes_off, (unsigned long)usbc.sent,
                  (unsigned long)usbc.owed_sent, (unsigned long)bridge_usbc_midi_dropped(), (unsigned long)usbc.rejected,
                  (unsigned long)usbc.ring_depth, (unsigned long)usbc.ring_capacity, (unsigned long)usbc.ring_deepest,
                  (unsigned long)usbc.fifo_full, (unsigned long)bridge_ble_midi_dropped());
    bridge_photon_stats_t photon;
    bridge_photon_stats(&photon);
    diag_ring_put("# DIAG poll rows=%lu dropped=%lu console-dropped=%lu trace-dropped=%lu\n",
                  (unsigned long)host_model_rows_taken(), (unsigned long)host_model_rows_dropped(),
                  (unsigned long)photon.console_dropped, (unsigned long)host_trace_dropped());
    bridge_usbc_log_stats_t log_stats;
    bridge_usbc_log_stats(&log_stats);
    diag_ring_put("# DIAG log ring=%lu/%lu deepest=%lu drop no-terminal=%lu full=%lu bt-uart=%lu heap internal=%u min=%u psram=%u "
                  "stack midi=%u log=%u\n",
                  (unsigned long)log_stats.ring_depth, (unsigned long)log_stats.ring_capacity, (unsigned long)log_stats.ring_deepest,
                  (unsigned long)log_stats.no_terminal, (unsigned long)log_stats.ring_full, (unsigned long)bridge_ble_uart_lost(),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned)usbc.task_stack_free,
                  (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

// Nothing a computer sends is used. PHOTON gets nothing from this port: this app reads from PHOTON and never changes it, and
// the MIDI port is one way. The MIDI OUT endpoint re-arms only once TinyUSB's 64-byte FIFO has room for a whole packet, so
// unread data would leave it refusing the computer's writes for good. A terminal's input goes the same way, because there
// is no command interface here.
//
// Polled here rather than from tud_midi_rx_cb(): that is one global symbol in an image that can also hold another app that
// reads this same endpoint, and its callback would run there too.
static void discard_from_computer(void)
{
    uint8_t packets[CFG_TUD_MIDI_RX_BUFSIZE];
    if (tud_midi_available() > 0) {
        tud_midi_packet_read_n(packets, sizeof packets / USBC_MIDI_PACKET);
    }
    if (tud_cdc_available() > 0) {
        tud_cdc_read_flush();
    }
}

#define LOG_POLL_MS 5
#define DIAG_PERIOD_MS 5000

// The bottom of the priority list: everything here can wait, and MIDI must not wait for any of it.
static void log_task(void *arg)
{
    (void)arg;
    bool had_terminal = false;
    bool had_radio = false;
    TickType_t last_diag = 0;
    // Started before TinyUSB, and stays here if its install fails: the class drivers' state is not valid until then.
    while (s_computer && !bridge_usbc_up()) {
        vTaskDelay(pdMS_TO_TICKS(LOG_POLL_MS));
    }
    for (;;) {
        if (s_computer) {
            discard_from_computer();
        }
        const bool terminal = s_computer && tud_cdc_connected();
        const bool radio = bridge_ble_uart_open();
        const TickType_t now = xTaskGetTickCount();
        if ((terminal && !had_terminal) || (radio && !had_radio) ||
            ((terminal || radio) && now - last_diag >= pdMS_TO_TICKS(DIAG_PERIOD_MS))) {
            diag_print();
            last_diag = now;
        }
        bridge_usbc_log_drain(terminal);
        had_terminal = terminal;
        had_radio = radio;
        vTaskDelay(pdMS_TO_TICKS(LOG_POLL_MS));
    }
}

#define USB_CORE 1
#define LOG_TASK_PRIORITY 2
#define LOG_TASK_STACK 4096

void host_usbc_start(bool computer)
{
    s_computer = computer;
    const bridge_usbc_log_config_t log_config = {
        .seq = s_log_seq,
        .slots = s_log_slots,
        .lines = LOG_RING_SLOTS,
        .line_bytes = LOG_SLOT_BYTES,
        .computer = computer,
    };
    bridge_usbc_log_init(&log_config);
    if (xTaskCreatePinnedToCore(log_task, "usbc_log", LOG_TASK_STACK, NULL, LOG_TASK_PRIORITY, NULL, USB_CORE) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the log task");
    }

    // Before the install, whose own log lines would otherwise go to stdout: that takes stdout's lock, and any task that logged
    // while USB-Serial-JTAG has no PHY would contend for it.
    const vprintf_like_t previous_vprintf = esp_log_set_vprintf(bridge_usbc_log_vprintf);
    if (computer && bridge_usbc_start(&CONFIG) != 0) {
        // USB-A carries on and bridge_usbc_connected() stays false. With no CDC port this line has nowhere to be read: PHY 0 has
        // already left USB-Serial-JTAG. Still logged, for a build that has another console.
        esp_log_set_vprintf(previous_vprintf);
        ESP_LOGE(TAG, "USB-C did not start");
    }
}
