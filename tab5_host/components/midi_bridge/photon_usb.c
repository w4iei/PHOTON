// The link to PHOTON, on USB-A or USB-C: enumerates it, reads its MIDI and, if the app wants, talks to its console. See midi_bridge.h.
//
// Everything here runs on core 1. The controller's interrupt goes to whichever core calls
// usb_host_install(), so the daemon task installs from core 1 and a MIDI completion wakes its task without crossing
// to the core LVGL is drawing on. TinyUSB's interrupt is on this core too, and it can make this one wait, but neither way
// out helps. From core 0 the wake-up would reach this core as a cross-core interrupt at the same level 1, still behind
// TinyUSB's and one interrupt later. A higher level would finish the interrupt sooner, but a nested interrupt's context
// switch still waits for the outer one to end (portasm.S, rtos_int_exit). The tasks, highest first:
//
//   MIDI_TASK     USB client. Transfer completion to the app's on_midi with no queue between. Owns the device handle,
//                 and its DEV_GONE is what ends a connection, whatever state anything else is in. Every release of held
//                 notes runs here too, so no note-on can overtake it.
//   USB-CDC       The CDC driver's own USB client, a second opener of the same device. Splits console lines.
//   DAEMON_TASK   usb_host_lib_handle_events(): port events, enumeration, flushing a device that has gone.
//   CONSOLE_TASK  Everything that blocks: opening and closing the console, DTR, sending. Also all logging, so that
//                 formatting a log line never holds up MIDI.
//
// That order is doing work. Same core and strict priorities make these true by construction:
//  - USB-CDC above CONSOLE_TASK: cdc_acm_host_close() aborts through ESP_ERROR_CHECK if its interface release finds a
//    URB not yet handed back. Flushing wakes USB-CDC, which then runs to completion before the close carries on.
//  - USB-CDC above CONSOLE_TASK again: the driver walks its device list on USB-CDC and frees entries on CONSOLE_TASK.
//    A close cannot pull an entry out from under that walk if it cannot run during it.
//  - DAEMON_TASK above CONSOLE_TASK: a control transfer's waiter is released before the daemon has lowered the in-flight
//    count (usbh.c, handle_ep0_dequeue), and the last device close asserts on that count. The waiter must not overtake.
//  - MIDI_TASK above DAEMON_TASK: its open and its record of having opened cannot be split by a device-gone broadcast,
//    so an open that succeeds is always followed by a DEV_GONE. The CDC driver's own open has no such guarantee, which
//    is one more reason only MIDI_TASK's DEV_GONE decides.
#include "midi_bridge.h"
#include "photon_usb_parse.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_bit_defs.h"
#include "esp_cpu.h"
#include "esp_err.h"
#include "esp_intr_alloc.h"
#include "esp_ipc.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "hal/usb_dwc_ll.h"
#include "sdkconfig.h"
#include "usb/cdc_acm_host.h"
#include "usb/usb_host.h"

static const char *TAG = "photon_usb";

#define USB_CORE 1
// Above USB-C's tasks, also on core 1 (usbc_midi 20, TinyUSB 19): a task of equal priority would not be preempted by
// the wake-up. Below esp_timer (22) and IPC (24). The order among the next three is the one explained above.
#define MIDI_TASK_PRIORITY 21
#define CDC_TASK_PRIORITY 19
#define DAEMON_TASK_PRIORITY 18
#define CONSOLE_TASK_PRIORITY 4
#define MIDI_STACK_BYTES 6144    // on_midi runs on it, and through it every output.
#define CDC_STACK_BYTES 6144     // on_line runs on it: the app's console parsers.
#define DAEMON_STACK_BYTES 4096
#define CONSOLE_STACK_BYTES 6144
#define CLIENT_EVENT_MESSAGES 5

// Bit 0 is the high-speed controller on this silicon: usb_dwc_periph.c index 0 is UTMI with ETS_USB_OTG_INTR_SOURCE,
// and usb_dwc_ll.h maps every index but 1 to USB_DWC_HS, with no difference between pre-v3 and v3. Written out because
// the header's "0 means default" reads as if it might depend on the target, and USB-C's controller is bit 1.
#define USB_A_PERIPHERAL_INDEX 0
#define USB_C_PERIPHERAL_INDEX 1

// Two, so the endpoint stays armed across a completion: the HCD starts the second one inside the interrupt, before the
// task has even woken. Two is also all the pipe's double buffer can hold ready (hcd_dwc.c NUM_BUFFERS).
#define MIDI_TRANSFERS 2
// A transfer error with the device still attached: usually the first sign of an unplug, whose DEV_GONE follows within
// milliseconds. Waiting a little avoids churning the pipe for nothing. After these tries, about 120 ms, MIDI counts as not
// flowing and held notes are released, since their note-offs may never come. It goes on retrying, slowly, because nothing
// else would bring it back short of a replug. Pending transfers with no error for a while count as flowing again: an idle
// keyboard only ever answers NAK, so waiting for data would leave the state wrong until the next key.
#define MIDI_RECOVER_WAIT_MS 20
#define MIDI_RECOVER_TRIES 5
#define MIDI_RETRY_SLOW_MS 1000
#define MIDI_HEALTHY_MS 500
// Tear-down normally finishes on the first pass. If it has not after a second, say so: the next plug waits on it.
#define MIDI_CLOSE_RETRY_MS 10
#define MIDI_CLOSE_WARN_TRIES 100

// So one command's answer is out before the next is typed.
#define CONSOLE_COMMAND_GAP_MS 100
// PHOTON's console state outlives the USB connection if the data lines drop with VBUS still on, or if it has power of its
// own, and a trace left running would stream into the next session. Prints nothing if none is running. Also sent before
// DTR falls after a console error, since a running trace keeps pulling from the bus whatever DTR says.
#define CONSOLE_STOP_TRACE "trace stop"

// Must stay a multiple of the 64-byte packet: IDF refuses any other IN size, and the driver's first submit is inside an
// ESP_ERROR_CHECK. A burst then takes one completion per 8 packets rather than one each, and PHOTON's flushes end each
// with a short packet or a zero-length one, so nothing waits in a half-full buffer. The driver keeps this one transfer
// posted and resubmits it as its callback returns; PHOTON drops a log line if its 2 KB FIFO stays full for 2 ms.
#define CONSOLE_IN_BUFFER 512
#define CONSOLE_OPEN_TIMEOUT_MS 200  // The device is already enumerated. 0 would mean forever.
#define CONSOLE_DTR_TRIES 3
#define CONSOLE_DTR_RETRY_MS 50
#define CONSOLE_TX_TIMEOUT_MS 500
#define CONSOLE_QUEUE_DEPTH 8

// What the USB tasks ask CONSOLE_TASK to do. An event group rather than task notifications: the HCD's blocking pipe
// commands wait on the calling task's notification and would swallow them (hcd_dwc.c, _internal_pipe_event_wait), and
// this build has one notification slot per task.
#define LINK_BIT_ATTACHED BIT0        // MIDI_TASK opened a PHOTON. Open its console.
#define LINK_BIT_GONE BIT1            // MIDI_TASK has finished with that PHOTON. Close its console.
#define LINK_BIT_LINE BIT2            // A line waits in s_tx_queue.
#define LINK_BIT_CDC_ERROR BIT3       // The console's IN polling has stopped.
#define LINK_BIT_MIDI_FAILED BIT4     // MIDI gave up on a device still attached.
#define LINK_BIT_OTHER_ATTACHED BIT5  // Logging only.
#define LINK_BIT_OTHER_GONE BIT6      // Logging only.
#define LINK_BIT_CLOSE_STUCK BIT7     // Logging only.
#define LINK_BIT_MIDI_BACK BIT8       // Logging only.
#define LINK_BITS_ALL (BIT9 - 1)
// Not for CONSOLE_TASK, so outside its mask: it stays set once MIDI_TASK has answered bridge_photon_stop_midi().
#define LINK_BIT_MIDI_STOPPED BIT9

typedef struct {
    uint8_t len;
    char bytes[PHOTON_USB_FRAME_MAX];
} console_frame_t;

// Owned by MIDI_TASK. The client's callbacks run inside usb_host_client_handle_events() on that same task, so nothing
// here needs a lock.
static struct {
    usb_host_client_handle_t client;
    uint8_t new_address;  // A device appeared here. 0 is never a device address.
    usb_device_handle_t dev;
    bool photon;
    bool gone;            // DEV_GONE arrived for dev.
    bool lost_reported;   // on_lost has run for this connection.
    bool claimed;
    bool needs_recovery;
    bool degraded;         // Gave up the fast tries: s_midi_ok is false, notes are released, retrying slowly.
    bool stalled;          // The endpoint answered STALL, so the device needs a clear-halt request.
    bool reclaim;          // The halt is cleared: take fresh pipes, whose data toggle matches the device's.
    bool ctrl_in_flight;
    bool stop_answered;
    int recover_tries;
    TickType_t recover_at;
    TickType_t healthy_at;
    int close_tries;
    photon_usb_midi_if_t midi;
    usb_transfer_t *transfers[MIDI_TRANSFERS];
    usb_transfer_t *ctrl;  // For the clear-halt request. Allocated only if one is ever needed.
    int in_flight;
} s_midi;

// Written by MIDI_TASK before it sets the matching bit, read by CONSOLE_TASK after. The bit is the hand-over.
static struct {
    uint8_t address;
    uint16_t vid;
    uint16_t pid;
    usb_speed_t speed;
    esp_err_t midi_err;
    int midi_pending;
} s_attach;

static const bridge_photon_config_t *s_config;

static int peripheral_index(void)
{
    return s_config->port == BRIDGE_PHOTON_PORT_USB_C ? USB_C_PERIPHERAL_INDEX : USB_A_PERIPHERAL_INDEX;
}

static atomic_bool s_stack_failed;
static atomic_bool s_host_installed;   // The controller is clocked and may have URBs armed.
static atomic_bool s_midi_task_running;
static atomic_bool s_midi_stop;        // Set for good when the app closes. See bridge_photon_stop_midi().
static atomic_int s_device;   // photon_usb_device_t. Written by MIDI_TASK.
static atomic_bool s_midi_ok;  // Written by MIDI_TASK.
static atomic_int s_console;  // photon_usb_console_t. MIDI_TASK sets OPENING at attach, when nothing else is using it.

static EventGroupHandle_t s_events;
static QueueHandle_t s_tx_queue;

// Owned by CONSOLE_TASK. No other task ever sees the handle, so it cannot be used stale or while being closed.
static cdc_acm_dev_hdl_t s_cdc;
static bool s_cdc_installed;
static size_t s_connect_next;  // At connect_count() when nothing is due.
static TickType_t s_connect_due;
static bool s_input_erased;   // PHOTON's input buffer is known empty, so a command cannot complete an old line.
static bool s_logging_stopped;  // console_stop_photon_logging() has run for this connection.

static photon_usb_lines_t s_lines;  // USB-CDC only while a console is open; reset by CONSOLE_TASK before each open.

// Each field has one writer. A reader may see one a moment old, which is all a counter needs.
static volatile bridge_photon_stats_t s_stats;
static volatile uint32_t s_longest_resubmit_cycles;
static atomic_uint s_console_dropped;  // bridge_photon_console_send() can run on any task.

static size_t connect_count(void)
{
    return s_config->console != NULL ? s_config->console->connect_command_count : 0;
}

static bool tick_reached(TickType_t when)
{
    return (TickType_t)(xTaskGetTickCount() - when) < portMAX_DELAY / 2;
}

// ---- MIDI: USB client ------------------------------------------------------------------------------------------

static void midi_retry_later(void)
{
    s_midi.needs_recovery = true;
    s_midi.recover_at = xTaskGetTickCount() + pdMS_TO_TICKS(s_midi.degraded ? MIDI_RETRY_SLOW_MS : MIDI_RECOVER_WAIT_MS);
}

static void midi_mark_flowing(void)
{
    s_midi.recover_tries = 0;
    if (s_midi.degraded) {
        s_midi.degraded = false;
        atomic_store(&s_midi_ok, true);
        xEventGroupSetBits(s_events, LINK_BIT_MIDI_BACK);
    }
}

static void midi_transfer_done(usb_transfer_t *transfer)
{
    const esp_cpu_cycle_count_t start = esp_cpu_get_cycle_count();
    s_midi.in_flight--;
    if (atomic_load(&s_midi_stop)) {
        return;  // The app is closing: nothing more reaches the outputs, and the buffer need not go back.
    }

    if (transfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        const size_t len = (size_t)transfer->actual_num_bytes;
        // MIDI first and the URB after: this buffer is still needed, and the other URB already has the endpoint armed.
        const size_t packets = photon_usb_midi_transfer(transfer->data_buffer, len, bridge_midi_decode_packet, s_config->on_midi);
        s_stats.midi_transfers++;
        s_stats.midi_packets += packets;
        s_stats.midi_odd_bytes += len % 4;
        midi_mark_flowing();

        if (!s_midi.gone) {
            if (usb_host_transfer_submit(transfer) == ESP_OK) {
                s_midi.in_flight++;
            } else {
                midi_retry_later();  // The pipe has halted or the port has gone. Either way the other URB comes back too.
            }
        }
        const uint32_t cycles = esp_cpu_get_cycle_count() - start;
        if (cycles > s_longest_resubmit_cycles) {
            s_longest_resubmit_cycles = cycles;
        }
    } else if (transfer->status != USB_TRANSFER_STATUS_NO_DEVICE && transfer->status != USB_TRANSFER_STATUS_CANCELED) {
        // usb_host.c has already flushed the pipe by the time this runs, so the other URB follows with CANCELED.
        s_stats.midi_errors++;
        s_midi.stalled = s_midi.stalled || transfer->status == USB_TRANSFER_STATUS_STALL;
        midi_retry_later();
    }
}

// Only flags here, and the work in midi_task(): usb_host_interface_release() refuses while the client still counts a URB
// in flight, and _handle_pending_ep() lowers that count only after every callback has returned.
static void midi_client_event(const usb_host_client_event_msg_t *msg, void *arg)
{
    (void)arg;
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        s_midi.new_address = msg->new_dev.address;
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE && msg->dev_gone.dev_hdl == s_midi.dev) {
        s_midi.gone = true;
    }
}

static void midi_start(void)
{
    s_attach.midi_err = ESP_OK;
    s_attach.midi_pending = 0;

    const usb_config_desc_t *config = NULL;
    esp_err_t err = usb_host_get_active_config_descriptor(s_midi.dev, &config);
    if (err != ESP_OK || config == NULL) {
        s_attach.midi_err = err != ESP_OK ? err : ESP_ERR_NOT_FOUND;
        return;
    }
    if (!photon_usb_find_midi_in((const uint8_t *)config, config->wTotalLength, &s_midi.midi)) {
        s_attach.midi_err = ESP_ERR_NOT_FOUND;
        return;
    }
    err = usb_host_interface_claim(s_midi.client, s_midi.dev, s_midi.midi.interface_number, s_midi.midi.alternate_setting);
    if (err != ESP_OK) {
        s_attach.midi_err = err;
        return;
    }
    s_midi.claimed = true;

    for (int i = 0; i < MIDI_TRANSFERS; i++) {
        // Exactly one packet, which is what makes it fast: the host completes a transfer on a short packet or when it
        // is full. Any larger, and a full 64-byte packet of notes would sit in the buffer waiting for the next one.
        usb_transfer_t *transfer = NULL;
        err = usb_host_transfer_alloc(s_midi.midi.in_max_packet, 0, &transfer);
        if (err != ESP_OK) {
            break;
        }
        s_midi.transfers[i] = transfer;
        transfer->device_handle = s_midi.dev;
        transfer->bEndpointAddress = s_midi.midi.in_endpoint;
        transfer->num_bytes = s_midi.midi.in_max_packet;
        transfer->callback = midi_transfer_done;
        err = usb_host_transfer_submit(transfer);
        if (err != ESP_OK) {
            break;
        }
        s_midi.in_flight++;
    }
    s_attach.midi_pending = s_midi.in_flight;
    if (s_midi.in_flight == 0) {
        s_attach.midi_err = err;
        return;
    }
    atomic_store(&s_midi_ok, true);  // One pending transfer still reads MIDI, just with a wider gap between packets.
}

static void midi_attach(uint8_t address)
{
    usb_device_handle_t dev = NULL;
    if (usb_host_device_open(s_midi.client, address, &dev) != ESP_OK) {
        return;  // Gone already. It was never opened, so there is nothing to close and no DEV_GONE is owed.
    }
    const usb_device_desc_t *desc = NULL;
    usb_device_info_t info = {0};
    usb_host_get_device_descriptor(dev, &desc);
    usb_host_device_info(dev, &info);

    s_midi.dev = dev;
    s_midi.gone = false;
    s_midi.close_tries = 0;
    s_attach.address = address;
    s_attach.vid = desc != NULL ? desc->idVendor : 0;
    s_attach.pid = desc != NULL ? desc->idProduct : 0;
    s_attach.speed = info.speed;
    s_midi.photon = s_attach.vid == BRIDGE_PHOTON_VID && s_attach.pid == BRIDGE_PHOTON_PID;

    if (!s_midi.photon) {
        // Left alone, but kept open: IDF sends DEV_GONE only to a client that has the device open, and without it the
        // link would read OTHER_DEVICE for ever. No interface is claimed and nothing is sent.
        atomic_store(&s_device, PHOTON_USB_DEVICE_OTHER);
        xEventGroupSetBits(s_events, LINK_BIT_OTHER_ATTACHED);
        return;
    }

    s_midi.lost_reported = false;
    s_midi.needs_recovery = false;
    s_midi.degraded = false;
    s_midi.stalled = false;
    s_midi.reclaim = false;
    s_midi.recover_tries = 0;
    s_longest_resubmit_cycles = 0;
    s_stats.connections++;
    s_stats.midi_transfers = 0;
    s_stats.midi_packets = 0;
    s_stats.midi_odd_bytes = 0;
    s_stats.midi_errors = 0;
    s_stats.console_lines = 0;
    s_stats.console_long_lines = 0;
    s_stats.console_sent = 0;
    atomic_store(&s_console_dropped, 0);
    s_lines.too_long = 0;

    atomic_store(&s_console, PHOTON_USB_CONSOLE_OPENING);
    atomic_store(&s_device, PHOTON_USB_DEVICE_PHOTON);
    midi_start();  // A MIDI failure still goes on to the console.
    xEventGroupSetBits(s_events, LINK_BIT_ATTACHED);
}

// Called with nothing in flight, from the task loop. On a gone device IDF needs no halt or flush from here: it did both
// before sending DEV_GONE (usbh.c, usbh_process order), and the URBs came back NO_DEVICE. Returns false to be retried.
static bool midi_close(void)
{
    if (s_midi.photon && !s_midi.lost_reported) {
        // Here rather than at DEV_GONE: with no URB left there can be no MIDI after this, on this same task, so nothing
        // can be left sounding by a note-on that arrives behind the releases.
        s_midi.lost_reported = true;
        s_config->on_lost();
    }
    if (s_midi.claimed) {
        if (usb_host_interface_release(s_midi.client, s_midi.dev, s_midi.midi.interface_number) != ESP_OK) {
            return false;  // Its endpoint was still queued for the client; the next pass of the loop drains it.
        }
        s_midi.claimed = false;
    }
    for (int i = 0; i < MIDI_TRANSFERS; i++) {
        usb_host_transfer_free(s_midi.transfers[i]);  // Frees NULL as nothing.
        s_midi.transfers[i] = NULL;
    }
    usb_host_transfer_free(s_midi.ctrl);
    s_midi.ctrl = NULL;
    if (usb_host_device_close(s_midi.client, s_midi.dev) != ESP_OK) {
        return false;
    }
    s_midi.dev = NULL;  // The device object is freed once the console has closed too, so this handle ends here.
    atomic_store(&s_midi_ok, false);
    xEventGroupSetBits(s_events, s_midi.photon ? LINK_BIT_GONE : LINK_BIT_OTHER_GONE);
    return true;
}

static void midi_clear_halt_done(usb_transfer_t *transfer)
{
    s_midi.ctrl_in_flight = false;
    if (transfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        s_midi.stalled = false;
        s_midi.reclaim = true;
        s_midi.needs_recovery = true;
        s_midi.recover_at = xTaskGetTickCount();
    } else if (transfer->status != USB_TRANSFER_STATUS_NO_DEVICE) {
        midi_retry_later();
    }
}

// A STALL stays until the host asks the device to lift it: CLEAR_FEATURE(ENDPOINT_HALT) on the endpoint. Asynchronous,
// since this task is the one that runs the client's completions, so waiting here would wait for itself.
static bool midi_clear_halt_start(void)
{
    if (s_midi.ctrl == NULL && usb_host_transfer_alloc(sizeof(usb_setup_packet_t), 0, &s_midi.ctrl) != ESP_OK) {
        s_midi.ctrl = NULL;
        return false;
    }
    usb_setup_packet_t *setup = (usb_setup_packet_t *)s_midi.ctrl->data_buffer;
    setup->bmRequestType = USB_BM_REQUEST_TYPE_DIR_OUT | USB_BM_REQUEST_TYPE_TYPE_STANDARD | USB_BM_REQUEST_TYPE_RECIP_ENDPOINT;
    setup->bRequest = USB_B_REQUEST_CLEAR_FEATURE;
    setup->wValue = 0;  // ENDPOINT_HALT
    setup->wIndex = s_midi.midi.in_endpoint;
    setup->wLength = 0;
    s_midi.ctrl->device_handle = s_midi.dev;
    s_midi.ctrl->bEndpointAddress = 0;
    s_midi.ctrl->num_bytes = sizeof(usb_setup_packet_t);
    s_midi.ctrl->callback = midi_clear_halt_done;
    if (usb_host_transfer_submit_control(s_midi.client, s_midi.ctrl) != ESP_OK) {
        return false;
    }
    s_midi.ctrl_in_flight = true;
    return true;
}

// The pipe halted with the device still there, and every URB has come back. Only then is a clear safe: a pending error
// event on a pipe that is active again would fail the flush in _handle_pending_ep(), and that one aborts.
static void midi_recover(void)
{
    s_midi.needs_recovery = false;
    if (s_midi.recover_tries >= MIDI_RECOVER_TRIES && !s_midi.degraded) {
        // On this task, so no note-on from a URB still being handled can follow the release. The console stays as it is:
        // PHOTON has not gone, so what it said about the key map still holds.
        s_midi.degraded = true;
        atomic_store(&s_midi_ok, false);
        s_config->on_midi_stopped();
        xEventGroupSetBits(s_events, LINK_BIT_MIDI_FAILED);
    }
    if (s_midi.recover_tries < MIDI_RECOVER_TRIES) {
        s_midi.recover_tries++;
    }

    if (s_midi.stalled) {
        if (!midi_clear_halt_start()) {
            midi_retry_later();
        }
        return;  // midi_clear_halt_done() brings it back here.
    }
    if (s_midi.reclaim) {
        // The device restarted its data toggle at DATA0, and IDF has no call to do that to a pipe. A new pipe starts there.
        if (s_midi.claimed && usb_host_interface_release(s_midi.client, s_midi.dev, s_midi.midi.interface_number) != ESP_OK) {
            midi_retry_later();
            return;
        }
        s_midi.claimed = false;
        if (usb_host_interface_claim(s_midi.client, s_midi.dev, s_midi.midi.interface_number,
                                     s_midi.midi.alternate_setting) != ESP_OK) {
            midi_retry_later();
            return;
        }
        s_midi.claimed = true;
        s_midi.reclaim = false;
    } else {
        // Not checked: it refuses a pipe that was not halted, which is fine, and a port that has gone, and DEV_GONE follows.
        usb_host_endpoint_clear(s_midi.dev, s_midi.midi.in_endpoint);
    }
    for (int i = 0; i < MIDI_TRANSFERS; i++) {
        if (s_midi.transfers[i] != NULL && usb_host_transfer_submit(s_midi.transfers[i]) == ESP_OK) {
            s_midi.in_flight++;
        }
    }
    if (s_midi.in_flight == 0) {
        midi_retry_later();
    } else {
        s_midi.healthy_at = xTaskGetTickCount() + pdMS_TO_TICKS(MIDI_HEALTHY_MS);
    }
}

static TickType_t midi_wait_ticks(void)
{
    if (s_midi.dev != NULL && s_midi.gone) {
        return pdMS_TO_TICKS(MIDI_CLOSE_RETRY_MS);
    }
    if (s_midi.dev != NULL && (s_midi.needs_recovery || s_midi.degraded)) {
        return pdMS_TO_TICKS(MIDI_RECOVER_WAIT_MS);
    }
    return portMAX_DELAY;  // Nothing polls: only a completion or a client event wakes this task.
}

static void midi_task(void *arg)
{
    (void)arg;
    for (;;) {
        const esp_err_t err = usb_host_client_handle_events(s_midi.client, midi_wait_ticks());
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            vTaskDelay(1);  // Cannot happen with the library installed, but must not spin at this priority if it does.
        }

        const bool stopping = atomic_load(&s_midi_stop);
        if (stopping && !s_midi.stop_answered) {
            // Between callbacks, so nothing is mid-forward. No message can follow this release.
            s_midi.stop_answered = true;
            if (s_midi.dev != NULL && s_midi.photon && !s_midi.lost_reported) {
                s_midi.lost_reported = true;
                s_config->on_lost();
            }
            xEventGroupSetBits(s_events, LINK_BIT_MIDI_STOPPED);
        }

        if (s_midi.dev != NULL && s_midi.gone) {
            atomic_store(&s_device, PHOTON_USB_DEVICE_NONE);  // Nothing is on the port from this moment.
            if (s_midi.in_flight > 0 || s_midi.ctrl_in_flight || !midi_close()) {
                if (++s_midi.close_tries == MIDI_CLOSE_WARN_TRIES) {
                    xEventGroupSetBits(s_events, LINK_BIT_CLOSE_STUCK);
                }
            }
        } else if (s_midi.dev != NULL && !stopping && s_midi.needs_recovery && s_midi.in_flight == 0 &&
                   !s_midi.ctrl_in_flight && tick_reached(s_midi.recover_at)) {
            midi_recover();
        } else if (s_midi.dev != NULL && s_midi.degraded && !s_midi.needs_recovery && s_midi.in_flight > 0 &&
                   tick_reached(s_midi.healthy_at)) {
            midi_mark_flowing();
        }

        // After the close above: the next device cannot enumerate until this one is freed, so it never finds the
        // previous one's state, even if its NEW_DEV is already waiting.
        if (s_midi.new_address != 0 && s_midi.dev == NULL && !stopping) {
            const uint8_t address = s_midi.new_address;
            s_midi.new_address = 0;
            midi_attach(address);
        }
    }
}

// ---- Console: the CDC driver's callbacks, on USB-CDC ------------------------------------------------------------

static void console_line(const char *line, void *arg)
{
    (void)arg;
    s_stats.console_lines++;
    s_config->console->on_line(line);
}

static bool console_rx(const uint8_t *data, size_t len, void *arg)
{
    (void)arg;
    photon_usb_lines_feed(&s_lines, data, len, console_line, NULL);
    s_stats.console_long_lines = s_lines.too_long;
    return true;  // Consumed. Appending to the buffer is not available on the P4 anyway (cdc_acm_host.c, in_xfer_cb).
}

// CDC_ACM_HOST_DEVICE_DISCONNECTED is deliberately not acted on. Closing from here would run on the driver's own client
// task, which is the one that must hand back the URBs the close then waits for; if the event overtakes them the release
// fails, and the driver aborts on that. MIDI_TASK's DEV_GONE leads to a close from CONSOLE_TASK instead.
static void console_event(const cdc_acm_host_dev_event_data_t *event, void *arg)
{
    (void)arg;
    if (event->type == CDC_ACM_HOST_ERROR) {
        xEventGroupSetBits(s_events, LINK_BIT_CDC_ERROR);  // The driver stops polling after any transfer error.
    }
}

// ---- Console: CONSOLE_TASK ---------------------------------------------------------------------------------------

static bool console_frame(const char *line, console_frame_t *frame)
{
    if (s_config->console == NULL || !s_config->console->allowed(line)) {
        return false;
    }
    const size_t len = photon_usb_frame_command(line, frame->bytes, sizeof frame->bytes);
    frame->len = (uint8_t)len;
    return len > 0;
}

static void console_transmit(const console_frame_t *frame)
{
    const esp_err_t err = cdc_acm_host_data_tx_blocking(s_cdc, (const uint8_t *)frame->bytes, frame->len, CONSOLE_TX_TIMEOUT_MS);
    if (err == ESP_OK) {
        s_stats.console_sent++;
    } else {
        atomic_fetch_add(&s_console_dropped, 1);  // On an unplug this returns as soon as the flush reaches the URB.
    }
}

static void console_open(uint8_t address)
{
    if (s_config->console == NULL) {
        // Nothing to open, which reads the same as a console that failed: MIDI only. No DTR, so PHOTON's log returns at once.
        atomic_store(&s_console, PHOTON_USB_CONSOLE_FAILED);
        return;
    }
    s_config->console->on_opening();  // What PHOTON said last time is no longer known to be true. Lines start after this.
    photon_usb_lines_reset(&s_lines);
    xQueueReset(s_tx_queue);
    s_connect_next = connect_count();
    s_input_erased = false;
    s_logging_stopped = false;

    if (!s_cdc_installed) {
        atomic_store(&s_console, PHOTON_USB_CONSOLE_FAILED);
        return;
    }
    const cdc_acm_host_open_config_t config = {
        .vid = BRIDGE_PHOTON_VID,
        .pid = BRIDGE_PHOTON_PID,
        .interface_idx = BRIDGE_PHOTON_CDC_INTERFACE,
        .dev_addr = address,
        .connection_timeout_ms = CONSOLE_OPEN_TIMEOUT_MS,
        .out_buffer_size = PHOTON_USB_FRAME_MAX,
        .in_buffer_size = CONSOLE_IN_BUFFER,
        .event_cb = console_event,
        .data_cb = console_rx,
        .user_arg = NULL,
    };
    esp_err_t err = cdc_acm_host_open(&config, &s_cdc);
    if (err != ESP_OK) {
        s_cdc = NULL;
        atomic_store(&s_console, PHOTON_USB_CONSOLE_FAILED);
        ESP_LOGW(TAG, "console: did not open: %s", esp_err_to_name(err));
        return;
    }

    // PHOTON's console stays silent until DTR, tud_cdc_connected(). RTS means nothing to it, and it ignores line coding.
    for (int i = 0; i < CONSOLE_DTR_TRIES; i++) {
        err = cdc_acm_host_set_control_line_state(s_cdc, true, false);
        if (err == ESP_OK || (xEventGroupGetBits(s_events) & LINK_BIT_GONE)) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(CONSOLE_DTR_RETRY_MS));
    }
    if (err != ESP_OK) {
        // Not closed here. The driver halts live pipes on close and can abort if the cable goes in the middle, and a
        // timed-out control request is still in flight. The handle waits for the device to go, which makes both safe.
        atomic_store(&s_console, PHOTON_USB_CONSOLE_FAILED);
        ESP_LOGW(TAG, "console: DTR not set: %s", esp_err_to_name(err));
        return;
    }

    // First, and before the console counts as open, so that nothing can be sent ahead of it. The one write that does not
    // pass the app's allowed(): it holds no command, and cannot run one, because it has no line ending.
    console_frame_t frame;
    frame.len = (uint8_t)photon_usb_frame_input_erase(frame.bytes, sizeof frame.bytes);
    err = cdc_acm_host_data_tx_blocking(s_cdc, (const uint8_t *)frame.bytes, frame.len, CONSOLE_TX_TIMEOUT_MS);
    if (err != ESP_OK) {
        // Then every command would risk completing a line left in PHOTON's buffer, so none is sent. Not worth a DTR drop:
        // IN polling is still running, so PHOTON's log still drains.
        atomic_store(&s_console, PHOTON_USB_CONSOLE_FAILED);
        ESP_LOGW(TAG, "console: input not cleared: %s", esp_err_to_name(err));
        return;
    }
    s_input_erased = true;
    atomic_store(&s_console, PHOTON_USB_CONSOLE_OPEN);
    ESP_LOGI(TAG, "console: open, DTR set");

    if (console_frame(CONSOLE_STOP_TRACE, &frame)) {
        console_transmit(&frame);
    }
    s_connect_next = 0;
    s_connect_due = xTaskGetTickCount();
}

// Only ever after MIDI_TASK has seen the device go. No send can be in flight, because this task is also the sender.
static void console_close(void)
{
    atomic_store(&s_console, PHOTON_USB_CONSOLE_CLOSED);
    s_connect_next = connect_count();
    if (s_cdc != NULL) {
        const esp_err_t err = cdc_acm_host_close(s_cdc);
        s_cdc = NULL;
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "console: close: %s", esp_err_to_name(err));
        }
    }
    xQueueReset(s_tx_queue);
}

// The driver has stopped reading PHOTON's console, and will not start again. With DTR still high PHOTON would go on
// logging into a FIFO nobody drains: once its 2 KB is full, each [EVT] line spins 2 ms inside midi_map_handle_event before
// its note goes out, and holds up the RS-485 poll (firmware/src/util/log.c, bridge/midi_map.c). So a console failure
// would add milliseconds to every note until a replug. With DTR low PHOTON's log returns at once.
static void console_stop_photon_logging(void)
{
    s_logging_stopped = true;
    console_frame_t frame;
    if (s_input_erased && console_frame(CONSOLE_STOP_TRACE, &frame)) {
        console_transmit(&frame);  // Best effort. The OUT pipe is separate from the IN pipe that failed.
    }
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < CONSOLE_DTR_TRIES; i++) {
        if (xEventGroupGetBits(s_events) & LINK_BIT_GONE) {
            return;  // It was an unplug. There is no PHOTON left to tell.
        }
        err = cdc_acm_host_set_control_line_state(s_cdc, false, false);
        if (err == ESP_OK) {
            ESP_LOGW(TAG, "console: transfer error, DTR dropped, off until the next plug");
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(CONSOLE_DTR_RETRY_MS));
    }
    ESP_LOGE(TAG, "console: transfer error and DTR not dropped: %s. PHOTON's notes may be late", esp_err_to_name(err));
}

static void console_send_due(void)
{
    if (s_connect_next < connect_count()) {
        if (atomic_load(&s_console) != PHOTON_USB_CONSOLE_OPEN || !tick_reached(s_connect_due)) {
            return;
        }
        const char *line = s_config->console->connect_commands[s_connect_next++];
        console_frame_t frame;
        if (console_frame(line, &frame)) {
            console_transmit(&frame);
        } else {
            ESP_LOGW(TAG, "console: connect command '%s' refused", line);
        }
        s_connect_due = xTaskGetTickCount() + pdMS_TO_TICKS(CONSOLE_COMMAND_GAP_MS);
        if (s_connect_next < connect_count()) {
            return;  // Lines from the UI wait until the table is done, so their answers do not land inside it.
        }
        ESP_LOGI(TAG, "console: connect commands done, %u sent", (unsigned)s_stats.console_sent);
    }

    console_frame_t frame;
    while (xQueueReceive(s_tx_queue, &frame, 0) == pdTRUE) {
        if (atomic_load(&s_console) == PHOTON_USB_CONSOLE_OPEN) {
            console_transmit(&frame);
        } else {
            atomic_fetch_add(&s_console_dropped, 1);
        }
    }
}

static TickType_t console_wait_ticks(void)
{
    // Not open means nothing is due, whatever the table says. Waiting 0 here would spin this task on core 1.
    if (s_connect_next >= connect_count() || atomic_load(&s_console) != PHOTON_USB_CONSOLE_OPEN) {
        return portMAX_DELAY;
    }
    return tick_reached(s_connect_due) ? 0 : (TickType_t)(s_connect_due - xTaskGetTickCount());
}

static const char *speed_name(usb_speed_t speed)
{
    return speed == USB_SPEED_HIGH ? "high" : speed == USB_SPEED_FULL ? "full" : "low";
}

static void log_link_lost(void)
{
    bridge_photon_stats_t stats;
    bridge_photon_stats(&stats);
    ESP_LOGI(TAG, "PHOTON gone: MIDI %u transfers, %u packets, %u odd bytes, %u errors, longest resubmit %u us; "
             "console %u lines, %u too long, %u sent, %u dropped",
             (unsigned)stats.midi_transfers, (unsigned)stats.midi_packets, (unsigned)stats.midi_odd_bytes,
             (unsigned)stats.midi_errors, (unsigned)stats.midi_longest_resubmit_us, (unsigned)stats.console_lines,
             (unsigned)stats.console_long_lines, (unsigned)stats.console_sent, (unsigned)stats.console_dropped);
}

static void console_task(void *arg)
{
    (void)arg;
    for (;;) {
        const EventBits_t bits = xEventGroupWaitBits(s_events, LINK_BITS_ALL, pdTRUE, pdFALSE, console_wait_ticks());

        if (bits & LINK_BIT_OTHER_ATTACHED) {
            ESP_LOGI(TAG, "other device %04x:%04x at address %u, %s speed: left alone", s_attach.vid, s_attach.pid,
                     s_attach.address, speed_name(s_attach.speed));
        }
        if (bits & LINK_BIT_OTHER_GONE) {
            ESP_LOGI(TAG, "other device gone");
        }
        if (bits & LINK_BIT_ATTACHED) {
            ESP_LOGI(TAG, "PHOTON %04x:%04x at address %u, %s speed", s_attach.vid, s_attach.pid, s_attach.address,
                     speed_name(s_attach.speed));
            if (s_attach.midi_err == ESP_OK) {
                ESP_LOGI(TAG, "MIDI: interface %u, IN 0x%02x, %u bytes, %d transfers pending",
                         s_midi.midi.interface_number, s_midi.midi.in_endpoint, s_midi.midi.in_max_packet,
                         s_attach.midi_pending);
            } else {
                ESP_LOGE(TAG, "MIDI: did not start: %s", esp_err_to_name(s_attach.midi_err));
            }
            // Attach and gone can arrive together: the first half of a very quick replug needs no console.
            if (!(bits & LINK_BIT_GONE)) {
                console_open(s_attach.address);
            }
        }
        if (bits & LINK_BIT_MIDI_FAILED) {
            ESP_LOGE(TAG, "MIDI: not flowing, %u transfer errors. Held notes released, retrying every %d ms",
                     (unsigned)s_stats.midi_errors, MIDI_RETRY_SLOW_MS);
        }
        if (bits & LINK_BIT_MIDI_BACK) {
            ESP_LOGI(TAG, "MIDI: flowing again");
        }
        // Not only from OPEN: a console that failed on the way up may still have DTR high, and be just as stuck.
        if ((bits & LINK_BIT_CDC_ERROR) && !(bits & LINK_BIT_GONE) && s_cdc != NULL && !s_logging_stopped) {
            // Often just the first sign of an unplug. Should the device stay, the console is off until the next plug:
            // reopening means closing live pipes, which the driver can turn into an abort if the cable goes meanwhile.
            // State first, so the screen and bridge_photon_console_send() know before the writes below, which can block.
            atomic_store(&s_console, PHOTON_USB_CONSOLE_FAILED);
            s_connect_next = connect_count();
            xQueueReset(s_tx_queue);
            console_stop_photon_logging();
        }
        if (bits & LINK_BIT_GONE) {
            console_close();
            log_link_lost();
        }
        if (bits & LINK_BIT_CLOSE_STUCK) {
            ESP_LOGE(TAG, "device gone but still not closed; the next plug will not be seen until it is");
        }
        console_send_due();
    }
}

// ---- Startup and the daemon ---------------------------------------------------------------------------------------

static void daemon_task(void *arg)
{
    (void)arg;
    const usb_host_config_t host_config = {
        // The host library sets up this controller's PHY. On USB-A that is UTMI, with TinyUSB holding the other PHY on the other controller. On
        // USB-C, board_usb_c_take() has already chosen PHY 0 for OTG1.1, and usb_new_phy() leaves that choice alone.
        .skip_phy_setup = false,
        .root_port_unpowered = false,
        .intr_flags = ESP_INTR_FLAG_LOWMED,
        .peripheral_map = BIT(peripheral_index()),
    };
    esp_err_t err = usb_host_install(&host_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "host stack did not install: %s", esp_err_to_name(err));
        atomic_store(&s_stack_failed, true);
        vTaskDelete(NULL);
        return;
    }
    atomic_store(&s_host_installed, true);

    // Before the first usb_host_lib_handle_events(): a PHOTON already plugged in at boot enumerates inside that call,
    // and NEW_DEV goes only to clients registered by then.
    const usb_host_client_config_t client_config = {
        .is_synchronous = false,
        .max_num_event_msg = CLIENT_EVENT_MESSAGES,
        .async = {.client_event_callback = midi_client_event, .callback_arg = NULL},
    };
    err = usb_host_client_register(&client_config, &s_midi.client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MIDI client did not register: %s", esp_err_to_name(err));
        atomic_store(&s_stack_failed, true);
        vTaskDelete(NULL);
        return;
    }

    if (s_config->console != NULL) {
        const cdc_acm_host_driver_config_t cdc_config = {
            .driver_task_stack_size = CDC_STACK_BYTES,
            .driver_task_priority = CDC_TASK_PRIORITY,
            .xCoreID = USB_CORE,
            .new_dev_cb = NULL,
        };
        err = cdc_acm_host_install(&cdc_config);
        s_cdc_installed = err == ESP_OK;
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "CDC driver did not install: %s. MIDI only.", esp_err_to_name(err));
        }
    }

    if (xTaskCreatePinnedToCore(console_task, "usb_console", CONSOLE_STACK_BYTES, NULL, CONSOLE_TASK_PRIORITY, NULL,
                                USB_CORE) != pdPASS ||
        xTaskCreatePinnedToCore(midi_task, "usb_midi", MIDI_STACK_BYTES, NULL, MIDI_TASK_PRIORITY, NULL,
                                USB_CORE) != pdPASS) {
        ESP_LOGE(TAG, "USB tasks did not start");
        atomic_store(&s_stack_failed, true);
        vTaskDelete(NULL);
        return;
    }
    atomic_store(&s_midi_task_running, true);
    ESP_LOGI(TAG, "host stack up on %s (peripheral_map 0x%x), interrupt on core %d",
             s_config->port == BRIDGE_PHOTON_PORT_USB_C ? "USB-C, full speed" : "USB-A, high speed", (unsigned)BIT(peripheral_index()),
             esp_cpu_get_core_id());

    for (;;) {
        // Neither event flag is acted on. ALL_FREE fires at every unplug (usbh.c, handle_free) and is not a cue to
        // uninstall. NO_CLIENTS needs a client to deregister, and neither client ever does: registering is per boot,
        // and a close is a reboot. Which also rules out the classic deregister-in-the-wrong-order faults.
        uint32_t flags = 0;
        err = usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            ESP_LOGE(TAG, "host library events: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
}

// On core 1 as an IPC call: this core runs the controller's interrupt, and that cannot be part-way through a channel while
// a task runs here. From core 0 it could read a channel's flags just after this reset cleared them, and that path aborts
// (usb_dwc_hal.c, usb_dwc_hal_chan_decode_intr). The reset ends what the AHB master is doing and clears DMA enable with the
// other core registers, so no armed URB can write memory afterwards. Tasks may still touch the registers until the restart,
// which does no harm: with no interrupt their transfers just never finish.
static void controller_stop(void *arg)
{
    (void)arg;
    usb_dwc_dev_t *const hw = USB_DWC_LL_GET_HW(peripheral_index());
    usb_dwc_ll_gahbcfg_dis_global_intr(hw);
    usb_dwc_ll_grstctl_core_soft_reset(hw);
    while (!usb_dwc_ll_grstctl_is_ahb_idle(hw)) {
    }
}

// Runs inside esp_restart(), because the restart does not reset this controller. Left running, an armed URB could write
// into RAM during the next boot, at addresses that by then belong to something else.
static void link_shutdown(void)
{
    atomic_store(&s_midi_stop, true);  // For a restart that did not come through bridge_photon_stop_midi().
    if (atomic_load(&s_host_installed)) {
        esp_ipc_call_blocking(USB_CORE, controller_stop, NULL);
    }
}

void bridge_photon_start(const bridge_photon_config_t *config)
{
    s_config = config;
    s_connect_next = connect_count();
    s_events = xEventGroupCreate();
    s_tx_queue = xQueueCreate(CONSOLE_QUEUE_DEPTH, sizeof(console_frame_t));
    if (s_events == NULL || s_tx_queue == NULL ||
        xTaskCreatePinnedToCore(daemon_task, "usb_daemon", DAEMON_STACK_BYTES, NULL, DAEMON_TASK_PRIORITY, NULL,
                                USB_CORE) != pdPASS) {
        ESP_LOGE(TAG, "host stack did not start: out of memory");
        atomic_store(&s_stack_failed, true);
        return;
    }
    // Here on the starting task rather than later on the daemon, since the handler table has no lock. Registered after
    // USB-C's handler, so it runs before it: USB-C's last flush then sees nothing new arrive from PHOTON.
    const esp_err_t err = esp_register_shutdown_handler(link_shutdown);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no shutdown handler: %s. board_init() still resets the controller at the next boot.", esp_err_to_name(err));
    }
}

bridge_link_t bridge_photon_link_state(void)
{
    return photon_usb_link_compute(atomic_load(&s_stack_failed), atomic_load(&s_device), atomic_load(&s_midi_ok),
                                 atomic_load(&s_console));
}

bool bridge_photon_console_send(const char *line)
{
    if (s_tx_queue == NULL || line == NULL || atomic_load(&s_console) != PHOTON_USB_CONSOLE_OPEN) {
        return false;
    }
    console_frame_t frame;
    if (!console_frame(line, &frame)) {
        return false;
    }
    if (xQueueSend(s_tx_queue, &frame, 0) != pdTRUE) {
        atomic_fetch_add(&s_console_dropped, 1);
        return false;
    }
    xEventGroupSetBits(s_events, LINK_BIT_LINE);
    return true;
}

void bridge_photon_stop_midi(uint32_t timeout_ms)
{
    // Before anything else: the callback checks this, so even a timed-out wait has stopped the forwarding by the time the
    // USB task next looks.
    atomic_store(&s_midi_stop, true);
    if (!atomic_load(&s_midi_task_running) || atomic_load(&s_device) != PHOTON_USB_DEVICE_PHOTON) {
        return;
    }
    usb_host_client_unblock(s_midi.client);
    xEventGroupWaitBits(s_events, LINK_BIT_MIDI_STOPPED, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
}

void bridge_photon_stats(bridge_photon_stats_t *out)
{
    *out = s_stats;
    out->console_dropped = atomic_load(&s_console_dropped);
    out->midi_longest_resubmit_us = s_longest_resubmit_cycles / CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
}
