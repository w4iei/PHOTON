// Bluetooth LE MIDI out, as a peripheral. NimBLE runs here on the P4; the controller is the C6's stock firmware, reached
// through esp-hosted's HCI over SDIO. Framing and the queue are in ble_midi.c.
//
// Nothing here runs until bridge_ble_start(). esp_hosted 1.4.7 starts itself from a static constructor, before app_main,
// which in this image would claim GPIO8-13 for SDMMC beside an unpowered C6 and start its tasks in every app.
// CMakeLists.txt takes it off whole-archive linking, so the object holding that constructor is never linked and this
// file's esp_hosted_init() call is the only way in.
//
// Threads. bridge_ble_midi_send() runs on any task and only pushes to a lock-free ring. One task, ble_task, brings the
// radio up and then drains the ring. NimBLE's callbacks run on its own host task and only change state and wake ble_task.
// bridge_ble_flush() runs on the LVGL task as the app closes, and only reads what the others publish. Nothing is ever torn
// down: closing the app reboots, and board_prepare_restart() cuts the rail on the way.
//
// The Bluetooth UART shares all of this. Any task puts lines in its ring; ble_task is the only one that takes them out and sends, so the
// counts the stall logic relies on stay one thread's, and MIDI is looked at first on every pass.
#include <stdatomic.h>
#include <string.h>

#include "ble_hs_priv.h"  // NimBLE's private ble_hs_conn: the only place that says how much the controller still holds.
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_hosted_api_types.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "ble_midi.h"
#include "ble_uart.h"
#include "midi_bridge.h"
#include "midi_bridge_priv.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nvs_flash.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "tab5_board.h"
#include "usbc_ring.h"

static const char *TAG = "ble_midi_out";

#define TASK_STACK 6144
#define TASK_PRIO 18  // Just under USB-C's MIDI tasks, and well above the UI. Its work per packet is brief.
#define LINK_TASK_STACK 4096

// About 3 s for the link after power returns, from esp-hosted issue 240.
#define RADIO_SETTLE_MS 3000
// From GPIO15's reset to the C6's first event took 1233 ms in M5's factory boot log. With GIVE_UP_DELAY_MS this stays
// under 10 s for a reason: at 10 retries esp-hosted's own loop logs and pulses GPIO15, and stopping it there could catch
// it holding the log lock, or leave the pin driven.
#define LINK_TIMEOUT_MS 8000
#define SYNC_TIMEOUT_MS 10000  // NimBLE's reset and read-back commands over HCI.
#define GIVE_UP_DELAY_MS 1000

// Apple's Accessory Design Guidelines (2026-10-30) section 57.5: 20 ms for at least 30 s, then one of its longer list.
#define ADV_FAST_ITVL 32   // × 0.625 ms = 20 ms.
#define ADV_SLOW_ITVL 244  // × 0.625 ms = 152.5 ms.
#define ADV_FAST_MS 30000

// In BLE's 1.25 ms units: 7.5, 11.25 and 15 ms. RP-052 section 4 requires 15 ms or less and prefers the lowest both sides
// support, and no peripheral can know that in advance, so ask for each in turn. Only the last meets Apple's general
// rule in section 57.6, so expect a Mac or iPad to refuse or adjust the first two.
static const uint16_t INTERVAL_LADDER[] = {6, 9, 12};
#define INTERVAL_STEPS (sizeof INTERVAL_LADDER / sizeof INTERVAL_LADDER[0])
#define INTERVAL_FALLBACK_UNITS 24  // 30 ms: used for pacing only until the first interval is known.
#define SUPERVISION_TIMEOUT 600     // × 10 ms = 6 s, the bottom of Apple's 6-18 s.

// At most this many packets sit in the C6 waiting for their turn on air. Anything more is only a queue that cannot be
// cancelled, so during an outage the backlog stays in the ring, where a stale key-down can still be dropped.
#define MAX_IN_CONTROLLER 2
// Unless nothing at all has gone for this long. The limit relies on the C6 reporting completed packets promptly, which
// cannot be checked without the board; if it does not, this keeps data moving rather than stalling the link.
#define STALL_PROBE_MS BLE_MIDI_STALE_MS
// esp-hosted can lose a packet without telling anyone. If the C6 has no SDIO buffer for about 25 ms, sdio_write_task frees
// it, after esp_hosted_tx() has returned ESP_OK and NimBLE has counted it outstanding. So a note-off is gone while the
// link stays up, its count never falls and its controller credit never returns. Only ending the link settles that:
// NimBLE then gives the credits back. Lost packets stop holding the sender back after this long, and the link ends at
// the first spell this long with nothing completing, which playing keeps from happening. A real outage this long
// ends the link too, sooner than supervision would, which is no loss to anyone playing.
#define STALL_LIMIT_MS 1000
#define STALL_LIMIT_INTERVALS 8  // A central may hold a slow interval: a packet takes up to two of them to complete.
#define STALL_CHECK_MS 50        // How often to look while something is outstanding and nothing else wakes this task.
// Before ending a stalled link, how long to go on sending what is owed with nothing completing. Much longer than a live
// link needs, and short enough that a dead one still ends promptly.
#define FAREWELL_LIMIT_MS 200
#define FAREWELL_LIMIT_INTERVALS 8

#define ATT_DEFAULT_MTU 23
#define ATT_HEADER 3
#define LE_TX_OCTETS 251
#define LE_TX_TIME_US 2120

// About 24 KB, in PSRAM. Slots as long as USB-C's log, so a line comes out the same on both.
#define UART_RING_SLOTS 128u
#define UART_SLOT_BYTES 192u
_Static_assert((UART_RING_SLOTS & (UART_RING_SLOTS - 1)) == 0, "the ring needs a power of two");
_Static_assert(UART_SLOT_BYTES <= 256, "the slot's length byte has to reach its end");
#define UART_POLL_MS 10   // How often to look for text with a central listening. Text can wait, and MIDI wakes this task itself.
#define UART_TRIM_MS 250  // How often to make room with nobody listening.
#define UART_KEEP_ROOM 32u  // Slots left free for what arrives before the next look.

// Declared here rather than through esp_hosted's headers, which bring in its Wi-Fi types.
esp_err_t esp_hosted_init(void);
esp_err_t esp_hosted_get_coprocessor_fwversion(esp_hosted_coprocessor_fwver_t *ver);
esp_err_t transport_drv_reconfigure(void);
int __real_hosted_sdio_card_init(void *ctx);
void ble_store_config_init(void);  // NimBLE gives this no header; its examples declare it the same way.

static TaskHandle_t s_task;
static ble_midi_ring_t s_ring;
static ble_midi_tx_t *s_tx_state;  // On the heap with the ring, so apps without Bluetooth do not carry its bitmaps.
static uint8_t *s_tx_buf;
static size_t s_tx_len;  // A packet built but not yet accepted by NimBLE.

static _Atomic int s_state = BRIDGE_BLE_OFF;
static bridge_ble_config_t s_config;
static atomic_bool s_streaming;  // Connected and the central has turned notifications on.
static atomic_bool s_ring_ready;  // s_ring and s_task exist.
static atomic_bool s_link_lost;  // Since this task last looked. It might have missed s_streaming going false and true.
static atomic_bool s_closing;    // bridge_ble_flush() has run: no new MIDI, and everything sounding gets a note-off.
static atomic_bool s_sender_clear;  // ble_task holds nothing unsent, owes nothing, and nothing is left sounding.
static atomic_bool s_link_up;
static atomic_bool s_synced;
static atomic_bool s_transport_died;
static atomic_uint_fast16_t s_interval_units;  // 0 when not connected.
static atomic_uint_fast16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_midi_handle;
static uint8_t s_own_addr_type;
static size_t s_ladder_step;

static usbc_ring_t s_uart_ring;
static atomic_bool s_uart_ready;  // s_uart_ring exists.
static atomic_bool s_uart_open;   // Connected and the central has turned the UART's notifications on.
static uint16_t s_uart_tx_handle;
static _Atomic uint32_t s_uart_lost;
static _Atomic uint32_t s_uart_trimmed;  // Oldest lines dropped since the UART last opened, to keep the newest.
static ble_uart_rx_t s_uart_rx;          // NimBLE's task only.
// ble_task only. A packet being filled, or built and not yet accepted by NimBLE.
static uint8_t *s_uart_buf;
static uint32_t s_uart_len;
static uint32_t s_uart_room;
static uint32_t s_uart_offset;  // How far into the oldest line, when a packet ended part way through it.

static int gap_event(struct ble_gap_event *event, void *arg);

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

// ---- Failure -----------------------------------------------------------------------------------------------------

static void stop_task(const char *name)
{
    TaskHandle_t task = xTaskGetHandle(name);
    // Only a task waiting on something. One running right now could be inside the log and would take the lock with it.
    if (task != NULL && task != xTaskGetCurrentTaskHandle() && eTaskGetState(task) == eBlocked) {
        vTaskSuspend(task);
    }
}

// Runs on ble_task. esp-hosted 1.4.7 cannot be stopped and restarted (its transport_deinit_internal() is empty), so
// Bluetooth stays off until the app is next opened, which starts from a cut rail anyway.
static void radio_give_up(const char *why)
{
    atomic_store(&s_streaming, false);
    atomic_store(&s_state, BRIDGE_BLE_OFF);
    atomic_store(&s_interval_units, 0);
    ESP_LOGE(TAG, "radio off until the app is reopened: %s. USB-A and USB-C carry on", why);

    // Closing the app cuts the rail with this task still running, so a transport fault can be nothing but that. This
    // wait outlasts board_prepare_restart()'s 500 ms, so that the reboot comes first and board_rails_set() below cannot
    // turn USB-A back on in the middle of it. Nothing here is urgent.
    vTaskDelay(pdMS_TO_TICKS(GIVE_UP_DELAY_MS));

    // What is left of the bus would otherwise time out and log about once a second until the app closes.
    esp_log_level_set("H_SDIO_DRV", ESP_LOG_NONE);
    esp_log_level_set("sdio_wrapper", ESP_LOG_NONE);
    esp_log_level_set("sdmmc_io", ESP_LOG_NONE);
    esp_log_level_set("sdmmc_cmd", ESP_LOG_NONE);
    esp_log_level_set("sdmmc_req", ESP_LOG_NONE);
    esp_log_level_set("transport", ESP_LOG_NONE);

    stop_task("ble_link");
    stop_task("sdio_write");
    stop_task("sdio_read");
    stop_task("sdio_rx_buf");
    stop_task("sdio_process_rx");
    stop_task("nimble_host");

    // Only the radio rail, so whatever else the app has up stays up, such as PHOTON Host power-cycling USB-A.
    board_rails_set(board_rails() & ~BOARD_RAIL_RADIO);  // Releases GPIO8-15 first, then cuts the rail.
    for (;;) {
        vTaskSuspend(NULL);
    }
}

void bridge_ble_hosted_died(const char *what, esp_err_t err)
{
    ESP_LOGE(TAG, "radio transport failed at %s: %s", what, esp_err_to_name(err));
    atomic_store(&s_streaming, false);
    atomic_store(&s_state, BRIDGE_BLE_OFF);
    if (xTaskGetCurrentTaskHandle() == s_task) {
        radio_give_up(what);
    }
    atomic_store(&s_transport_died, true);
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
    for (;;) {
        vTaskSuspend(NULL);
    }
}

// esp-hosted's sdio_read task returns from its task function when this fails, and IDF aborts on a returning task. A
// silent C6 is the most likely fault there is, so catch it here; the linker sends the driver's table entry through this.
int __wrap_hosted_sdio_card_init(void *ctx)
{
    const int err = __real_hosted_sdio_card_init(ctx);
    if (err != ESP_OK) {
        bridge_ble_hosted_died("SDIO card init, the C6 did not answer", (esp_err_t)err);
    }
    return err;
}

// ---- GATT --------------------------------------------------------------------------------------------------------

static const ble_uuid128_t MIDI_SERVICE_UUID = {.u = {.type = BLE_UUID_TYPE_128}, .value = {BLE_MIDI_SERVICE_UUID_BYTES}};
static const ble_uuid128_t MIDI_IO_UUID = {.u = {.type = BLE_UUID_TYPE_128}, .value = {BLE_MIDI_IO_UUID_BYTES}};

// A read answers with no payload, as RP-052 section 5 requires of the central's first read. MIDI from the central has
// nowhere to go in this app, so a write is accepted and forgotten.
static int midi_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn;
    (void)attr;
    (void)ctxt;
    (void)arg;
    return 0;
}

static const ble_uuid128_t UART_SERVICE_UUID = {.u = {.type = BLE_UUID_TYPE_128}, .value = {BLE_UART_SERVICE_UUID_BYTES}};
static const ble_uuid128_t UART_RX_UUID = {.u = {.type = BLE_UUID_TYPE_128}, .value = {BLE_UART_RX_UUID_BYTES}};
static const ble_uuid128_t UART_TX_UUID = {.u = {.type = BLE_UUID_TYPE_128}, .value = {BLE_UART_TX_UUID_BYTES}};

static void uart_line_in(const char *line)
{
    if (s_config.on_uart_line != NULL) {
        s_config.on_uart_line(line);
    } else {
        bridge_ble_uart_log("# not sent: this app's Bluetooth UART only reports\r\n");
    }
}

static int uart_rx_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn;
    (void)attr;
    (void)arg;
    uint8_t bytes[BLE_MIDI_MAX_PAYLOAD];
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, bytes, sizeof bytes, &len) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;  // More than the MTU this end offers, so nothing a real central would send.
    }
    ble_uart_rx_feed(&s_uart_rx, bytes, len, uart_line_in);
    return 0;
}

// Nothing a notification can read back, so it needs no access callback of its own. NimBLE still wants one on the table.
static int uart_tx_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn;
    (void)attr;
    (void)ctxt;
    (void)arg;
    return 0;
}

// No encryption flags. RP-052 only recommends encryption, Apple's section 57.10 says not to ask for pairing unless a
// request has been rejected for it, and BlueZ's MIDI profile sets no security. Requiring it would add a pairing prompt
// and bonds that can go stale on either side, for keystrokes that are not secret. A central that does pair is honoured
// and its keys kept in NVS, which section 57.10 requires. The UART follows suit: its text is not secret either, and what
// comes in can only reach what on_uart_line lets it.
static const struct ble_gatt_svc_def SERVICES[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &MIDI_SERVICE_UUID.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                {
                    .uuid = &MIDI_IO_UUID.u,
                    .access_cb = midi_access,
                    .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_NOTIFY,
                    .val_handle = &s_midi_handle,
                },
                {0},
            },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &UART_SERVICE_UUID.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                {
                    .uuid = &UART_RX_UUID.u,
                    .access_cb = uart_rx_access,
                    .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
                },
                {
                    .uuid = &UART_TX_UUID.u,
                    .access_cb = uart_tx_access,
                    .flags = BLE_GATT_CHR_F_NOTIFY,
                    .val_handle = &s_uart_tx_handle,
                },
                {0},
            },
    },
    {0},
};

// ---- GAP ---------------------------------------------------------------------------------------------------------

// The central cannot hear any more, whatever the reason.
static void link_stopped(void)
{
    atomic_store(&s_streaming, false);
    atomic_store(&s_link_lost, true);
    xTaskNotifyGive(s_task);
}

static void advertise(bool fast)
{
    const struct ble_hs_adv_fields adv = {
        .flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP,
        .uuids128 = &MIDI_SERVICE_UUID,
        .num_uuids128 = 1,
        .uuids128_is_complete = 1,
    };
    // The service UUID leaves no room for the name in the advertising PDU. Apple's section 57.4 allows it in the scan
    // response, and the GAP service gives it to anyone who connects.
    const struct ble_hs_adv_fields rsp = {
        .name = (const uint8_t *)s_config.device_name,
        .name_len = (uint8_t)strlen(s_config.device_name),
        .name_is_complete = 1,
    };
    const struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
        .itvl_min = fast ? ADV_FAST_ITVL : ADV_SLOW_ITVL,
        .itvl_max = fast ? ADV_FAST_ITVL : ADV_SLOW_ITVL,
    };
    int rc = ble_gap_adv_set_fields(&adv);
    if (rc == 0) {
        rc = ble_gap_adv_rsp_set_fields(&rsp);
    }
    if (rc == 0) {
        rc = ble_gap_adv_start(s_own_addr_type, NULL, fast ? ADV_FAST_MS : BLE_HS_FOREVER, &params, gap_event, NULL);
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "advertising did not start: %d", rc);
        atomic_store(&s_state, BRIDGE_BLE_OFF);
        return;
    }
    atomic_store(&s_state, BRIDGE_BLE_ADVERTISING);
    ESP_LOGI(TAG, "advertising as \"%s\" every %d.%d ms", s_config.device_name, params.itvl_min * 5 / 8,
             (params.itvl_min * 5 % 8) * 10 / 8);
}

// Refreshes the interval this connection is using and returns it, 0 if the connection has gone.
static uint16_t note_interval(uint16_t conn)
{
    struct ble_gap_conn_desc desc;
    const uint16_t units = ble_gap_conn_find(conn, &desc) == 0 ? desc.conn_itvl : 0;
    atomic_store(&s_interval_units, units);
    return units;
}

// Walks down INTERVAL_LADDER until the central grants a rung or the ladder ends.
static void request_interval(uint16_t conn)
{
    while (s_ladder_step < INTERVAL_STEPS) {
        const uint16_t want = INTERVAL_LADDER[s_ladder_step];
        const uint16_t current = note_interval(conn);
        if (current == 0 || current <= want) {
            s_ladder_step = INTERVAL_STEPS;  // Gone, or as good as this rung already.
            return;
        }
        const struct ble_gap_upd_params params = {
            .itvl_min = want,
            .itvl_max = want,
            .latency = 0,
            .supervision_timeout = SUPERVISION_TIMEOUT,
        };
        const int rc = ble_gap_update_params(conn, &params);
        if (rc == 0 || rc == BLE_HS_EALREADY) {
            return;  // BLE_GAP_EVENT_CONN_UPDATE comes back to here.
        }
        ESP_LOGW(TAG, "interval %u us not requested: %d", (unsigned)want * 1250u, rc);
        s_ladder_step++;
    }
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status != 0) {
            ESP_LOGW(TAG, "connection attempt failed: %d", event->connect.status);
            advertise(true);
            break;
        }
        atomic_store(&s_conn_handle, event->connect.conn_handle);
        atomic_store(&s_state, BRIDGE_BLE_CONNECTED);
        s_ladder_step = 0;
        ESP_LOGI(TAG, "connected, interval %lu us",
                 (unsigned long)note_interval(event->connect.conn_handle) * 1250u);
        // Data length before the MTU exchange, as Apple's section 57.11 asks. Both are only wishes: a central without
        // them stays at the defaults, and that works. The central starts the MTU exchange, which NimBLE answers with
        // CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU. Starting it from here would take NimBLE's GATT client, and so its central
        // role, for centrals that per Apple's section 57.11 and BlueZ's GATT client ask anyway.
        ble_gap_set_data_len(event->connect.conn_handle, LE_TX_OCTETS, LE_TX_TIME_US);
        ble_gap_set_prefered_le_phy(event->connect.conn_handle, BLE_GAP_LE_PHY_2M_MASK, BLE_GAP_LE_PHY_2M_MASK,
                                    BLE_GAP_LE_PHY_CODED_ANY);
        break;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected, reason 0x%03x", event->disconnect.reason);
        atomic_store(&s_conn_handle, BLE_HS_CONN_HANDLE_NONE);
        atomic_store(&s_interval_units, 0);
        atomic_store(&s_uart_open, false);
        ble_uart_rx_reset(&s_uart_rx);
        link_stopped();
        advertise(true);
        break;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (event->adv_complete.reason == BLE_HS_ETIMEOUT) {
            advertise(false);
        }
        break;

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_midi_handle) {
            ESP_LOGI(TAG, "notifications %s", event->subscribe.cur_notify ? "on" : "off");
            if (event->subscribe.cur_notify) {
                atomic_store(&s_streaming, true);
                xTaskNotifyGive(s_task);
                // The central has finished discovery by now, so this cannot get in its way.
                request_interval(event->subscribe.conn_handle);
            } else {
                link_stopped();
            }
        } else if (event->subscribe.attr_handle == s_uart_tx_handle) {
            if (event->subscribe.cur_notify && !atomic_load(&s_uart_open)) {
                ESP_LOGI(TAG, "UART open. Kept the newest lines: %lu older dropped, %lu refused",
                         (unsigned long)atomic_exchange(&s_uart_trimmed, 0), (unsigned long)bridge_ble_uart_lost());
            }
            atomic_store(&s_uart_open, event->subscribe.cur_notify);
            xTaskNotifyGive(s_task);
        }
        break;

    case BLE_GAP_EVENT_CONN_UPDATE: {
        const uint16_t conn = event->conn_update.conn_handle;
        const uint16_t units = note_interval(conn);
        ESP_LOGI(TAG, "interval now %lu us, status %d", (unsigned long)units * 1250u, event->conn_update.status);
        if (s_ladder_step < INTERVAL_STEPS) {
            if (event->conn_update.status != 0 || units > INTERVAL_LADDER[s_ladder_step]) {
                s_ladder_step++;
                request_interval(conn);
            } else {
                s_ladder_step = INTERVAL_STEPS;
            }
        }
        break;
    }

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "ATT MTU %u", event->mtu.value);
        break;

    case BLE_GAP_EVENT_PHY_UPDATE_COMPLETE:
        ESP_LOGI(TAG, "PHY tx %u rx %u", event->phy_updated.tx_phy, event->phy_updated.rx_phy);
        break;

    case BLE_GAP_EVENT_ENC_CHANGE:
        ESP_LOGI(TAG, "encryption status %d", event->enc_change.status);
        break;

    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        // The central has lost its keys and wants to pair again. Ours are no use now.
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }

    default:
        break;
    }
    return 0;
}

static void on_reset(int reason)
{
    // A connection does not survive this. NimBLE retries by itself and on_sync follows.
    ESP_LOGW(TAG, "NimBLE reset, reason %d", reason);
    atomic_store(&s_conn_handle, BLE_HS_CONN_HANDLE_NONE);
    atomic_store(&s_interval_units, 0);
    atomic_store(&s_state, BRIDGE_BLE_OFF);
    atomic_store(&s_uart_open, false);
    ble_uart_rx_reset(&s_uart_rx);
    link_stopped();
}

static void on_sync(void)
{
    if (ble_hs_util_ensure_addr(0) != 0 || ble_hs_id_infer_auto(0, &s_own_addr_type) != 0) {
        ESP_LOGE(TAG, "no Bluetooth address from the controller");
        return;
    }
    atomic_store(&s_synced, true);
    xTaskNotifyGive(s_task);
    advertise(true);
}

static void nimble_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

// ---- Bring-up ----------------------------------------------------------------------------------------------------

// transport_drv_reconfigure() resets the C6 and then waits for it for up to 1000 s, so it gets a task of its own that
// ble_task can walk away from.
static void link_task(void *arg)
{
    (void)arg;
    if (transport_drv_reconfigure() == ESP_OK) {
        atomic_store(&s_link_up, true);
        xTaskNotifyGive(s_task);
    }
    for (;;) {
        vTaskSuspend(NULL);
    }
}

// Waits for `flag`, or for the transport to report a death. A false return means give up.
static bool wait_for(atomic_bool *flag, uint32_t timeout_ms)
{
    const int64_t give_up_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (!atomic_load(flag)) {
        const int64_t left_us = give_up_us - esp_timer_get_time();
        if (left_us <= 0 || atomic_load(&s_transport_died)) {
            return false;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(left_us / 1000 + 1));
    }
    return true;
}

// Bonds go in the partition that also holds other apps' settings, so erase only in the two cases IDF documents, where
// the partition is unreadable anyway. Without NVS a bond lasts until the next reboot; nothing else depends on it.
static void nvs_start(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "nvs: %s, erasing as IDF documents", esp_err_to_name(err));
        err = nvs_flash_erase();
        if (err == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs: %s", esp_err_to_name(err));
    }
}

static const char *bring_up(void)
{
    board_rails_set(board_rails() | BOARD_RAIL_RADIO);
    ESP_LOGI(TAG, "radio rail on, waiting %d ms", RADIO_SETTLE_MS);
    vTaskDelay(pdMS_TO_TICKS(RADIO_SETTLE_MS));

    const int64_t started_us = esp_timer_get_time();
    if (esp_hosted_init() != ESP_OK) {
        return "esp_hosted_init failed";
    }
    if (xTaskCreate(link_task, "ble_link", LINK_TASK_STACK, NULL, TASK_PRIO, NULL) != pdPASS) {
        return "no memory for the link task";
    }
    if (!wait_for(&s_link_up, LINK_TIMEOUT_MS)) {
        return "the C6 did not answer on SDIO in time";
    }
    ESP_LOGI(TAG, "transport up after %ld ms", (long)((esp_timer_get_time() - started_us) / 1000));
    // Worth a line: nothing else says which firmware this unit's C6 runs, and everything here assumes the 1.4 line.
    esp_hosted_coprocessor_fwver_t fw = {0};
    if (esp_hosted_get_coprocessor_fwversion(&fw) == ESP_OK) {
        ESP_LOGI(TAG, "C6 firmware %lu.%lu.%lu", (unsigned long)fw.major1, (unsigned long)fw.minor1,
                 (unsigned long)fw.patch1);
    } else {
        ESP_LOGW(TAG, "C6 firmware version not readable");
    }

    nvs_start();
    // ble_transport_ll_init() inside this finds the transport already up, so its fatal check cannot fire.
    if (nimble_port_init() != ESP_OK) {
        return "nimble_port_init failed";
    }
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (ble_gatts_count_cfg(SERVICES) != 0 || ble_gatts_add_svcs(SERVICES) != 0 ||
        ble_svc_gap_device_name_set(s_config.device_name) != 0) {
        return "GATT table refused";
    }
    ble_store_config_init();
    nimble_port_freertos_init(nimble_task);

    if (!wait_for(&s_synced, SYNC_TIMEOUT_MS)) {
        return "the controller did not answer over HCI";
    }
    ESP_LOGI(TAG, "ready, internal heap free %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return NULL;
}

// ---- Sending -----------------------------------------------------------------------------------------------------

static uint32_t interval_ms(void)
{
    uint32_t units = (uint32_t)atomic_load(&s_interval_units);
    if (units == 0) {
        units = INTERVAL_FALLBACK_UNITS;
    }
    return (units * 1250u + 999u) / 1000u;  // Up, so that pacing never beats the connection event.
}

static uint16_t packets_in_controller(uint16_t conn)
{
    ble_hs_lock();
    const struct ble_hs_conn *c = ble_hs_conn_find(conn);
    const uint16_t count = c != NULL ? c->bhc_outstanding_pkts : 0;
    ble_hs_unlock();
    return count;
}

static uint32_t stall_limit_ms(void)
{
    const uint32_t by_interval = STALL_LIMIT_INTERVALS * interval_ms();
    return by_interval > STALL_LIMIT_MS ? by_interval : STALL_LIMIT_MS;
}

static uint32_t farewell_limit_ms(void)
{
    const uint32_t by_interval = FAREWELL_LIMIT_INTERVALS * interval_ms();
    return by_interval > FAREWELL_LIMIT_MS ? by_interval : FAREWELL_LIMIT_MS;
}

// One notify at most, from what is owed and queued or kept from last time. Keeps the bytes if NimBLE does not take them.
static void notify_next(uint16_t conn, uint32_t now, uint32_t *last_sent_ms)
{
    if (s_tx_len == 0) {
        const uint16_t mtu = ble_att_mtu(conn);
        if (mtu < ATT_DEFAULT_MTU) {
            return;  // The connection has just gone. The disconnect event is on its way.
        }
        size_t max_len = (size_t)mtu - ATT_HEADER;
        if (max_len > BLE_MIDI_MAX_PAYLOAD) {
            max_len = BLE_MIDI_MAX_PAYLOAD;
        }
        // RP-052 section 9: a packet should not span more than twice the connection interval.
        s_tx_state->off_as_vel0 = bridge_off_as_vel0();
        s_tx_len = ble_midi_next_packet(&s_ring, s_tx_state, now, max_len, 2u * interval_ms(), s_tx_buf);
        if (s_tx_len == 0) {
            return;  // Everything queued had gone stale.
        }
    }
    // A failed mbuf must not lose a note-off.
    struct os_mbuf *om = ble_hs_mbuf_from_flat(s_tx_buf, (uint16_t)s_tx_len);
    if (om != NULL && ble_gatts_notify_custom(conn, s_midi_handle, om) == 0) {
        s_tx_len = 0;
        *last_sent_ms = now;
        ble_midi_tx_handed_over(s_tx_state);
    }
}

// The link may be alive with only its count wrong, and the central may never come back, so what is owed goes out over
// it first. New MIDI stops here: a note-off still queued is owed anyway, and a note-on is not wanted on a link that is
// ending. The disconnect event then advertises as usual. If the command itself is lost, NimBLE times out and resets,
// which on_reset() handles the same way. On a dead link the event can take the rest of the supervision timeout, which
// is the controller's to decide.
static void end_stalled_link(uint16_t conn, uint16_t outstanding, uint32_t *last_sent_ms)
{
    ESP_LOGW(TAG, "no progress for %lu ms with %u packets outstanding, ending the link", (unsigned long)stall_limit_ms(),
             outstanding);
    atomic_store(&s_streaming, false);
    atomic_store(&s_uart_open, false);  // Or a central with only the UART would bring send_loop() back here until the disconnect event.
    ble_midi_ring_discard(&s_ring, s_tx_state);
    s_tx_len = 0;
    ble_midi_tx_farewell_start(s_tx_state, outstanding, now_ms());
    const uint32_t limit_ms = farewell_limit_ms();
    for (;;) {
        if ((uint16_t)atomic_load(&s_conn_handle) != conn || atomic_load(&s_transport_died)) {
            return;  // send_loop() takes it from here.
        }
        const uint32_t now = now_ms();
        if (s_tx_len != 0 || ble_midi_tx_owes(s_tx_state)) {
            notify_next(conn, now, last_sent_ms);
        }
        if (ble_midi_tx_farewell_done(s_tx_state, packets_in_controller(conn), s_tx_len != 0, now, limit_ms)) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(interval_ms()));
    }
    ESP_LOGI(TAG, "%s", ble_midi_tx_owes(s_tx_state) ? "ending the link with note-offs unsent" : "owed note-offs sent");
    link_stopped();  // So they stay owed to the next subscriber as well.
    const int rc = ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    if (rc != 0 && rc != BLE_HS_EALREADY && rc != BLE_HS_ENOTCONN) {
        ESP_LOGE(TAG, "could not end the link: %d", rc);
    }
}

// One notify at most. Returns once the packet has gone, or has been kept to try again.
static void send_one(uint16_t conn, uint16_t in_controller, uint16_t in_flight, uint32_t *last_sent_ms)
{
    const uint32_t now = now_ms();
    if (in_controller == 0 && s_tx_len == 0) {
        // All acknowledged, so none of those note-offs need repeating. Only checked here, on the way to sending more: a
        // link lost after a quiet spell repeats the last few, which does no harm, and no timer is needed for this.
        ble_midi_tx_confirm(s_tx_state);
    }
    // At close there is no later for the backlog to be dropped in, and what is queued is mostly the release-all.
    if (in_flight >= MAX_IN_CONTROLLER && (int32_t)(now - *last_sent_ms) < (int32_t)STALL_PROBE_MS &&
        !atomic_load(&s_closing)) {
        return;
    }
    notify_next(conn, now, last_sent_ms);
}

static void sleep_until_woken(TickType_t ticks)
{
    atomic_store(&s_sender_clear, s_tx_len == 0 && !ble_midi_tx_owes(s_tx_state) && !ble_midi_tx_sounding(s_tx_state));
    ulTaskNotifyTake(pdTRUE, ticks);
}

static uint32_t uart_fill(const void *data, uint32_t len)
{
    const uint32_t room = s_uart_room - s_uart_len;
    const uint32_t take = len < room ? len : room;
    memcpy(s_uart_buf + s_uart_len, data, take);
    s_uart_len += take;
    return take;
}

// One notify at most. Keeps the bytes if NimBLE does not take them. Counted like MIDI's, so a packet esp-hosted loses here ends the link in
// the same way rather than leaving the count stuck and MIDI held back behind it.
static void uart_send_one(uint16_t conn)
{
    if (s_uart_len == 0) {
        const uint16_t mtu = ble_att_mtu(conn);
        if (mtu < ATT_DEFAULT_MTU) {
            return;  // The connection has just gone. The disconnect event is on its way.
        }
        const uint32_t max_len = (uint32_t)mtu - ATT_HEADER;
        s_uart_room = max_len < BLE_MIDI_MAX_PAYLOAD ? max_len : BLE_MIDI_MAX_PAYLOAD;
        usbc_log_drain(&s_uart_ring, &s_uart_offset, uart_fill);
        if (s_uart_len == 0) {
            return;
        }
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(s_uart_buf, (uint16_t)s_uart_len);
    if (om != NULL && ble_gatts_notify_custom(conn, s_uart_tx_handle, om) == 0) {
        s_uart_len = 0;
        ble_midi_tx_handed_over(s_tx_state);
    }
}

// MIDI has nothing to send, so this is the UART's turn, and then this task rests until MIDI wakes it or there is more to look at. Sends only
// with the controller empty: MIDI's next packet then still has a place at once, and each UART packet passes through a moment that lets
// ble_midi_tx_confirm() see all of MIDI's acknowledged.
static void uart_turn_and_sleep(uint16_t conn, uint16_t in_controller)
{
    const bool open = atomic_load(&s_uart_ready) && conn != BLE_HS_CONN_HANDLE_NONE && atomic_load(&s_uart_open);
    if (!open) {
        atomic_fetch_add_explicit(&s_uart_trimmed,
                                  usbc_log_trim(&s_uart_ring, &s_uart_offset, UART_RING_SLOTS - UART_KEEP_ROOM),
                                  memory_order_relaxed);
        sleep_until_woken(in_controller != 0 ? pdMS_TO_TICKS(STALL_CHECK_MS) : pdMS_TO_TICKS(UART_TRIM_MS));
        return;
    }
    if (in_controller == 0 && !atomic_load(&s_closing)) {
        uart_send_one(conn);
    }
    sleep_until_woken(pdMS_TO_TICKS(UART_POLL_MS));
}

// One notify per connection interval, with the first after a quiet spell going at once. NimBLE cannot see the C6's
// connection events, so this paces by the clock: a message waits for the next event in the C6 regardless.
static void send_loop(void)
{
    TickType_t next = xTaskGetTickCount();
    uint32_t last_sent_ms = now_ms();
    for (;;) {
        if (atomic_load(&s_transport_died)) {
            radio_give_up("the transport stopped");
        }
        if (atomic_exchange(&s_link_lost, false)) {
            // Whatever a central may be left sounding gets its note-off when one next subscribes. See the header.
            ble_midi_ring_discard(&s_ring, s_tx_state);
            s_tx_len = 0;
            ble_midi_tx_link_lost(s_tx_state);
        }
        const uint16_t conn = (uint16_t)atomic_load(&s_conn_handle);
        if (!atomic_load(&s_streaming) || conn == BLE_HS_CONN_HANDLE_NONE) {
            // Nobody is listening, and when somebody is it will not want this.
            ble_midi_ring_discard(&s_ring, s_tx_state);
            s_tx_len = 0;
            // A central may want only the UART, and then the stall logic below never runs for it.
            const uint16_t uart_in_controller = conn != BLE_HS_CONN_HANDLE_NONE ? packets_in_controller(conn) : 0;
            if (atomic_load(&s_uart_open) && !atomic_load(&s_closing) &&
                ble_midi_tx_stalled(s_tx_state, uart_in_controller, now_ms(), stall_limit_ms())) {
                end_stalled_link(conn, uart_in_controller, &last_sent_ms);
                continue;
            }
            uart_turn_and_sleep(conn, uart_in_controller);
            continue;
        }
        const uint16_t in_controller = packets_in_controller(conn);
        // Not while closing: the reboot ends the link anyway, and ending it now could lose the release-all still queued.
        if (!atomic_load(&s_closing) && ble_midi_tx_stalled(s_tx_state, in_controller, now_ms(), stall_limit_ms())) {
            end_stalled_link(conn, in_controller, &last_sent_ms);
            continue;
        }
        const uint16_t in_flight =
            ble_midi_tx_in_flight(s_tx_state, in_controller, MAX_IN_CONTROLLER, now_ms(), stall_limit_ms());
        const bool nothing_queued = s_tx_len == 0 && ble_midi_ring_empty(&s_ring);
        if (nothing_queued && atomic_load(&s_closing)) {
            ble_midi_tx_release_sounding(s_tx_state);
        }
        if (nothing_queued && !ble_midi_tx_owes(s_tx_state)) {
            // All acknowledged, on this last pass before sleeping. Otherwise a link lost long afterwards would send the last note-offs
            // again, and by then someone may have turned that stop back on at the console.
            if (in_controller == 0) {
                ble_midi_tx_confirm(s_tx_state);
            }
            uart_turn_and_sleep(conn, in_controller);
            continue;
        }
        // Before anything leaves the ring, so that bridge_ble_flush() never sees both an idle ring and this still true
        // while a message is only in this task's hands.
        atomic_store(&s_sender_clear, false);
        const int32_t early = (int32_t)(next - xTaskGetTickCount());
        if (early > 0) {
            ulTaskNotifyTake(pdTRUE, (TickType_t)early);  // A new message wakes this early. It just waits again.
            continue;
        }
        send_one(conn, in_controller, in_flight, &last_sent_ms);
        next = xTaskGetTickCount() + pdMS_TO_TICKS(interval_ms());
    }
}

static void ble_task(void *arg)
{
    (void)arg;
    const char *failure = bring_up();
    if (failure != NULL) {
        radio_give_up(failure);
    }
    send_loop();
}

// ---- midi_bridge.h --------------------------------------------------------------------------------------------------

void bridge_ble_start(const bridge_ble_config_t *config)
{
    if (s_task != NULL) {
        return;
    }
    s_config = *config;
    // Internal RAM: producer and consumer race on these with atomics, and only this app pays for them.
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    ble_midi_slot_t *slots = heap_caps_malloc(BLE_MIDI_RING_SLOTS * sizeof *slots, caps);
    s_tx_buf = heap_caps_malloc(BLE_MIDI_MAX_PAYLOAD, caps);
    s_tx_state = heap_caps_calloc(1, sizeof *s_tx_state, caps);
    if (slots == NULL || s_tx_buf == NULL || s_tx_state == NULL) {
        ESP_LOGE(TAG, "no memory for the MIDI queue. Bluetooth stays off");
        return;
    }
    ble_midi_ring_init(&s_ring, slots, BLE_MIDI_RING_SLOTS);
    s_ring.state_channels = config->state_channels;
    s_tx_state->state_channels = config->state_channels;

    // Before the task, so its first line is kept. The text in PSRAM, as USB-C's log does, and the sequence words in internal RAM, since
    // producers race on those with atomics. Without these the UART stays quiet and MIDI is unaffected.
    _Atomic uint32_t *uart_seq = heap_caps_malloc(UART_RING_SLOTS * sizeof *uart_seq, caps);
    uint8_t *uart_slots = heap_caps_malloc(UART_RING_SLOTS * UART_SLOT_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_uart_buf = heap_caps_malloc(BLE_MIDI_MAX_PAYLOAD, caps);
    if (uart_seq != NULL && uart_slots != NULL && s_uart_buf != NULL) {
        usbc_ring_init(&s_uart_ring, uart_seq, uart_slots, UART_RING_SLOTS, UART_SLOT_BYTES);
        atomic_store_explicit(&s_uart_ready, true, memory_order_release);
    } else {
        ESP_LOGE(TAG, "no memory for the Bluetooth UART");
    }

    if (xTaskCreate(ble_task, "ble_midi", TASK_STACK, NULL, TASK_PRIO, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "no memory for its task. Bluetooth stays off");
        return;
    }
    atomic_store_explicit(&s_ring_ready, true, memory_order_release);
}

bridge_ble_state_t bridge_ble_state(void)
{
    return (bridge_ble_state_t)atomic_load(&s_state);
}

uint16_t bridge_ble_interval_us(void)
{
    const uint32_t us = (uint32_t)atomic_load(&s_interval_units) * 1250u;
    return us > UINT16_MAX ? UINT16_MAX : (uint16_t)us;
}

bool bridge_ble_listening(void)
{
    return atomic_load_explicit(&s_streaming, memory_order_acquire);
}

bool bridge_ble_midi_send(const uint8_t *msg, uint8_t len)
{
    if (!atomic_load_explicit(&s_ring_ready, memory_order_acquire) || atomic_load_explicit(&s_closing, memory_order_acquire)) {
        return false;
    }
    const bool streaming = bridge_ble_listening();
    if (!streaming && !ble_midi_ring_must_keep(&s_ring, msg, len)) {
        return false;
    }
    if (!ble_midi_ring_push(&s_ring, msg, len, now_ms())) {
        return false;
    }
    xTaskNotifyGive(s_task);
    return streaming;
}

uint32_t bridge_ble_midi_dropped(void)
{
    return s_ring.slots != NULL ? ble_midi_ring_dropped(&s_ring) : 0;
}

void bridge_ble_uart_vlog(const char *fmt, va_list ap)
{
    if (atomic_load_explicit(&s_uart_ready, memory_order_acquire) && !usbc_log_vput(&s_uart_ring, fmt, ap)) {
        atomic_fetch_add_explicit(&s_uart_lost, 1, memory_order_relaxed);
    }
}

void bridge_ble_uart_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    bridge_ble_uart_vlog(fmt, ap);
    va_end(ap);
}

void bridge_ble_uart_power(float volts, float amps, float watts)
{
    if (bridge_ble_uart_open()) {
        bridge_ble_uart_log("# POWER %.2f V %.3f A %.2f W\r\n", (double)volts, (double)amps, (double)watts);
    }
}

bool bridge_ble_uart_open(void)
{
    return atomic_load(&s_uart_open);
}

uint32_t bridge_ble_uart_lost(void)
{
    return atomic_load_explicit(&s_uart_lost, memory_order_relaxed);
}

void bridge_ble_flush(uint32_t timeout_ms)
{
    // First, so nothing more is queued. A note-on from the USB task can land after a release-all, and with this set
    // ble_task sends it a note-off too rather than leaving it sounding.
    atomic_store(&s_closing, true);
    if (!atomic_load(&s_streaming)) {
        return;
    }
    xTaskNotifyGive(s_task);

    const int64_t started_us = esp_timer_get_time();
    const int64_t give_up_us = started_us + (int64_t)timeout_ms * 1000;
    for (bool waited = false;; waited = true) {
        const uint16_t conn = (uint16_t)atomic_load(&s_conn_handle);
        if (!atomic_load(&s_streaming) || conn == BLE_HS_CONN_HANDLE_NONE) {
            return;  // The link went. Nothing more can be done from here.
        }
        // In this order. A message leaves the ring only after s_sender_clear falls, and that rises again only once NimBLE
        // has the packet, by when packets_in_controller() counts it.
        if (ble_midi_ring_idle(&s_ring) && atomic_load(&s_sender_clear) && packets_in_controller(conn) == 0) {
            if (waited) {
                ESP_LOGI(TAG, "flushed in %ld ms", (long)((esp_timer_get_time() - started_us) / 1000));
            }
            return;
        }
        if (esp_timer_get_time() >= give_up_us) {
            ESP_LOGW(TAG, "flush gave up after %lu ms", (unsigned long)timeout_ms);
            return;
        }
        vTaskDelay(1);
    }
}
