// Everything that knows about the Tab5 PCB. Apps never touch a pin, an I2C address or an expander
// bit; they ask for a rail, a clock reading or a block of microphone samples. Pin facts are
// from M5Stack's published Tab5 schematic (https://docs.m5stack.com/en/core/Tab5).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "lvgl.h"

// ---- Bring-up ------------------------------------------------------------------------------

// I2C bus and both IO expanders with every switched rail off, the camera in reset, charging on at full
// rate, and RTC and IMU interrupt flags cleared. Expanders are chip-reset only after a cold boot. Safe
// after any reset, including a software restart from an app that had taken USB-C. Call first. Returns an
// error only if the bus cannot be created: a silent chip logs one line and boot carries on.
esp_err_t board_init(void);
i2c_master_bus_handle_t board_i2c(void);
// Probe the system bus for what answers, for the bring-up page. Writes addresses in rising order.
size_t board_i2c_scan(uint8_t *addrs, size_t max);

// ---- Switched rails ------------------------------------------------------------------------

typedef enum {
    BOARD_RAIL_RADIO = 1u << 0,    // WLAN_PWR_EN: the ESP32-C6.
    BOARD_RAIL_USB_A = 1u << 1,    // USB5V_EN: VBUS on the USB-A port.
    BOARD_RAIL_EXT_5V = 1u << 2,   // EXT5V_EN: M5-Bus, HY2.0-4P and side header 5 V.
    BOARD_RAIL_SPEAKER = 1u << 3,  // SPK_EN: the NS4150B amplifier.
} board_rail_t;

// Turn the listed rails on and every other switched rail off. While the radio rail is off, GPIO8-15 are high
// impedance with no pull-ups, because a pin held high would back-feed the C6.
void board_rails_set(uint32_t rails);
// The rails last set, so a caller can change one without cutting the others, such as the radio rail Bluetooth raised.
uint32_t board_rails(void);

// Call just before esp_restart(). Backlight off, panel display off and sleep in, amp off, USB-A rail off, then
// if the radio rail was on: GPIO8-15 released, rail cut, about 500 ms off so a wedged C6 restarts. Best effort,
// about 120 ms without the radio and 500 ms with it, and it cannot hang. Safe if the display or radio never
// started. Nothing is deleted, since other tasks may still be using it.
void board_prepare_restart(void);

// ---- USB-C ---------------------------------------------------------------------------------

// USB-A is on the high-speed PHY and always host. USB-C is on full-speed PHY 0 (GPIO24/25), which
// at reset belongs to USB-Serial-JTAG. This hands PHY 0 to the OTG1.1 controller so TinyUSB can
// use USB-C, and stops the console. Call before tinyusb_driver_install(). board_init() undoes it
// on the next boot. OTG1.1's default PHY 1 pins (GPIO26/27) carry I2S here, so an app must not
// use the microphones or the codec while it holds USB-C this way.
esp_err_t board_usb_c_take(void);
// Something is on USB-C, going by expander input E2.P6 as M5's demo reads it. That pin is CHG_STAT, the
// charger's LED and BAT_STAT outputs, so treat it as a hint until checked against a real plug and unplug.
bool board_usb_c_present(void);

// ---- Display and touch ---------------------------------------------------------------------

typedef enum {
    BOARD_PANEL_UNKNOWN,
    BOARD_PANEL_ILI9881C,  // First units; GT911 touch at 0x14.
    BOARD_PANEL_ST7123,    // From 2025-10; integrated touch at 0x55, touch FW version 3.
    BOARD_PANEL_ST7121,    // From 2026-04; integrated touch at 0x55, touch FW version 1.
} board_panel_t;

// Detect the panel revision, start MIPI-DSI, touch and LVGL. The UI is landscape, 1280x720,
// RGB565. The backlight stays off until the first frame after the first board_ui_unlock(), then
// goes to 45% or to what board_backlight_set() asked for. Returns NULL on failure.
lv_display_t *board_display_start(void);
board_panel_t board_panel(void);
const char *board_panel_name(void);
void board_backlight_set(uint8_t percent);
// Rotate the UI by 180 degrees (the landscape flip), for pick-up orientation.
void board_display_flip(bool flipped);
// LVGL may only be touched while holding this. A timeout of 0 waits forever.
bool board_ui_lock(uint32_t timeout_ms);
void board_ui_unlock(void);

// The touch controller's firmware version as read at detection. -1 if none was read (GT911).
int board_touch_fw_version(void);

#define BOARD_TOUCH_MAX_POINTS 5
typedef struct {
    int16_t x, y;  // UI coordinates, as LVGL reports them.
} board_touch_point_t;
// The fingers down at the last poll. Returns how many were written.
size_t board_touch_points(board_touch_point_t *out, size_t max);

// ---- Real-time clock (RX8130CE, 0x32, supercap backup) -------------------------------------

// All times are UTC. A time is invalid when the chip's voltage-low flag is set, when its fields are
// out of range, or when its year is before 2025 (never set; this unit shipped reading 2012).

// Read the RTC and set the system clock from it. False if the time is invalid; the system clock
// is then left alone.
bool board_rtc_sync_system(void);
// False if the time is invalid or the chip does not answer. `out` is filled whenever it answers.
bool board_rtc_read(struct tm *out);
// Also marks the time valid by clearing the voltage-low flag.
esp_err_t board_rtc_write(const struct tm *in);
// Wake from board_power_off() at this time. Call only just before board_power_off(), never to get an event
// while running: the RTC interrupt shares a wire with the power-off pulse into the power controller, so while
// the device is up it could power it off or reset it. One-minute resolution: tm_sec is ignored and it fires as
// that minute starts. board_init() disarms any alarm left from before.
esp_err_t board_rtc_alarm_set(const struct tm *when);
esp_err_t board_rtc_alarm_clear(void);

typedef struct {
    struct tm time;    // As the chip holds it, even if invalid.
    bool voltage_low;  // The chip's VLF flag: its backup was lost.
    bool valid;
} board_rtc_status_t;
// For the bring-up page. False if the chip does not answer.
bool board_rtc_status(board_rtc_status_t *out);

// ---- IMU (BMI270, 0x68) --------------------------------------------------------------------

typedef struct {
    float accel_g[3];   // In the chip's own axes, not yet mapped to the device.
    float gyro_dps[3];
} board_imu_sample_t;

// Takes about 300 ms. May fail if power returned within about 5 s of an abrupt cut; that is an
// error return, never a hang.
esp_err_t board_imu_start(void);
esp_err_t board_imu_read(board_imu_sample_t *out);
void board_imu_stop(void);

// ---- Power (INA226, 0x41; charger; soft power-off) -----------------------------------------

typedef struct {
    float bus_v;      // Battery-side voltage as the INA226 reads it.
    float current_a;  // Positive when discharging. Net battery current: on USB this is not device draw.
    float power_w;    // Same sign as current_a.
    bool charging;    // Battery current flowing in, beyond a small threshold. Not the charger's status pin.
} board_power_t;

esp_err_t board_power_read(board_power_t *out);
// True at or below 6.6 V on the last reading. A separate always-on guard in this layer powers the device off
// after three readings 5 s apart at or below 6.3 V while on battery: below 6 V the pack latches off until it
// is re-seated.
bool board_power_low(void);
// Called once on the guard's task, with the rails still up, before that cutoff powers off.
void board_power_on_cutoff(void (*hook)(void));
// Full is about 0.99 A and half about 0.49 A. board_init() leaves it at full. Turning the charger on follows
// M5's order: rate first, 50 ms, then enable. FULL stays the zero value: an unset field means full.
typedef enum {
    BOARD_CHARGE_FULL = 0,
    BOARD_CHARGE_HALF,
    BOARD_CHARGE_OFF,
} board_charge_t;
void board_charge_set(board_charge_t rate);
// Pulse PWROFF: cuts system power, keeping only the standby rail. First clears RTC flags (an armed alarm stays
// armed) and, if an app has the IMU running, puts it in accelerometer low power with the gyro off, since it
// keeps power and settings while the device is off. Does not return on battery.
// On USB power the device may stay up, so the caller must not assume it has gone.
void board_power_off(void);

// ---- Microphones (ES7210, 0x40) -------------------------------------------------------------

// Stereo capture of the two on-board MEMS microphones (ES7210 MIC1, MIC2) as interleaved signed
// 16-bit left/right at 48 kHz. ES7210 MIC3 is the headphone-loopback echo reference and MIC4 the
// headset microphone; neither is captured here. esp_codec_dev's ES7210 driver steps gain in 3 dB to 33 dB,
// then 34.5, 36 and 37.5 dB. Fractions of a dB are dropped first.
esp_err_t board_mic_start(float gain_db);
// Blocks until `frames` stereo frames are read or the timeout ends. Returns frames read.
// Safe against board_mic_stop() from another task: this returns early and stop waits for it.
size_t board_mic_read(int16_t *interleaved, size_t frames, uint32_t timeout_ms);
// How many times the driver's receive queue overflowed since boot: audio lost to a late read.
uint32_t board_mic_overflows(void);
void board_mic_stop(void);
bool board_headphones_present(void);
