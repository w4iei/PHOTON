// INA226 at 0x41, on the battery lead: 5 mohm shunt R39 between SYS_BAT_PRE (battery connector, IN+ and VBUS)
// and SYS_BAT_2S (system, IN-). A positive current register therefore means discharging, confirmed on this
// unit by unplugging USB-C. It sees only the battery lead, so on USB it reads net battery current, not draw.
//
// Also the low-voltage guard. Below 6 V the pack's protection latches and the battery has to be re-seated, and
// nothing on the schematic shuts the system down first, so firmware has to. The 6.3 V and 6.6 V thresholds are
// estimates, not measured: M5's docs give 6.0 V as the minimum and its block diagram 6.5 V.
#include "board_priv.h"

#include <stdbool.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tab5_board.h"

static const char *TAG = "power";

static void (*volatile s_cutoff_hook)(void);

#define CHARGING_BELOW_A -0.05f  // Well above the INA226's own offset, which is about 2 mA on this shunt.

#define LOW_V 6.6f
#define CUTOFF_V 6.3f
#define GUARD_PERIOD_MS 5000
#define GUARD_SAMPLES 3
// Stricter than "positive": a powered P4 and panel draw hundreds of mA on battery, whereas a board on USB with
// the pack out reads about 0 V and a current that is only noise. That must not power off.
#define ON_BATTERY_ABOVE_A 0.02f
#define GUARD_STACK 6144  // Float logging, then the whole cutoff path.
#define GUARD_PRIORITY 2

#define INA226_ADDR 0x41
#define INA226_SPEED_HZ 400000

#define REG_CONFIG 0x00
#define REG_BUS_V 0x02
#define REG_POWER 0x03
#define REG_CURRENT 0x04
#define REG_CALIBRATION 0x05

// Averages 16, bus and shunt conversion 1.1 ms, continuous: what M5's configure() call writes.
#define INA226_CONFIG 0x0527
// M5's calibrate(0.005, 8.192) rounds the current LSB up to 0.3 mA, so CAL = 0.00512 / (0.0003 * 0.005).
#define INA226_CALIBRATION 3413
#define BUS_V_PER_LSB 0.00125f
#define CURRENT_A_PER_LSB 0.0003f
#define POWER_W_PER_LSB (25.0f * CURRENT_A_PER_LSB)

static i2c_master_dev_handle_t s_dev;
static bool s_configured;
static bool s_failed;
static volatile bool s_low;

static esp_err_t reg_write16(uint8_t reg, uint16_t value)
{
    const uint8_t buf[3] = {reg, (uint8_t)(value >> 8), (uint8_t)value};
    return i2c_master_transmit(s_dev, buf, sizeof buf, BOARD_I2C_TIMEOUT_MS);
}

static esp_err_t reg_read16(uint8_t reg, uint16_t *value)
{
    uint8_t buf[2];
    const esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, buf, sizeof buf, BOARD_I2C_TIMEOUT_MS);
    if (err == ESP_OK) {
        *value = (uint16_t)(buf[0] << 8 | buf[1]);
    }
    return err;
}

static esp_err_t configure(void)
{
    if (s_configured) {
        return ESP_OK;
    }
    esp_err_t err = reg_write16(REG_CONFIG, INA226_CONFIG);
    if (err == ESP_OK) {
        err = reg_write16(REG_CALIBRATION, INA226_CALIBRATION);
    }
    s_configured = err == ESP_OK;
    return err;
}

// A task rather than esp_timer: the cutoff path sleeps for most of a second.
static void guard_task(void *arg)
{
    (void)arg;
    int consecutive = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(GUARD_PERIOD_MS));
        board_power_t now;
        if (board_power_read(&now) != ESP_OK) {
            consecutive = 0;  // No reading is no reason to act.
            continue;
        }
        s_low = now.bus_v <= LOW_V;
        if (now.bus_v > CUTOFF_V || now.current_a <= ON_BATTERY_ABOVE_A) {
            consecutive = 0;
            continue;
        }
        consecutive++;
        ESP_LOGW(TAG, "battery %.2f V at %.3f A, at or below cutoff (%d of %d)", (double)now.bus_v, (double)now.current_a,
                 consecutive, GUARD_SAMPLES);
        if (consecutive >= GUARD_SAMPLES) {
            if (s_cutoff_hook != NULL) {
                s_cutoff_hook();  // While the rails are up, so what an app must say first can still leave.
                s_cutoff_hook = NULL;
            }
            board_prepare_restart();
            board_power_off();
            consecutive = 0;  // Still here: try again after another full count.
        }
    }
}

void board_power_init(void)
{
    s_dev = board_i2c_add(INA226_ADDR, INA226_SPEED_HZ);
    if (s_dev == NULL) {
        return;
    }
    BOARD_LOG_TRANSITION(TAG, s_failed, configure() != ESP_OK, "INA226");
    if (xTaskCreate(guard_task, "power_guard", GUARD_STACK, NULL, GUARD_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(TAG, "cannot start the low-voltage guard");
    }
}

void board_power_on_cutoff(void (*hook)(void))
{
    s_cutoff_hook = hook;
}

bool board_power_low(void)
{
    return s_low;
}

esp_err_t board_power_read(board_power_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint16_t bus = 0;
    uint16_t current = 0;
    uint16_t power = 0;
    esp_err_t err = configure();
    if (err == ESP_OK) {
        err = reg_read16(REG_BUS_V, &bus);
    }
    if (err == ESP_OK) {
        err = reg_read16(REG_CURRENT, &current);
    }
    if (err == ESP_OK) {
        err = reg_read16(REG_POWER, &power);
    }
    BOARD_LOG_TRANSITION(TAG, s_failed, err != ESP_OK, "INA226");
    if (err != ESP_OK) {
        return err;
    }

    out->bus_v = bus * BUS_V_PER_LSB;
    out->current_a = (int16_t)current * CURRENT_A_PER_LSB;
    // The power register is a magnitude; give it the current's sign.
    out->power_w = power * POWER_W_PER_LSB * (out->current_a < 0 ? -1.0f : 1.0f);
    // From the current, not CHG_STAT: M5 reads that pin as "charging" in one place and "USB-C present" in
    // another, and it stays high once a full pack has stopped taking current.
    out->charging = out->current_a < CHARGING_BELOW_A;
    return ESP_OK;
}
