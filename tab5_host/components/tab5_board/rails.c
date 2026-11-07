// System I2C and the two PI4IOE5V6408 expanders: switched rails, resets, charger, soft power-off.
//
// Reboots must not disturb the expanders. Both outputs and LCD_RST survive esp_restart(), and a chip reset
// returns every pin to high impedance with pull-down, which would drop charging and pull LCD_RST low. So the
// chip-reset register is written only after a cold boot; a warm boot writes the intended state and reads it
// back. docs/ARCHITECTURE.md, "Ownership".
#include "board_priv.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "tab5_board.h"

static const char *TAG = "rails";

#define I2C_SCL_GPIO 32
#define I2C_SDA_GPIO 31
#define I2C_SPEED_HZ 400000

#define EXPANDER1_ADDR 0x43
#define EXPANDER2_ADDR 0x44

#define REG_CHIP_RESET 0x01
#define REG_IO_DIR 0x03
#define REG_OUT_SET 0x05
#define REG_OUT_H_IM 0x07
#define REG_IN_DEF_STA 0x09
#define REG_PULL_EN 0x0B
#define REG_PULL_SEL 0x0D
#define REG_IN_STA 0x0F
#define REG_INT_MASK 0x11

// Expander 1 (0x43). P1 and P2 are left out of the pull enables below, which M5 includes: between M5's pull
// writes and its direction write they would be inputs pulled up, a brief SPK_EN and EXT5V_EN. CAM_RST likewise,
// because the camera is held in reset (low) here rather than released as in M5's init.
#define E1_SPK_EN (1u << 1)
#define E1_EXT5V_EN (1u << 2)
#define E1_LCD_RST (1u << 4)
#define E1_TP_RST (1u << 5)
#define E1_HP_DET (1u << 7)
#define E1_PULL_SEL 0b01111111
#define E1_PULL_EN 0b00111001
#define E1_OUT_SET E1_TP_RST  // LCD_RST latched low, so as an output it can only pull down.
#define E1_DIR_LCD_RESET 0b01111111
#define E1_DIR_RUN 0b01101111  // LCD_RST an input with its pull-up: released, never driven high.

// Expander 2 (0x44).
#define E2_WLAN_PWR_EN (1u << 0)
#define E2_USB5V_EN (1u << 3)
#define E2_PWROFF_PULSE (1u << 4)
#define E2_CHARGE_HALF_RATE (1u << 5)  // Net nCHG_QC_EN. Not quick charge: high halves the charge current via NTC.
#define E2_CHG_STAT (1u << 6)
#define E2_CHG_EN (1u << 7)
#define E2_DIR 0b10111001

// The C6's SDIO, reset and strap lines. Their pull-ups go to the C6's rail, so with that rail off a P4 pin
// held high would back-feed it.
#define RADIO_PIN_MASK (0xFFull << 8)

#define CHARGE_SETTLE_MS 50  // M5's pause between choosing the rate and enabling the charger.
#define LOCK_TIMEOUT_MS 200
#define PANEL_SLEEP_MS 120   // DCS sleep-in. The usual panel figure: no ST7121 datasheet is public. Untested.
#define RADIO_OFF_MS 500     // Long enough off that a wedged C6 restarts cleanly.

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_e1;
static i2c_master_dev_handle_t s_e2;
// Read-modify-write on an expander register must not interleave with another task's.
static SemaphoreHandle_t s_lock;
static bool s_e1_failed;
static bool s_e2_failed;
static bool s_radio_on;
static volatile uint32_t s_rails;
static volatile bool s_closing;

static esp_err_t reg_write(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t value)
{
    if (dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t buf[2] = {reg, value};
    return i2c_master_transmit(dev, buf, sizeof buf, BOARD_I2C_TIMEOUT_MS);
}

static esp_err_t reg_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *value)
{
    if (dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(dev, &reg, 1, value, 1, BOARD_I2C_TIMEOUT_MS);
}

static void note_result(i2c_master_dev_handle_t dev, esp_err_t err)
{
    if (dev == s_e1) {
        BOARD_LOG_TRANSITION(TAG, s_e1_failed, err != ESP_OK, "expander 0x43");
    } else {
        BOARD_LOG_TRANSITION(TAG, s_e2_failed, err != ESP_OK, "expander 0x44");
    }
}

// If the read fails nothing is written: writing a guess would change the other outputs. Bounded in every
// path, so that board_prepare_restart() and the cutoff cannot hang here.
static esp_err_t reg_update(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t clear, uint8_t set)
{
    if (s_lock == NULL || xSemaphoreTake(s_lock, pdMS_TO_TICKS(LOCK_TIMEOUT_MS)) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t value = 0;
    esp_err_t err = reg_read(dev, reg, &value);
    if (err == ESP_OK) {
        err = reg_write(dev, reg, (uint8_t)((value & ~clear) | set));
    }
    xSemaphoreGive(s_lock);
    note_result(dev, err);
    return err;
}

static bool input_high(i2c_master_dev_handle_t dev, uint8_t mask)
{
    if (s_lock == NULL || xSemaphoreTake(s_lock, pdMS_TO_TICKS(LOCK_TIMEOUT_MS)) != pdTRUE) {
        return false;
    }
    uint8_t value = 0;
    const esp_err_t err = reg_read(dev, REG_IN_STA, &value);
    xSemaphoreGive(s_lock);
    note_result(dev, err);
    return err == ESP_OK && (value & mask) != 0;
}

static esp_err_t read_back(i2c_master_dev_handle_t dev, uint8_t want_out, uint8_t want_dir)
{
    uint8_t out = 0;
    uint8_t dir = 0;
    esp_err_t err = reg_read(dev, REG_OUT_SET, &out);
    if (err == ESP_OK) {
        err = reg_read(dev, REG_IO_DIR, &dir);
    }
    if (err == ESP_OK && (out != want_out || dir != want_dir)) {
        ESP_LOGE(TAG, "expander read-back: out 0x%02x dir 0x%02x, wanted 0x%02x 0x%02x", out, dir, want_out, want_dir);
    }
    return err;
}

// Cold boot follows M5's register order, including its 10 ms reset pulse. Warm boot writes the same state with
// no chip reset and no pulse: the panel gets its pulse when the display starts. Off from M5: SPK_EN and
// EXT5V_EN stay off and CAM_RST stays low.
static esp_err_t expander1_init(bool cold)
{
    esp_err_t err = ESP_OK;
    if (cold) {
        uint8_t ignored = 0;
        err |= reg_write(s_e1, REG_CHIP_RESET, 0xFF);
        err |= reg_read(s_e1, REG_CHIP_RESET, &ignored);
    }
    err |= reg_write(s_e1, REG_PULL_SEL, E1_PULL_SEL);
    err |= reg_write(s_e1, REG_PULL_EN, E1_PULL_EN);
    err |= reg_write(s_e1, REG_OUT_SET, E1_OUT_SET);
    err |= reg_write(s_e1, REG_OUT_H_IM, 0b00000000);
    if (cold) {
        err |= reg_write(s_e1, REG_IO_DIR, E1_DIR_LCD_RESET);
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    err |= reg_write(s_e1, REG_IO_DIR, E1_DIR_RUN);
    if (cold) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return err != ESP_OK ? ESP_FAIL : read_back(s_e1, E1_OUT_SET, E1_DIR_RUN);
}

// M5's register order. Off from M5: WLAN_PWR_EN and USB5V_EN stay off. CHG_EN on a warm boot is kept as it is,
// with no dip; board_charge_set() turns it on if it is not.
static esp_err_t expander2_init(bool cold)
{
    esp_err_t err = ESP_OK;
    uint8_t out = 0;
    if (cold) {
        uint8_t ignored = 0;
        err |= reg_write(s_e2, REG_CHIP_RESET, 0xFF);
        err |= reg_read(s_e2, REG_CHIP_RESET, &ignored);
    } else {
        err |= reg_read(s_e2, REG_OUT_SET, &out);
        out &= E2_CHG_EN;  // Full rate, rails off, no power-off pulse in progress.
    }
    err |= reg_write(s_e2, REG_IO_DIR, E2_DIR);
    err |= reg_write(s_e2, REG_OUT_H_IM, 0b00000110);
    err |= reg_write(s_e2, REG_PULL_SEL, 0b10111001);
    err |= reg_write(s_e2, REG_PULL_EN, 0b11111001);
    err |= reg_write(s_e2, REG_IN_DEF_STA, 0b01000000);
    err |= reg_write(s_e2, REG_INT_MASK, 0b10111111);
    err |= reg_write(s_e2, REG_OUT_SET, out);
    return err != ESP_OK ? ESP_FAIL : read_back(s_e2, out, E2_DIR);
}

static void radio_pins_release(void)
{
    const gpio_config_t cfg = {
        .pin_bit_mask = RADIO_PIN_MASK,
        .mode = GPIO_MODE_DISABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);
}

i2c_master_dev_handle_t board_i2c_add(uint8_t address, uint32_t speed_hz)
{
    if (s_bus == NULL) {
        return NULL;
    }
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = address,
        .scl_speed_hz = speed_hz,
    };
    i2c_master_dev_handle_t dev = NULL;
    if (i2c_master_bus_add_device(s_bus, &cfg, &dev) != ESP_OK) {
        ESP_LOGE(TAG, "cannot add I2C device 0x%02x", address);
        return NULL;
    }
    return dev;
}

esp_err_t board_init(void)
{
    if (s_bus != NULL) {
        return ESP_OK;
    }

    board_usb_restore_console();
    radio_pins_release();

    // The IDF driver logs three lines per NACK. A missing chip must cost one line, from the code that asked.
    esp_log_level_set("i2c.master", ESP_LOG_NONE);

    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = I2C_SDA_GPIO,
        .scl_io_num = I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .flags.enable_internal_pullup = true,
    };
    const esp_err_t bus_err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (bus_err != ESP_OK) {
        ESP_LOGE(TAG, "I2C bus: %s", esp_err_to_name(bus_err));
        return bus_err;
    }

    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_e1 = board_i2c_add(EXPANDER1_ADDR, I2C_SPEED_HZ);
    s_e2 = board_i2c_add(EXPANDER2_ADDR, I2C_SPEED_HZ);

    const esp_reset_reason_t why = esp_reset_reason();
    const bool cold = why == ESP_RST_POWERON || why == ESP_RST_EXT;
    ESP_LOGI(TAG, "reset reason %d, %s boot", (int)why, cold ? "cold" : "warm");

    // A silent expander is reported but is not an error: main ESP_ERROR_CHECKs this, and rebooting would only
    // hide the one line that says what is wrong.
    note_result(s_e1, expander1_init(cold));
    note_result(s_e2, expander2_init(cold));

    // Before anything else. RTC nIRQ, BMI270 INT1 and the power-off pulse share one wire into the PMS150G, and
    // a held line reportedly resets the device after about 1 s.
    board_rtc_init();
    board_imu_boot_clear();

    board_charge_set(BOARD_CHARGE_FULL);
    board_power_init();
    return ESP_OK;
}

i2c_master_bus_handle_t board_i2c(void)
{
    return s_bus;
}

size_t board_i2c_scan(uint8_t *addrs, size_t max)
{
    if (s_bus == NULL || addrs == NULL) {
        return 0;
    }
    size_t found = 0;
    for (uint8_t address = 0x08; address < 0x78 && found < max; address++) {
        if (i2c_master_probe(s_bus, address, BOARD_I2C_TIMEOUT_MS) == ESP_OK) {
            addrs[found++] = address;
        }
    }
    return found;
}

void board_rails_set(uint32_t rails)
{
    if (s_closing) {
        // A late caller, such as the radio giving up, must not repower what closing has just cut. At a low-voltage
        // cutoff that would put PHOTON back on a battery at its limit.
        ESP_LOGW(TAG, "rails left off while closing");
        return;
    }
    const bool radio = (rails & BOARD_RAIL_RADIO) != 0;
    if (!radio && s_radio_on) {
        radio_pins_release();  // Before the cut. board_init() has already released them at boot.
    }
    const uint8_t e1_on = ((rails & BOARD_RAIL_SPEAKER) ? E1_SPK_EN : 0) | ((rails & BOARD_RAIL_EXT_5V) ? E1_EXT5V_EN : 0);
    const uint8_t e2_on = (radio ? E2_WLAN_PWR_EN : 0) | ((rails & BOARD_RAIL_USB_A) ? E2_USB5V_EN : 0);
    reg_update(s_e1, REG_OUT_SET, E1_SPK_EN | E1_EXT5V_EN, e1_on);
    if (reg_update(s_e2, REG_OUT_SET, E2_WLAN_PWR_EN | E2_USB5V_EN, e2_on) == ESP_OK) {
        s_radio_on = radio;
    }
    s_rails = rails;
    ESP_LOGI(TAG, "rails on: 0x%02x", (unsigned)rails);
}

uint32_t board_rails(void)
{
    return s_rails;
}

// After M5's bsp_reset_tp: LCD_RST and TP_RST low, then TP_RST high and LCD_RST released as an input. GPIO23
// goes to its reset state with the pull-up on first, which straps a GT911 to 0x14 as TP_RST rises
// (esp_lcd_touch_gt911.h: INT high at power-on gives 0x14). M5 waits
// 100 ms each way. Every app switch sits through this, and the caller retries until the controller answers;
// board_display_start() adds the rest of M5's wait for the panels this has not been tried on.
void board_expander_reset_panel(void)
{
    gpio_reset_pin(GPIO_NUM_23);
    reg_update(s_e1, REG_OUT_SET, E1_LCD_RST | E1_TP_RST, 0);
    reg_update(s_e1, REG_IO_DIR, 0, E1_LCD_RST);
    vTaskDelay(pdMS_TO_TICKS(20));
    reg_update(s_e1, REG_OUT_SET, E1_LCD_RST, E1_TP_RST);
    reg_update(s_e1, REG_IO_DIR, E1_LCD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
}

bool board_usb_c_present(void)
{
    return input_high(s_e2, E2_CHG_STAT);
}

bool board_headphones_present(void)
{
    return input_high(s_e1, E1_HP_DET);
}

void board_charge_set(board_charge_t rate)
{
    if (rate == BOARD_CHARGE_OFF) {
        reg_update(s_e2, REG_OUT_SET, E2_CHG_EN, 0);
        return;
    }
    // Rate first. An already running charger only changes rate, with no pause and no dip: the warm-boot path.
    const bool half = rate == BOARD_CHARGE_HALF;
    if (reg_update(s_e2, REG_OUT_SET, half ? 0 : E2_CHARGE_HALF_RATE, half ? E2_CHARGE_HALF_RATE : 0) != ESP_OK) {
        return;
    }
    uint8_t out = 0;
    if (reg_read(s_e2, REG_OUT_SET, &out) != ESP_OK || (out & E2_CHG_EN)) {
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(CHARGE_SETTLE_MS));
    reg_update(s_e2, REG_OUT_SET, 0, E2_CHG_EN);
}

// Best effort: every step is bounded and failure of one does not stop the next. Nothing is deleted, because
// other tasks are still running against these objects until the reset. The waits overlap, so the total stays
// near 500 ms with the radio on and 120 ms without.
void board_prepare_restart(void)
{
    s_closing = true;
    const bool panel_told = board_display_prepare_restart();
    reg_update(s_e1, REG_OUT_SET, E1_SPK_EN, 0);
    reg_update(s_e2, REG_OUT_SET, E2_USB5V_EN, 0);

    bool radio_cut = false;
    if (s_radio_on) {
        radio_pins_release();
        radio_cut = reg_update(s_e2, REG_OUT_SET, E2_WLAN_PWR_EN, 0) == ESP_OK;
        s_radio_on = !radio_cut;
    }
    if (radio_cut) {
        vTaskDelay(pdMS_TO_TICKS(RADIO_OFF_MS));
    } else if (panel_told) {
        vTaskDelay(pdMS_TO_TICKS(PANEL_SLEEP_MS));
    }
}

// M5's bsp_generate_poweroff_signal: 100 ms high, 100 ms low, three times. Short, because a long hold on this
// line is a reset rather than a power-off.
void board_power_off(void)
{
    board_rtc_prepare_off();
    board_imu_prepare_off();
    ESP_LOGW(TAG, "power off");
    for (int i = 0; i < 3; i++) {
        reg_update(s_e2, REG_OUT_SET, 0, E2_PWROFF_PULSE);
        vTaskDelay(pdMS_TO_TICKS(100));
        reg_update(s_e2, REG_OUT_SET, E2_PWROFF_PULSE, 0);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGW(TAG, "still running after the power-off pulses");
}
