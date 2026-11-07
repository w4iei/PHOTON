// The parts of the USB-A link that need no hardware: descriptor walking, MIDI packets, console lines, command
// framing and the link state. Pure C with no ESP-IDF, so tests run them under sanitizers on a Mac.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "midi_bridge.h"

// ---- Configuration descriptor -----------------------------------------------------------------------------

typedef struct {
    uint8_t interface_number;
    uint8_t alternate_setting;
    uint8_t in_endpoint;     // bEndpointAddress, direction bit set.
    uint16_t in_max_packet;  // Bytes per packet, without the high-bandwidth bits.
} photon_usb_midi_if_t;

// Finds the first MIDI streaming interface with a bulk IN endpoint in a whole configuration descriptor. The bytes
// come from the device, so a bad length ends the walk rather than running past `len`.
bool photon_usb_find_midi_in(const uint8_t *config, size_t len, photon_usb_midi_if_t *out);

// ---- MIDI packets -----------------------------------------------------------------------------------------

typedef uint8_t (*photon_usb_decode_fn_t)(const uint8_t packet[4], uint8_t out[3]);
typedef void (*photon_usb_emit_fn_t)(const uint8_t *msg, uint8_t len);

// Decodes each whole 4-byte packet of one finished transfer, in order, and emits what it decodes to. Returns how
// many whole packets there were; the caller can count `len % 4` as bytes that were ignored. USB-MIDI 1.0 packets
// never straddle two transfers, so a tail is not kept for the next one.
size_t photon_usb_midi_transfer(const uint8_t *data, size_t len, photon_usb_decode_fn_t decode, photon_usb_emit_fn_t emit);

// ---- Console lines ----------------------------------------------------------------------------------------

// PHOTON builds an ordinary line in a 256-byte buffer including CRLF (firmware/src/util/log.c), but its calibration view
// builds each line in 1024 bytes, colour codes and all (firmware/src/usb/cal_view.c, LINE_ROOM), and a colour-coded row of
// keys runs to about 410. So 1024 holds every line it can print and anything longer is not a line it meant.
#define PHOTON_USB_LINE_MAX 1024

typedef void (*photon_usb_line_fn_t)(const char *line, void *arg);

typedef struct {
    char buf[PHOTON_USB_LINE_MAX + 1];
    size_t len;
    bool discarding;     // In the rest of an over-long line.
    bool after_cr;       // The last byte was CR, so an LF next belongs to the same line ending.
    uint32_t too_long;   // Lines thrown away.
} photon_usb_lines_t;

// Forgets any partial line. A fragment left by an unplug must not join the next connection's first line.
void photon_usb_lines_reset(photon_usb_lines_t *lines);

// Splits a byte stream into lines. A line ends at CR, LF or CRLF, wherever the transfers happen to split it, and
// reaches `emit` without its ending. An over-long line is thrown away whole and counted: a truncated `disable` list
// would parse as a shorter list, which is worse than not having it. NUL bytes are dropped, since they would end the
// C string early. A backspace removes the last byte, as on a terminal: PHOTON echoes each one it acts on as "\b \b"
// with no line ending, and those must not stick to the front of the next line. Nothing else it prints holds one.
void photon_usb_lines_feed(photon_usb_lines_t *lines, const uint8_t *data, size_t len, photon_usb_line_fn_t emit, void *arg);

// ---- Console commands -------------------------------------------------------------------------------------

// PHOTON keeps 127 characters of a command and silently runs what is left (firmware/src/usb/cdc_console.c, C.line).
#define PHOTON_USB_COMMAND_MAX 127
#define PHOTON_USB_FRAME_MAX (PHOTON_USB_COMMAND_MAX + 1)

// One command as it goes on the wire, with one '\n'. Returns its length, or 0 if the line is refused: empty, too
// long, or holding a control or non-ASCII byte. Refusing those means one allowed line can never carry a second
// command past the console's allowed(). Not CRLF: PHOTON ends a line at CR and at LF alike, and an empty line prints
// its whole sensor table (cdc_console.c, console_task).
size_t photon_usb_frame_command(const char *line, char *out, size_t out_size);

// The one write that does not come from a command line: enough backspaces to empty PHOTON's input buffer, whatever was
// left in it, without running it. PHOTON keeps typed input across a USB disconnect, and only a line ending clears it, so
// a partial `disable 12 ` left by a terminal would otherwise be completed and run by the first command sent here. An
// empty buffer ignores these and echoes nothing (cdc_console.c, console_task). Returns the length, or 0 if out is too small.
size_t photon_usb_frame_input_erase(char *out, size_t out_size);

// ---- Link state -------------------------------------------------------------------------------------------

typedef enum {
    PHOTON_USB_DEVICE_NONE,
    PHOTON_USB_DEVICE_OTHER,
    PHOTON_USB_DEVICE_PHOTON,
} photon_usb_device_t;

typedef enum {
    PHOTON_USB_CONSOLE_CLOSED,
    PHOTON_USB_CONSOLE_OPENING,
    PHOTON_USB_CONSOLE_OPEN,
    PHOTON_USB_CONSOLE_FAILED,
} photon_usb_console_t;

// The state the rest of the app sees, worked out from what each task owns instead of stored, so two tasks never
// race to write it.
bridge_link_t photon_usb_link_compute(bool stack_failed, photon_usb_device_t device, bool midi_ok, photon_usb_console_t console);
