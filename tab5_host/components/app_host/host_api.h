// The PHOTON Host app's modules and what they promise each other. PHOTON's main board plugs into USB-A or USB-C; its
// MIDI goes straight back out on whichever outputs are free and over Bluetooth, and this app shows what the keyboard is doing. The links
// themselves are midi_bridge's, which other apps can share.
//
//   host_route.c     Every MIDI message passes through here, on the USB task
//   host_model.c     Pure C with no ESP-IDF: held notes, console parsing, the trace store
//   host_poll.c      Asks PHOTON for a board's values, for a chord
//   host_usbc_log.c  Who this app is on USB-C, and its log there
//   host_ui.c        The screen. Reads through this API and never touches USB
//   host_settings.c  The Settings panel over it: PHOTON's port and Bluetooth
//   host_cal_page.c  The calibration page, opened from Settings: PHOTON's calibration view as keyboards
//
// Threads: MIDI runs on the USB client task and must never wait on the UI, a flash write or Bluetooth. The UI
// runs on the LVGL task and reads snapshots. Nothing here takes the LVGL lock.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lvgl.h"
#include "midi_bridge.h"

// ---- Routing (host_route.c) --------------------------------------------------------------------------------

// One decoded MIDI message from PHOTON, `len` bytes (1 to 3). Called on the USB task. Updates the model and
// sends to every output without waiting.
void host_route_midi(const uint8_t *msg, uint8_t len);
// Microseconds since boot, wrapping at 2^32: the clock key events are timed by, from any task.
uint32_t host_now_us(void);
// PHOTON has gone. Sends a release for every held note, so nothing is left sounding on a receiver.
void host_route_link_lost(void);
// PHOTON's MIDI has stopped while it stays attached. Releases held notes and keeps what the console has said.
void host_route_release_notes(void);
// One complete console line from PHOTON, without its line ending. Called on the USB task.
void host_route_console_line(const char *line);
// One line written to the Bluetooth UART. Called on NimBLE's task. Anything in radio range can send this, so it only reaches PHOTON through
// host_uart_allowed().
void host_route_uart_line(const char *line);

// ---- USB-C (host_usbc_log.c) ------------------------------------------------------------------------------------

// main has already handed USB-C over with board_usb_c_take(), so the USB-Serial-JTAG console has stopped either way. Routes this app's log to
// the Bluetooth UART and, with `computer` true, starts midi_bridge's USB-C as this app and sends the log to its CDC port too. With `computer`
// false PHOTON has USB-C, and TinyUSB never starts.
void host_usbc_start(bool computer);

// ---- Which port PHOTON is on (app_host.c) --------------------------------------------------------------------------

// Settled once per boot, because USB-C's role is.
bridge_photon_port_t host_photon_port(void);
// Saves the choice and reopens the app. Returns only if it could not be saved, with nothing changed.
void host_photon_port_switch(bridge_photon_port_t port);
// Restarts PHOTON by cutting its 5 V on USB-A for about a second, so its boards come back with their saved calibration.
// Returns at once: false with PHOTON on USB-C, which has no 5 V output to cut, or if it could not start. From the LVGL task.
bool host_photon_power_cycle(void);

// ---- Bluetooth (app_host.c) ---------------------------------------------------------------------------------------
// MIDI and the UART over Bluetooth: a saved setting, off until turned on. While it is off the radio is not powered.

bool host_ble_on(void);
// On starts the radio at once and returns true. Off saves and reopens the app, since nothing else brings the radio stack
// down, and returns false only if it could not be saved, with nothing changed.
bool host_ble_set(bool on);

// ---- Model (host_model.c): pure C, compiled and fuzzed on the Mac ------------------------------------------------

#define HOST_MANUALS 4  // Shown at most; PHOTON's channels start at wire channel 1 and rise per manual.
#define HOST_NOTES 128

typedef struct {
    uint8_t channel;              // Wire channel, 0-15.
    bool seen;                    // Any note has arrived on this channel.
    uint8_t velocity[HOST_NOTES];  // Velocity while held, 0 when up.
} host_manual_view_t;

typedef struct {
    host_manual_view_t manuals[HOST_MANUALS];
    uint32_t notes_on;
    uint32_t notes_off;
    int16_t last_channel;  // -1 until a note has arrived.
    int16_t last_note;
    uint8_t last_velocity;
    char photon_id[192];  // PHOTON's `id` line, empty until read. Real ones run to about 185 characters.
} host_snapshot_t;

// The held-note tracker. host_model_note() on the USB task; snapshot on any task, copied without blocking USB.
void host_model_note(const uint8_t *msg, uint8_t len);
void host_model_snapshot(host_snapshot_t *out);
// Calls `release` with a note-off for each held note, then clears them. From the USB task or a shutdown path only:
// host_model.c says what happens if it races.
void host_model_release_all(void (*release)(const uint8_t *msg, uint8_t len));

// Whether a line may go to PHOTON's console. Only `id`, `nodes`, `stats`, `disable` with no argument, `chmap` with
// no argument, `minmax <node>`, `cal compare <node>`, `data <node>`, `trace <sensor> <node>` and `trace stop`, which change
// nothing, and the calibration page's `cal view on`, `cal view off`, `cal reset` and `cal save`, with no ids. Anything else
// could change PHOTON's configuration.
bool host_console_allowed(const char *line);
// The same, less `trace`, `data` and the calibration page's four. Those belong to the pages, and what they answer does
// not come back this way.
bool host_uart_allowed(const char *line);
// What host_uart_allowed() lets through, as a list to read, defined beside the whitelist table.
extern const char HOST_UART_COMMANDS[];
// A line of a trace's samples, which is the one thing from PHOTON's console too fast to forward as text.
bool host_console_line_is_sample(const char *line);

// Feeds one console line to the parsers. Recognises [EVT] lines, the banner's note-on margin, the answers to `id`, `nodes` and `chmap`, a node's
// discovery, `cal compare <node>`'s table, `cal view`'s frames, BEGIN_TRACE,
// `s.uuuuuu,value` samples and END_TRACE. Ignores anything else without complaint.
void host_model_console_line(const char *line);

// Forgets all that PHOTON's console said: its id, its last key, its calibration and its view of it, and any trace. Held notes stay, since only
// host_model_release_all() may end those. Call when PHOTON goes and before connecting to it. Safe from any task.
void host_model_console_reset(void);

// PHOTON's shape, which its console does not report. Copied from PHOTON's firmware, firmware/src/board_config.h; a test holds them to it.
#define HOST_PHOTON_MIDI_LOW 29            // PHOTON_MIDI_LOW, F1. Lowest note of every manual.
#define HOST_PHOTON_MIDI_HIGH 89           // PHOTON_MIDI_HIGH, F6. Highest note of every manual.
#define HOST_PHOTON_MAX_NODE 6             // PHOTON_MAX_NODE_ID. Node ids start at 1.
#define HOST_PHOTON_SENSORS_PER_NODE 32    // PHOTON_MAX_SENSORS.
#define HOST_PHOTON_SENSORS_PER_MANUAL 64  // PHOTON_SENSORS_PER_MANUAL. Two boards.
#define HOST_PHOTON_MANUALS 3              // PHOTON_MAX_MANUALS.

// A key as PHOTON's [EVT] line names it.
typedef struct {
    uint8_t node;     // 1 to HOST_PHOTON_MAX_NODE.
    uint8_t sensor;   // Physical slot on that node, as `trace` takes it.
    uint8_t note;
    uint8_t channel;  // Wire channel, 0-15.
    uint8_t manual;   // PHOTON's own number, from 1. A manual is whole boards.
} host_key_t;

// PHOTON's number for the manual on a wire channel, from `chmap` or its [EVT] lines. 0 until one of those has said.
uint8_t host_model_manual_of_channel(uint8_t channel);
// The boards PHOTON has reported, bit n for node n: in `nodes`, as discovered, or by a key on them playing.
uint32_t host_model_nodes(void);
// PHOTON refused `chmap` as bridge-only since the last call: a sensor board with `master on` that is not the bus master yet.
// True once for each refusal.
bool host_model_bridge_refused(void);
// PHOTON has reported a board of this manual, numbered from 1: in `nodes`, as discovered, or by a key on it playing.
bool host_model_manual_present(uint8_t manual);
// The wire channel `chmap` gives this manual, which it lists whether or not the manual has boards. False until it has answered.
bool host_model_manual_channel(uint8_t manual, uint8_t *channel);

// What a board's `cal compare <node>` table says about a key.
typedef struct {
    uint16_t min, max;  // Its calibrated range. Raw counts, higher when pressed.
    uint16_t note_on;   // Where PHOTON fires note-on: the key's own percentage of that range, plus any margin the build has.
} host_cal_t;

// A board's table is in.
bool host_cal_known(uint8_t node);
// False until its board's table is in, or for a key with no usable calibration.
bool host_cal_key(uint8_t node, uint8_t sensor, host_cal_t *out);

// A key in PHOTON's calibration view, `cal view`, which shows a disabled key and one with no data alike, as a space.
typedef enum {
    HOST_CAL_NONE,      // Disabled, or its board is not calibrating.
    HOST_CAL_UNSEEN,    // No full press yet.
    HOST_CAL_OK,
    HOST_CAL_NO_KNEE,   // Pressed without a pluck PHOTON could find: press slower.
    HOST_CAL_ADJACENT,  // A neighbour went down with it: redo alone.
    HOST_CAL_COUPLED,   // The other manual moved with it: the coupler is engaged.
} host_cal_status_t;

// One manual of the view, as its heading and rows say.
typedef struct {
    bool present;          // In the frame. PHOTON leaves out a manual whose boards are both not calibrating.
    uint8_t manual;        // PHOTON's own number, from 1.
    uint8_t board_low, board_high;
    uint8_t channel;       // Wire channel, 0-15.
    uint16_t done, total;  // Keys done, of the keys with data.
    uint8_t low, high;     // Its notes. Keys outside them are not on this manual.
    bool board_idle[2];    // board_low, board_high: not calibrating.
    uint8_t status[HOST_NOTES];  // host_cal_status_t by note, HOST_CAL_NONE outside low..high.
} host_calview_manual_t;

typedef struct {
    uint32_t frames;  // Whole frames read since boot, 0 until one is or after host_model_console_reset().
    bool waiting;     // The last frame said no board is calibrating.
    host_calview_manual_t manuals[HOST_PHOTON_MANUALS];  // By PHOTON's number, from manuals[0].
} host_calview_t;

// The last whole frame of the view, on any task without blocking USB. A frame cut off or garbled on the way never shows.
void host_model_calview(host_calview_t *out);

// Which sensors of a board PHOTON last said were down, a bit each, from its [EVT] lines.
uint32_t host_model_held(uint8_t node);
// The key on a sensor. False until PHOTON has said what it plays: an [EVT] line for it, or its board's `cal compare` table and `chmap`.
bool host_model_key_of(uint8_t node, uint8_t sensor, host_key_t *out);

// One board's latest values, polled for a chord. Timed when it arrived, because PHOTON's answer does not say.
typedef struct {
    uint32_t t_us;  // From the caller's clock, in host_model_data_line().
    uint8_t node;
    uint16_t value[HOST_PHOTON_SENSORS_PER_NODE];
} host_row_t;

// Takes one console line if it is part of polling: an answer to `data <node>`, or PHOTON's echo of the question. True if it was, in which case it
// goes nowhere else: at this rate it would swamp the Bluetooth UART.
bool host_model_data_line(const char *line, uint32_t t_us);
// The oldest row not yet taken, false if none. Single consumer.
bool host_model_row_take(host_row_t *out);
uint32_t host_model_rows_taken(void);    // For # DIAG.
uint32_t host_model_rows_dropped(void);  // The UI stopped taking them.

// ---- Polling (host_poll.c) -------------------------------------------------------------------------------------

// Starts the task. Asks for nothing until told to.
void host_poll_start(void);
// The boards to poll, bit n for node n, 0 for none. From any task.
void host_poll_set(uint32_t nodes);

// The trace store: a key's position samples, single producer (USB task) and single consumer (LVGL task).
typedef struct {
    float t_s;       // Since the trace began, from PHOTON's clock.
    uint16_t value;  // Raw ADC counts.
} host_trace_sample_t;

#define HOST_TRACE_CAPACITY 8192  // Samples held: 4 s at 2 kHz, if the UI stops taking them.

// Call just before sending `trace <sensor> <node>`. PHOTON's BEGIN_TRACE names only the sensor, so this is how the
// model learns the node.
void host_trace_declare(uint8_t sensor, uint8_t node);
// Takes up to `max` of the samples that arrived since the last call. Returns how many.
size_t host_trace_take(host_trace_sample_t *out, size_t max);
// Sensor and node of the running trace, false if none. Node is 0 for a trace of a sensor nobody declared. PHOTON
// prints BEGIN_TRACE with its first sample, so this stays false until the board sends one. A new trace also resets
// the store.
bool host_trace_running(uint8_t *sensor, uint8_t *node);
// Samples lost since the last BEGIN_TRACE: the store was full, or PHOTON tore the line.
uint32_t host_trace_dropped(void);

// ---- Screen (host_ui.c) --------------------------------------------------------------------------------------

// Called once with the display locked. Builds the page and its refresh timer, then returns.
void host_ui_start(lv_obj_t *screen);
// Turns the Trace switch off, as a tap on it would, so the page stops its trace and polling. On the LVGL task.
void host_ui_trace_off(void);

// ---- Settings (host_settings.c) ------------------------------------------------------------------------------------

// Opens the Settings panel over the page: PHOTON's port and Bluetooth, and the way to the calibration page. On the LVGL task.
void host_settings_open(void);

// ---- Calibration (host_cal_page.c) -------------------------------------------------------------------------------------

// Opens the calibration page over everything and asks PHOTON for its view. On the LVGL task.
void host_cal_page_open(void);
