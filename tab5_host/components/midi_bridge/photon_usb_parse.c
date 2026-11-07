#include "photon_usb_parse.h"

#include <string.h>

#define DESC_CONFIGURATION 0x02
#define DESC_INTERFACE 0x04
#define DESC_ENDPOINT 0x05
#define DESC_CONFIG_LEN 9
#define DESC_INTERFACE_LEN 9
#define DESC_ENDPOINT_LEN 7  // PHOTON's MIDI endpoints are 9 bytes, as Audio 1.0 has them, so bLength is what counts.
#define CLASS_AUDIO 0x01
#define SUBCLASS_MIDI_STREAMING 0x03
#define EP_DIR_IN 0x80
#define EP_TYPE_MASK 0x03
#define EP_TYPE_BULK 0x02
#define EP_SIZE_MASK 0x07FF

bool photon_usb_find_midi_in(const uint8_t *config, size_t len, photon_usb_midi_if_t *out)
{
    if (config == NULL || out == NULL || len < DESC_CONFIG_LEN || config[1] != DESC_CONFIGURATION) {
        return false;
    }
    size_t total = (size_t)config[2] | ((size_t)config[3] << 8);
    if (total > len) {
        total = len;  // wTotalLength is the device's word; `len` is what is really there.
    }

    bool in_midi = false;
    photon_usb_midi_if_t found = {0};
    for (size_t offset = 0; total - offset >= 2;) {
        const uint8_t *desc = config + offset;
        const uint8_t desc_len = desc[0];
        if (desc_len < 2 || desc_len > total - offset) {
            return false;  // A length of 0 would never advance, and an overrun reads past the descriptor.
        }
        if (desc[1] == DESC_INTERFACE && desc_len >= DESC_INTERFACE_LEN) {
            in_midi = desc[5] == CLASS_AUDIO && desc[6] == SUBCLASS_MIDI_STREAMING;
            found.interface_number = desc[2];
            found.alternate_setting = desc[3];
        } else if (in_midi && desc[1] == DESC_ENDPOINT && desc_len >= DESC_ENDPOINT_LEN) {
            const uint16_t size = (uint16_t)(desc[4] | (desc[5] << 8)) & EP_SIZE_MASK;
            if ((desc[2] & EP_DIR_IN) && (desc[3] & EP_TYPE_MASK) == EP_TYPE_BULK && size > 0) {
                found.in_endpoint = desc[2];
                found.in_max_packet = size;
                *out = found;
                return true;
            }
        }
        offset += desc_len;
    }
    return false;
}

size_t photon_usb_midi_transfer(const uint8_t *data, size_t len, photon_usb_decode_fn_t decode, photon_usb_emit_fn_t emit)
{
    const size_t packets = len / 4;
    for (size_t i = 0; i < packets; i++) {
        uint8_t msg[3];
        const uint8_t msg_len = decode(data + i * 4, msg);
        if (msg_len > 0 && msg_len <= sizeof msg) {
            emit(msg, msg_len);
        }
    }
    return packets;
}

void photon_usb_lines_reset(photon_usb_lines_t *lines)
{
    lines->len = 0;
    lines->discarding = false;
    lines->after_cr = false;
}

void photon_usb_lines_feed(photon_usb_lines_t *lines, const uint8_t *data, size_t len, photon_usb_line_fn_t emit, void *arg)
{
    for (size_t i = 0; i < len; i++) {
        const uint8_t byte = data[i];
        const bool lf_of_crlf = lines->after_cr && byte == '\n';
        lines->after_cr = false;
        if (lf_of_crlf) {
            continue;
        }
        if (byte == '\r' || byte == '\n') {
            lines->after_cr = byte == '\r';
            if (!lines->discarding) {
                lines->buf[lines->len] = '\0';
                emit(lines->buf, arg);
            }
            lines->len = 0;
            lines->discarding = false;
        } else if (byte == '\b') {
            if (lines->len > 0) {
                lines->len--;  // While discarding this changes nothing that is kept: the line end resets len.
            }
        } else if (!lines->discarding && byte != '\0') {
            if (lines->len == PHOTON_USB_LINE_MAX) {
                lines->discarding = true;
                lines->too_long++;
            } else {
                lines->buf[lines->len++] = (char)byte;
            }
        }
    }
}

size_t photon_usb_frame_command(const char *line, char *out, size_t out_size)
{
    if (line == NULL || out == NULL) {
        return 0;
    }
    size_t len = 0;
    while (line[len] != '\0') {
        const unsigned char c = (unsigned char)line[len];
        if (c < 0x20 || c > 0x7E || len == PHOTON_USB_COMMAND_MAX) {
            return 0;
        }
        len++;
    }
    if (len == 0 || out_size < len + 1) {
        return 0;
    }
    memcpy(out, line, len);
    out[len] = '\n';
    return len + 1;
}

size_t photon_usb_frame_input_erase(char *out, size_t out_size)
{
    if (out == NULL || out_size < PHOTON_USB_COMMAND_MAX) {
        return 0;
    }
    memset(out, 0x7F, PHOTON_USB_COMMAND_MAX);  // DEL, which PHOTON treats as it does \b.
    return PHOTON_USB_COMMAND_MAX;
}

bridge_link_t photon_usb_link_compute(bool stack_failed, photon_usb_device_t device, bool midi_ok, photon_usb_console_t console)
{
    if (stack_failed) {
        return BRIDGE_LINK_FAILED;
    }
    if (device == PHOTON_USB_DEVICE_NONE) {
        return BRIDGE_LINK_NOTHING;
    }
    if (device == PHOTON_USB_DEVICE_OTHER) {
        return BRIDGE_LINK_OTHER_DEVICE;
    }
    if (console == PHOTON_USB_CONSOLE_OPEN) {
        return midi_ok ? BRIDGE_LINK_READY : BRIDGE_LINK_FAILED;
    }
    if (console == PHOTON_USB_CONSOLE_FAILED) {
        return midi_ok ? BRIDGE_LINK_MIDI_ONLY : BRIDGE_LINK_FAILED;
    }
    return BRIDGE_LINK_STARTING;
}
