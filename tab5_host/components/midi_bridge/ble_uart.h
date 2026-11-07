// The Bluetooth UART's pure part: turning what a central writes into lines. Plain C with no ESP-IDF, so a test can run it on a
// Mac. ble_midi_out.c holds the service, because it owns the link and the one task that may send on it.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Nordic's UART service, which nRF Connect, Bluefruit and most Bluetooth terminal apps already know. Least significant byte first, as
// NimBLE wants: 6E400001-B5A3-F393-E0A9-E50E24DCCA9E, then ...02 for what the central writes and ...03 for what it hears.
#define BLE_UART_UUID_BYTES(last) \
    0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0, 0x93, 0xF3, 0xA3, 0xB5, (last), 0x00, 0x40, 0x6E
#define BLE_UART_SERVICE_UUID_BYTES BLE_UART_UUID_BYTES(0x01)
#define BLE_UART_RX_UUID_BYTES BLE_UART_UUID_BYTES(0x02)
#define BLE_UART_TX_UUID_BYTES BLE_UART_UUID_BYTES(0x03)

// Far longer than any command anything here takes.
#define BLE_UART_LINE_MAX 63u

// All of this starts zeroed. One task only.
typedef struct {
    char line[BLE_UART_LINE_MAX + 1];
    uint8_t len;
    bool spoiled;  // Too long, or holding a byte no command has. Thrown away at its line ending.
} ble_uart_rx_t;

// A write can end anywhere, so a line may take several, and one may hold several lines. A line is handed over only whole, so a command
// that is cut or has a stray byte in it can never reach `on_line` as a different, valid one. CR, LF and CRLF all end a line.
static inline void ble_uart_rx_feed(ble_uart_rx_t *rx, const uint8_t *data, size_t len, void (*on_line)(const char *line))
{
    for (size_t i = 0; i < len; i++) {
        const uint8_t byte = data[i];
        if (byte == '\r' || byte == '\n') {
            if (!rx->spoiled && rx->len > 0) {
                rx->line[rx->len] = '\0';
                on_line(rx->line);
            }
            rx->len = 0;
            rx->spoiled = false;
        } else if (byte < 0x20 || byte > 0x7E || rx->len >= BLE_UART_LINE_MAX) {
            rx->spoiled = true;
        } else {
            rx->line[rx->len++] = (char)byte;
        }
    }
}

// A half-typed line must not join whatever the next central sends.
static inline void ble_uart_rx_reset(ble_uart_rx_t *rx)
{
    rx->len = 0;
    rx->spoiled = false;
}
