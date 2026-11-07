// USB-C: a composite CDC and MIDI device on the full-speed port, with one writer for any number of senders. The interface and endpoint
// layout is PHOTON's own. Who it says it is comes from the app. CDC belongs to the app too.
//
// Who runs what:
//   Any task             bridge_usbc_midi_send(): into the ring and a wake-up. Touches no lock of TinyUSB's.
//   usbc_midi, core 1    Ring to esp_tinyusb's MIDI FIFO, sleeping when the FIFO is full. Owns which notes are sounding and which
//                        note-offs are owed; usbc_ring.h says what happens when a computer is not reading.
//   TinyUSB, core 1      esp_tinyusb's own. Moves the FIFO to the endpoint as each packet leaves.
//
// Everything USB shares core 1 with the USB interrupt, which TinyUSB allocates on its own task's core. LVGL is on core 0.
#include <stdatomic.h>
#include <stdio.h>

#include "device/usbd_pvt.h"  // usbd_edpt_busy(): the only way to ask whether the last packet has left.
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "midi_bridge.h"
#include "midi_bridge_priv.h"
#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"
#include "tinyusb_default_config.h"
#include "tusb.h"
#include "usbc_ring.h"

static const char *TAG = "usbc_midi";

// ---- Descriptors ------------------------------------------------------------------------------------------------------

enum {
    ITF_NUM_CDC = 0,
    ITF_NUM_CDC_DATA,
    ITF_NUM_MIDI,
    ITF_NUM_MIDI_STREAMING,
    ITF_NUM_TOTAL
};

#define EPNUM_CDC_NOTIF 0x81
#define EPNUM_CDC_OUT 0x02
#define EPNUM_CDC_IN 0x82
#define EPNUM_MIDI_OUT 0x03
#define EPNUM_MIDI_IN 0x83

static tusb_desc_device_t s_desc_device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .bcdDevice = 0x0100,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

#define CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_MIDI_DESC_LEN)

static const uint8_t DESC_CONFIGURATION[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, CONFIG_TOTAL_LEN, 0, 250),
    TUD_CDC_DESCRIPTOR(ITF_NUM_CDC, 4, EPNUM_CDC_NOTIF, 8, EPNUM_CDC_OUT, EPNUM_CDC_IN, 64),
    TUD_MIDI_DESCRIPTOR(ITF_NUM_MIDI, 5, EPNUM_MIDI_OUT, EPNUM_MIDI_IN, 64),
};

// esp_tinyusb reads entry 0 as the raw two-byte language id.
static const char DESC_LANG[] = {0x09, 0x04};  // en-US
static char s_desc_serial[13];                 // Unique per chip, like the boards' flash ids.
static const char *s_string_desc[6];

// ---- Ring and state -------------------------------------------------------------------------------------------------------

// A few hundred messages, and which notes are sounding: about 4 KB. On the heap from bridge_usbc_start(), so the other apps do not
// pay for it. Internal RAM, so its atomics stay away from PSRAM and a cache miss on PSRAM cannot delay a note.
#define MIDI_RING_SLOTS 256
_Static_assert((MIDI_RING_SLOTS & (MIDI_RING_SLOTS - 1)) == 0, "the ring needs a power of two");
typedef struct {
    _Atomic uint32_t seq[MIDI_RING_SLOTS];
    uint8_t slots[MIDI_RING_SLOTS * USBC_MIDI_SLOT];
    usbc_midi_tx_t tx;
} midi_state_t;
static midi_state_t *s_midi_state;
static usbc_ring_t s_midi;

static atomic_bool s_up;  // TinyUSB is installed and the task is running.
static TaskHandle_t s_midi_task;

// ---- MIDI out ---------------------------------------------------------------------------------------------------------

bool bridge_usbc_up(void)
{
    return atomic_load_explicit(&s_up, memory_order_acquire);
}

// The Tab5 runs on from its battery when the cable goes, and with no VBUS sense TinyUSB stays mounted; the bus falling idle is
// what shows it.
bool bridge_usbc_connected(void)
{
    return bridge_usbc_up() && tud_midi_mounted() && !tud_suspended();
}

static uint32_t now_ms(void) { return xTaskGetTickCount() * portTICK_PERIOD_MS; }

// May be on the USB client task, and must never wait. So it never calls tud_midi_* to write: that takes FreeRTOS mutexes with no
// timeout, the FIFO's and the one every endpoint claim shares with TinyUSB's task and the CDC writer. Writing straight through
// when the ring is empty would put those waits on this task, to save the hand-off, which is tens of microseconds against a
// 1 ms USB frame. bridge_usbc_connected() only reads flags.
bool bridge_usbc_midi_send(const uint8_t *msg, uint8_t len)
{
    if (!bridge_usbc_up()) {
        return false;
    }
    if (!usbc_midi_accept(&s_midi, &s_midi_state->tx, msg, len, bridge_usbc_connected(), now_ms())) {
        return false;
    }
    xTaskNotifyGive(s_midi_task);
    return true;
}

bool bridge_usbc_listening(void)
{
    return bridge_usbc_connected() && !atomic_load_explicit(&s_midi_state->tx.deaf, memory_order_relaxed);
}

uint32_t bridge_usbc_state_lost(void)
{
    return s_midi_state != NULL ? atomic_load_explicit(&s_midi_state->tx.state_lost, memory_order_relaxed) : 0;
}

uint32_t bridge_usbc_midi_dropped(void)
{
    return s_midi_state != NULL ? atomic_load_explicit(&s_midi_state->tx.dropped, memory_order_relaxed) : 0;
}

void bridge_usbc_stats(bridge_usbc_stats_t *out)
{
    *out = (bridge_usbc_stats_t){0};
    if (s_midi_state == NULL) {
        return;
    }
    usbc_midi_tx_t *tx = &s_midi_state->tx;
    out->sent = atomic_load_explicit(&tx->sent, memory_order_relaxed);
    out->owed_sent = atomic_load_explicit(&tx->owed_sent, memory_order_relaxed);
    out->rejected = atomic_load_explicit(&tx->rejected, memory_order_relaxed);
    out->fifo_full = atomic_load_explicit(&tx->fifo_full, memory_order_relaxed);
    out->ring_depth = usbc_ring_depth(&s_midi);
    out->ring_capacity = usbc_ring_capacity(&s_midi);
    out->ring_deepest = usbc_ring_deepest(&s_midi);
    out->task_stack_free = s_midi_task != NULL ? uxTaskGetStackHighWaterMark(s_midi_task) : 0;
}

static bool midi_fifo_write(const uint8_t *packet) { return tud_midi_packet_write(packet); }
static bool midi_ep_busy(void) { return usbd_edpt_busy(0, EPNUM_MIDI_IN); }

static _Atomic uint32_t s_mounts;
static uint32_t midi_mounts(void) { return atomic_load_explicit(&s_mounts, memory_order_relaxed); }

// On TinyUSB's task, after each SET_CONFIGURATION. See usbc_midi_drain().
static void usb_event(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    if (event->id == TINYUSB_EVENT_ATTACHED) {
        atomic_fetch_add_explicit(&s_mounts, 1, memory_order_relaxed);
        xTaskNotifyGive(s_midi_task);
    }
}

// How soon owed note-offs follow a computer's return, and a stalled one is noticed starting again. Polled only while there is reason to.
#define LINK_POLL_MS 10

// esp_tinyusb fixes the MIDI TX FIFO at 64 bytes, 16 messages, and a two-hand chord can pass that within a frame. This task
// is what turns "FIFO full" into a short wait instead of a lost note. It must sleep while it waits, not spin: TinyUSB's task,
// on this core and below this priority, is what makes the room. There is no TX-done callback for MIDI, so the wait is one
// tick, 1 ms, about one bus frame. That still moves 16 messages a millisecond, far above anything PHOTON sends.
static void midi_task(void *arg)
{
    (void)arg;
    static const usbc_midi_port_t port = {
        .connected = bridge_usbc_connected,
        .busy = midi_ep_busy,
        .write = midi_fifo_write,
        .mounts = midi_mounts,
    };
    TickType_t wait = portMAX_DELAY;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, wait);
        s_midi_state->tx.off_as_vel0 = bridge_off_as_vel0();
        switch (usbc_midi_drain(&s_midi, &s_midi_state->tx, &port, now_ms())) {
            case USBC_DRAIN_FIFO_FULL: wait = 1; break;
            case USBC_DRAIN_OWING:
            case USBC_DRAIN_WATCHING: wait = pdMS_TO_TICKS(LINK_POLL_MS); break;
            default: wait = portMAX_DELAY; break;
        }
    }
}

// ---- Shutdown ---------------------------------------------------------------------------------------------------------

// Long enough for a host that is reading: 16 messages leave per packet, about one packet a frame. A host that has stopped
// reading costs this once, when closing.
#define FLUSH_WAIT_US (50 * 1000)
// Longer than TinyUSB's task takes between one packet finishing and starting the next, when the endpoint looks idle.
#define EP_GAP_US 200

// Runs inside esp_restart(), after the app's own close and USB-A's handler, so no more MIDI is coming. The scheduler is still running
// and so are usbc_midi and TinyUSB's task. Everything still sounding gets a note-off here, which also catches a note-on that overtook
// the app's release-all. This only has to wait while it leaves on the usual path. Sleeping matters for the same reason as in
// midi_task(): whichever task called esp_restart() must not hold up core 1.
static void usbc_close(void)
{
    usbc_midi_tx_t *tx = &s_midi_state->tx;
    atomic_store_explicit(&tx->closing, true, memory_order_release);
    xTaskNotifyGive(s_midi_task);
    const int64_t deadline = esp_timer_get_time() + FLUSH_WAIT_US;
    while (bridge_usbc_connected() && esp_timer_get_time() < deadline) {
        vTaskDelay(1);
        // Settled and an empty ring mean everything reached the FIFO. An idle endpoint then means the FIFO has left too: the writer
        // starts a packet if the endpoint is free, and TinyUSB's task starts the next when one finishes. Asked twice, because
        // between those two the endpoint is briefly idle with the FIFO still holding messages.
        if (atomic_load_explicit(&tx->settled, memory_order_acquire) && usbc_ring_depth(&s_midi) == 0 && !midi_ep_busy()) {
            esp_rom_delay_us(EP_GAP_US);
            if (!midi_ep_busy()) {
                return;
            }
        }
    }
}

// ---- Start ------------------------------------------------------------------------------------------------------------

// Above LVGL (4, core 0) and most things on core 1. TinyUSB's task has to run between every MIDI packet and the next, so its
// default priority of 5 would leave messages queueing behind anything busier on this core, the radio's tasks especially. The
// drain sits just above it, so the first note of a chord reaches the FIFO without waiting for the stack to finish something.
#define USB_CORE 1
#define TINYUSB_TASK_PRIORITY 19
#define MIDI_TASK_PRIORITY 20
#define MIDI_TASK_STACK 2560

int bridge_usbc_start(const bridge_usbc_config_t *config)
{
    // Before TinyUSB, so a lack of memory leaves nothing half started.
    s_midi_state = heap_caps_calloc(1, sizeof *s_midi_state, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (s_midi_state == NULL) {
        ESP_LOGE(TAG, "no memory for USB-C MIDI");
        return ESP_ERR_NO_MEM;
    }
    usbc_ring_init(&s_midi, s_midi_state->seq, s_midi_state->slots, MIDI_RING_SLOTS, USBC_MIDI_SLOT);
    s_midi_state->tx.state_channels = config->state_channels;
    if (xTaskCreatePinnedToCore(midi_task, "usbc_midi", MIDI_TASK_STACK, NULL, MIDI_TASK_PRIORITY, &s_midi_task, USB_CORE) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the USB-C task");
        return ESP_ERR_NO_MEM;
    }

    s_desc_device.idVendor = config->vid;
    s_desc_device.idProduct = config->pid;
    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);
    snprintf(s_desc_serial, sizeof s_desc_serial, "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    s_string_desc[0] = DESC_LANG;
    s_string_desc[1] = config->manufacturer;
    s_string_desc[2] = config->product;
    s_string_desc[3] = s_desc_serial;
    s_string_desc[4] = config->cdc_name;
    // TinyUSB's macro puts this on the Audio Control interface, and CoreMIDI does not use it: a Mac names the port from the product string.
    s_string_desc[5] = config->midi_name;

    // The P4's default is the high-speed port, which is USB-A here and the USB host stack's. USB-C is the full-speed port, on
    // the PHY that main handed over with board_usb_c_take().
    tinyusb_config_t tusb = TINYUSB_CONFIG_FULL_SPEED(usb_event, NULL);
    tusb.task = TINYUSB_TASK_CUSTOM(TINYUSB_DEFAULT_TASK_SIZE, TINYUSB_TASK_PRIORITY, USB_CORE);
    tusb.descriptor.device = &s_desc_device;
    tusb.descriptor.full_speed_config = DESC_CONFIGURATION;
    tusb.descriptor.string = s_string_desc;
    tusb.descriptor.string_count = sizeof s_string_desc / sizeof s_string_desc[0];
    // With no self-powered VBUS monitor, a removed cable is seen as a bus suspend; see bridge_usbc_connected().
    const esp_err_t err = tinyusb_driver_install(&tusb);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "install: %s", esp_err_to_name(err));
        return err;  // bridge_usbc_up() stays false, so every send is ignored and tud_* stays uncalled from here.
    }

    // The app uses tud_cdc_* directly. This registers the interface with esp_tinyusb, which otherwise logs a warning on every
    // terminal connect.
    const tinyusb_config_cdcacm_t cdc = {
        .cdc_port = TINYUSB_CDC_ACM_0,
    };
    ESP_ERROR_CHECK_WITHOUT_ABORT(tinyusb_cdcacm_init(&cdc));

    atomic_store_explicit(&s_up, true, memory_order_release);
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_register_shutdown_handler(usbc_close));
    return ESP_OK;
}
