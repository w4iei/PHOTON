// Every MIDI message passes through here, on the USB task, on its way out. Nothing here may wait.
#include "esp_timer.h"
#include "host_api.h"
#include "host_cw.h"

uint32_t host_now_us(void)
{
    return (uint32_t)esp_timer_get_time();
}

static void send_to_outputs(const uint8_t *msg, uint8_t len)
{
    bridge_usbc_midi_send(msg, len);
    bridge_ble_midi_send(msg, len);
}

// Every key's down and up, timed here as it arrives, for the Morse decoder.
static void cw_feed(const uint8_t *msg, uint8_t len)
{
    const uint8_t kind = msg[0] & 0xF0;
    if (len < 3 || (kind != 0x90 && kind != 0x80)) {
        return;
    }
    host_cw_key((uint16_t)((msg[0] & 0x0F) << 8 | (msg[1] & 0x7F)), kind == 0x90 && msg[2] != 0, host_now_us());
}

void host_route_midi(const uint8_t *msg, uint8_t len)
{
    send_to_outputs(msg, len);
    host_model_note(msg, len);
    cw_feed(msg, len);
}

// The releases sent from here never pass cw_feed(), so the decoder would go on thinking those keys are down.
void host_route_link_lost(void)
{
    host_model_release_all(send_to_outputs);
    host_model_console_reset();  // The key map belongs to the instrument that has just gone.
    host_cw_reset();
}

void host_route_release_notes(void)
{
    host_model_release_all(send_to_outputs);
    host_cw_reset();
}

void host_route_console_line(const char *line)
{
    if (host_model_data_line(line, (uint32_t)esp_timer_get_time())) {
        return;
    }
    host_model_console_line(line);
    // PHOTON sends a trace's samples far faster than Bluetooth could carry them as text, and the page plots them anyway.
    if (!host_console_line_is_sample(line)) {
        bridge_ble_uart_log("PHOTON: %s\r\n", line);
    }
}

void host_route_uart_line(const char *line)
{
    if (!host_uart_allowed(line)) {
        bridge_ble_uart_log("# not sent: from here PHOTON only takes %s\r\n", HOST_UART_COMMANDS);
    } else if (!bridge_photon_console_send(line)) {
        bridge_ble_uart_log("# not sent: PHOTON's console is not open\r\n");
    }
}
