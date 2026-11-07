// MIDI in from PHOTON on USB-A, and out on USB-C and Bluetooth, for whichever app wants them. PHOTON Host uses this, and
// so can another app. What each does with the messages in between is its business: this component holds no note state of
// its own beyond what its outputs need to release what they started.
//
//   photon_usb.c        USB-A or USB-C: enumerates PHOTON, reads its MIDI, optionally talks to its console
//   photon_usb_parse.c  The pure parts of that: descriptors, packets, console lines
//   usbc_midi.c         USB-C: a composite CDC and MIDI device, and one writer for any number of senders
//   usbc_log.c          USB-C: the app's ESP log to the CDC port and the Bluetooth UART
//   ble_midi_out.c      Bluetooth LE MIDI, as a peripheral
//   ble_midi.c          The pure parts of that: framing and the queue
//   ble_uart.h          The pure part of the Bluetooth UART, whose service is in ble_midi_out.c
//
// Threads: every send here is safe from any task and never waits, so MIDI never waits on a redraw, a flash write or the radio.
// Nothing here takes the LVGL lock, and no header here needs ESP-IDF, so the Mac tests and simulators can include it.
#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// A USB-MIDI 1.0 event packet to its MIDI bytes. Returns how many (0 to 3); 0 for anything but channel messages and
// single-byte realtime, so system exclusive is ignored rather than half forwarded.
uint8_t bridge_midi_decode_packet(const uint8_t packet[4], uint8_t out[3]);

// ---- The link to PHOTON (photon_usb.c) --------------------------------------------------------------------------

// PHOTON's USB identity, from PHOTON's firmware, firmware/src.
#define BRIDGE_PHOTON_VID 0x1B4F
#define BRIDGE_PHOTON_PID 0x0039
#define BRIDGE_PHOTON_CDC_INTERFACE 0  // CDC is interfaces 0 and 1; MIDI's are 2 (control) and 3 (streaming).

typedef enum {
    BRIDGE_LINK_NOTHING,       // Nothing on the port.
    BRIDGE_LINK_STARTING,      // A device is attached and is being opened.
    BRIDGE_LINK_READY,         // PHOTON: MIDI is flowing and its console is open.
    BRIDGE_LINK_MIDI_ONLY,     // PHOTON's MIDI works and its console is not open: it failed, or the app did not ask for it.
    BRIDGE_LINK_OTHER_DEVICE,  // Something else is plugged in. It is left alone.
    BRIDGE_LINK_FAILED,        // The USB host stack did not start, or PHOTON's MIDI is not flowing. See the log.
} bridge_link_t;

// For an app that reads PHOTON's console. Holding DTR makes PHOTON log every note, and it can wait on that log before it sends
// the note's MIDI, so an app that only wants the MIDI should leave this out and keep the console closed.
typedef struct {
    bool (*allowed)(const char *line);     // Whether a line may be sent at all. Everything sent passes through this.
    void (*on_line)(const char *line);     // One complete line, without its ending. On the driver's USB task.
    void (*on_opening)(void);              // Before the console opens. What PHOTON said earlier is no longer known to be true.
    const char *const *connect_commands;   // Sent in order at each connect.
    size_t connect_command_count;
} bridge_console_t;

typedef enum {
    BRIDGE_PHOTON_PORT_USB_A,  // The high-speed controller. It also powers PHOTON, through USB5V_EN.
    // OTG1.1. main has handed USB-C over with board_usb_c_take(), and the app must not also start USB-C as a device. VBUS only comes in on this
    // port: its ideal diode and Schottky both point into the board, so PHOTON needs 5 V from somewhere else. That 5 V must not come from this
    // board's own USB-A: USB-C's VBUS would then cut the battery path that it is itself fed by.
    BRIDGE_PHOTON_PORT_USB_C,
} bridge_photon_port_t;

typedef struct {
    bridge_photon_port_t port;  // Set before bridge_photon_start().
    // One decoded message, `len` bytes (1 to 3). On the USB task, and must not wait.
    void (*on_midi)(const uint8_t *msg, uint8_t len);
    // PHOTON has gone, or the app is closing. On the USB task, after the last on_midi for this connection.
    void (*on_lost)(void);
    // PHOTON's MIDI has stopped while it stays attached. On the USB task. on_midi may resume later.
    void (*on_midi_stopped)(void);
    const bridge_console_t *console;  // NULL leaves PHOTON's console closed.
} bridge_photon_config_t;

// Starts the USB host stack on the chosen port and its tasks. Returns at once; the link follows by itself, including
// unplugging and replugging. A failure is reported through bridge_photon_link_state(), never by aborting. `config` must
// outlive the app.
void bridge_photon_start(const bridge_photon_config_t *config);
bridge_link_t bridge_photon_link_state(void);

// Sends one line to PHOTON's console, adding the line ending. Safe from any task; returns false if not sent.
bool bridge_photon_console_send(const char *line);

// For closing the app: after this no further message from PHOTON reaches on_midi. Asks the USB task to stop forwarding and to
// run on_lost itself, so no note-on can follow the release, then waits for it, for `timeout_ms` at most. If that runs out the
// caller should sweep anyway. Returns at once if the stack never started or no PHOTON is attached. One way: MIDI stays
// stopped until the next boot.
void bridge_photon_stop_midi(uint32_t timeout_ms);

// What the link has done since PHOTON was last plugged in, kept after it goes. Each field may be a moment old.
typedef struct {
    uint32_t connections;               // Since boot, not reset.
    uint32_t midi_transfers;            // IN transfers finished with data.
    uint32_t midi_packets;              // Whole 4-byte packets decoded.
    uint32_t midi_odd_bytes;            // Bytes past the last whole packet of a transfer, ignored. Expected 0.
    uint32_t midi_errors;               // IN transfers that ended in a USB error.
    uint32_t midi_longest_resubmit_us;  // Longest from a transfer's callback starting to its resubmit returning.
    uint32_t console_lines;             // Lines handed to on_line.
    uint32_t console_long_lines;        // Lines thrown away for being too long.
    uint32_t console_sent;              // Commands that went out.
    uint32_t console_dropped;           // Commands that did not: queue full, or the send failed.
} bridge_photon_stats_t;
void bridge_photon_stats(bridge_photon_stats_t *out);

// ---- USB-C (usbc_midi.c) -----------------------------------------------------------------------------------------

// Who the computer sees, and what must reach it. The layout behind it is fixed: CDC then MIDI, the same as PHOTON's own.
typedef struct {
    uint16_t vid;
    uint16_t pid;
    const char *manufacturer;
    const char *product;    // Also the port name a Mac shows.
    const char *cdc_name;
    const char *midi_name;
    // Wire channels, as a mask, whose notes set state on the receiver. See bridge_ble_config_t. Here a key-down on one is also not dropped
    // because the computer paused: it and everything behind it wait for a while, and are then delivered in order or, past that, counted in
    // bridge_usbc_state_lost(). A note still on is left on when the app closes.
    uint16_t state_channels;
} bridge_usbc_config_t;

// main has already handed USB-C over with board_usb_c_take(). Installs TinyUSB and the task that is the MIDI endpoint's only
// writer. CDC is left to the app, through tud_cdc_* and the log below. Returns 0, or the esp_err_t of what failed; then every send
// is ignored and the app carries on. `config` and its strings must outlive the app.
int bridge_usbc_start(const bridge_usbc_config_t *config);
bool bridge_usbc_up(void);         // TinyUSB is installed, so tud_* may be called.
bool bridge_usbc_connected(void);  // A computer has the port.
bool bridge_usbc_listening(void);  // And is reading it: it has not left a packet untaken for 100 ms. Only seen while sending.
uint32_t bridge_usbc_state_lost(void);  // Key-downs on state channels that never reached the computer.
// Never waits. Returns false if the message was not taken, whether it was counted as dropped or no computer has the port.
bool bridge_usbc_midi_send(const uint8_t *msg, uint8_t len);
uint32_t bridge_usbc_midi_dropped(void);

typedef struct {
    uint32_t sent;
    uint32_t owed_sent;
    uint32_t rejected;
    uint32_t fifo_full;
    uint32_t ring_depth;
    uint32_t ring_capacity;
    uint32_t ring_deepest;
    uint32_t task_stack_free;
} bridge_usbc_stats_t;
void bridge_usbc_stats(bridge_usbc_stats_t *out);

// ---- USB-C's log (usbc_log.c) -----------------------------------------------------------------------------------
//
// The app's ESP_LOG lines, to the Bluetooth UART and to a terminal on USB-C's CDC port: once USB-Serial-JTAG has lost its PHY, these
// are the only ways out. Every task that logs is a producer, the USB client task among them, so a line only goes into a ring, and one
// task of the app's choosing takes it out to CDC.

typedef struct {
    _Atomic uint32_t *seq;  // `lines` entries.
    uint8_t *slots;         // `lines` * `line_bytes`. Plain bytes, so PSRAM will do: `seq` orders them.
    uint32_t lines;         // A power of two.
    uint32_t line_bytes;    // At most 256, a length byte included. A longer line comes out cut, marked with ~.
    bool computer;          // USB-C is a device for a computer. If not, TinyUSB never starts and nothing here calls tud_*.
} bridge_usbc_log_config_t;

// Before esp_log_set_vprintf(bridge_usbc_log_vprintf) and before the draining task starts. The arrays must outlive the app.
void bridge_usbc_log_init(const bridge_usbc_log_config_t *config);
// For esp_log_set_vprintf(). Any task, and never waits. A line with no terminal to read it is dropped and counted.
int bridge_usbc_log_vprintf(const char *fmt, va_list ap);
// One line for the terminal alone, and only while one has the port. Any task, and never waits.
void bridge_usbc_log_cdc_vlog(const char *fmt, va_list ap);
// From the draining task only. `terminal` is whether that task last saw one on the port. Moves what fits to CDC and flushes, or with
// nobody reading drops what is queued and counts it.
void bridge_usbc_log_drain(bool terminal);

typedef struct {
    uint32_t ring_depth;
    uint32_t ring_capacity;
    uint32_t ring_deepest;
    uint32_t no_terminal;  // Lines dropped because no terminal had the port.
    uint32_t ring_full;    // Lines dropped because the ring was full.
} bridge_usbc_log_stats_t;
void bridge_usbc_log_stats(bridge_usbc_log_stats_t *out);

// ---- Bluetooth (ble_midi_out.c) ----------------------------------------------------------------------------------

typedef enum {
    BRIDGE_BLE_OFF,          // Not started, or the radio did not come up.
    BRIDGE_BLE_ADVERTISING,  // Ready for a computer or tablet to connect.
    BRIDGE_BLE_CONNECTED,
} bridge_ble_state_t;

typedef struct {
    const char *device_name;  // What a computer sees when scanning. Must outlive the app.
    // Wire channels, as a mask, whose notes set state on the receiver, such as a latched stop or a press that moves a console's bank.
    // While a link lasts, a key-down on one goes however late rather than be dropped for lateness or lack of room, and a note still down is not
    // released because the link dropped, or when the app closes: it stays down, and only a release the sender actually made goes out,
    // late if it has to.
    uint16_t state_channels;
    // A line written to the Bluetooth UART, without its ending. On NimBLE's task, and must not wait. NULL leaves the UART output only. There is
    // no pairing in front of this, so anyone in radio range can reach it: it must not be able to change anything.
    void (*on_uart_line)(const char *line);
} bridge_ble_config_t;

// Returns at once and raises the radio rail itself. A radio failure leaves the rest of the app working. A second call does
// nothing. Nothing brings the radio down again short of closing the app, which reboots.
void bridge_ble_start(const bridge_ble_config_t *config);
bridge_ble_state_t bridge_ble_state(void);
bool bridge_ble_listening(void);       // A central has turned notifications on, so what is sent now has somewhere to go.
uint16_t bridge_ble_interval_us(void);  // Connection interval now in force, 0 when not connected. Stops at 65535.
// Never waits. Returns false if the message was not taken, whether it was counted as dropped or no central is listening.
bool bridge_ble_midi_send(const uint8_t *msg, uint8_t len);
uint32_t bridge_ble_midi_dropped(void);
// As the app closes, after the last release-all and before the rails are cut. New MIDI is dropped from here on, so no note-on can
// follow the release. Waits until everything queued, and a note-off for anything still sounding on the central, has been
// acknowledged over the air, or until `timeout_ms`. Returns at once if no central is listening or nothing is outstanding. Safe
// from any task while another is still sending.
void bridge_ble_flush(uint32_t timeout_ms);

// The Bluetooth UART: Nordic's UART service beside MIDI on the same link, for debugging without a cable. It exists wherever the app has
// started Bluetooth, and costs the radio nothing until a central turns its notifications on. MIDI goes first: UART text only goes out while
// MIDI has nothing to send and the controller holds nothing, so a note arriving just then finds one packet ahead of it at most.
//
// Text from any task, one whole line with its ending at a time. Never waits and does nothing before bridge_ble_start(). With nobody listening
// the newest lines are kept, so a central that connects later can still read what led up to it.
void bridge_ble_uart_vlog(const char *fmt, va_list ap);
void bridge_ble_uart_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
bool bridge_ble_uart_open(void);    // A central has turned the UART's notifications on.
uint32_t bridge_ble_uart_lost(void);  // Lines refused because the queue was full.
// One "# POWER" line for the UART, with a central listening. Otherwise nothing: each second's line would soon push out the ones worth keeping.
void bridge_ble_uart_power(float volts, float amps, float watts);

// ---- Both outputs ------------------------------------------------------------------------------------------------

// What an output sends when it has to release a note by itself: 8n kk 00, or 9n kk 00 for a receiver set up to want that.
void bridge_note_off_as_vel0(bool as_vel0);
