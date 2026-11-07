// PHOTON Host: wires the modules together. See host_api.h.
#include "app_host.h"

#include "app.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "host_api.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "shell.h"
#include "tab5_board.h"

static const char *TAG = "app_host";

#define STORE_NAMESPACE "host"
#define STORE_KEY_PORT "photon_port"
#define STORE_KEY_BLE "ble"
// USB-A, which powers PHOTON and leaves USB-C for the computer. See bridge_photon_port_t for what USB-C would cost: PHOTON
// needs its own 5 V there.
#define PORT_DEFAULT BRIDGE_PHOTON_PORT_USB_A
// Off until turned on. A computer on USB-C that has also joined over Bluetooth gets every note twice.
#define BLE_DEFAULT false

// Only a held or just-released note waits at all, and it returns as soon as they have gone, so this is reached only
// on a dead link, a lost packet or a slow central: at the minimum MTU, 20 held notes at a 50 ms interval need about
// 300 ms.
#define HOST_CLOSE_BLE_FLUSH_MS 400

// The USB task only has to wake, send its releases and answer. A longer wait means it is stuck, and the sweep below
// covers that.
#define HOST_CLOSE_MIDI_STOP_MS 50

// Long enough for PHOTON's 5 V to fall away and its boards to reset.
#define PHOTON_POWER_OFF_US 1000000

// Sent at each connect, in order. Every entry must pass host_console_allowed().
static const char *const CONSOLE_CONNECT_COMMANDS[] = {"id", "nodes", "chmap"};

static const bridge_console_t CONSOLE = {
    .allowed = host_console_allowed,
    .on_line = host_route_console_line,
    .on_opening = host_model_console_reset,
    .connect_commands = CONSOLE_CONNECT_COMMANDS,
    .connect_command_count = sizeof CONSOLE_CONNECT_COMMANDS / sizeof CONSOLE_CONNECT_COMMANDS[0],
};

static bridge_photon_port_t s_port;
static bool s_ble_on;

static bridge_photon_config_t s_photon = {
    .on_midi = host_route_midi,
    .on_lost = host_route_link_lost,
    .on_midi_stopped = host_route_release_notes,
    .console = &CONSOLE,
};

static const bridge_ble_config_t BLE = {
    .device_name = "PHOTON Host",
    .on_uart_line = host_route_uart_line,
};

// Before the rails go, so a key held when the app closes is not left sounding on a Bluetooth receiver. USB-C's own
// shutdown handler then flushes what is left for it, and that link is still up at that point.
static void host_close(void)
{
    bridge_photon_stop_midi(HOST_CLOSE_MIDI_STOP_MS);  // First, so no note-on can follow the release.
    host_route_link_lost();
    bridge_ble_flush(HOST_CLOSE_BLE_FLUSH_MS);
}

// False if the partition cannot be read or the key is missing, so the caller keeps its default. Bluetooth's own start
// repairs an unreadable partition the way IDF documents.
static bool store_get(const char *key, uint8_t *value)
{
    nvs_handle_t handle;
    if (nvs_flash_init() != ESP_OK || nvs_open(STORE_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    const esp_err_t err = nvs_get_u8(handle, key, value);
    nvs_close(handle);
    return err == ESP_OK;
}

static esp_err_t store_set(const char *key, uint8_t value)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(STORE_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, key, value);
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    return err;
}

static bridge_photon_port_t port_load(void)
{
    uint8_t value;
    if (!store_get(STORE_KEY_PORT, &value) || (value != BRIDGE_PHOTON_PORT_USB_A && value != BRIDGE_PHOTON_PORT_USB_C)) {
        return PORT_DEFAULT;
    }
    return (bridge_photon_port_t)value;
}

bridge_photon_port_t host_photon_port(void)
{
    return s_port;
}

void host_photon_port_switch(bridge_photon_port_t port)
{
    if (port == s_port) {
        return;
    }
    const esp_err_t err = store_set(STORE_KEY_PORT, (uint8_t)port);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PHOTON's port not saved: %s", esp_err_to_name(err));
        return;
    }
    app_switch(APP_HOST);
}

static esp_timer_handle_t s_power_timer;

// On esp_timer's task. If the app has begun closing since, board_rails_set() leaves the rail off.
static void photon_power_restore(void *arg)
{
    (void)arg;
    board_rails_set(board_rails() | BOARD_RAIL_USB_A);
}

// To the USB host this is an unplug and a replug: DEV_GONE ends the connection through host_route_link_lost(), which releases
// held notes and forgets the console, and PHOTON's return opens the console afresh. A board powered from elsewhere on PHOTON's
// shared 5 V net, such as by another board's USB-C, does not restart.
bool host_photon_power_cycle(void)
{
    if (s_port != BRIDGE_PHOTON_PORT_USB_A) {
        return false;
    }
    if (s_power_timer == NULL) {
        const esp_timer_create_args_t args = {.callback = photon_power_restore, .name = "photon_power"};
        const esp_err_t err = esp_timer_create(&args, &s_power_timer);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "PHOTON's power cycle: %s", esp_err_to_name(err));
            return false;  // Without the timer nothing would turn the rail back on.
        }
    }
    if (!esp_timer_is_active(s_power_timer)) {
        board_rails_set(board_rails() & ~BOARD_RAIL_USB_A);  // Every other rail as it was: the radio's may be Bluetooth's.
        esp_timer_start_once(s_power_timer, PHOTON_POWER_OFF_US);
    }
    return true;
}

static bool ble_load(void)
{
    uint8_t value;
    return store_get(STORE_KEY_BLE, &value) ? value != 0 : BLE_DEFAULT;
}

bool host_ble_on(void)
{
    return s_ble_on;
}

bool host_ble_set(bool on)
{
    if (on == s_ble_on) {
        return true;
    }
    const esp_err_t err = store_set(STORE_KEY_BLE, on);
    if (!on) {
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Bluetooth off not saved: %s", esp_err_to_name(err));
            return false;
        }
        app_switch(APP_HOST);  // Nothing short of the reboot brings the radio stack down.
        return true;
    }
    // On even if it was not saved, for this boot: Bluetooth's start repairs a partition that could not be written, so the
    // next try can save.
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Bluetooth on not saved: %s", esp_err_to_name(err));
    }
    s_ble_on = true;
    bridge_ble_start(&BLE);
    return true;
}

void app_host_start(lv_obj_t *screen)
{
    s_port = port_load();
    s_ble_on = ble_load();
    s_photon.port = s_port;
    const bool photon_on_usb_c = s_port == BRIDGE_PHOTON_PORT_USB_C;
    if (photon_on_usb_c) {
        // Any 5 V on this cable comes through PHOTON's own rail and its small bus connectors, which are not there to charge a battery.
        board_charge_set(BOARD_CHARGE_OFF);
    }
    host_ui_start(screen);
    host_usbc_start(!photon_on_usb_c);
    if (s_ble_on) {
        bridge_ble_start(&BLE);
    }
    shell_power_watch(bridge_ble_uart_power);
    host_poll_start();
    bridge_photon_start(&s_photon);
    app_on_close(host_close);
}
