// Shared between the files of this component only.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

#define BOARD_I2C_TIMEOUT_MS 50

// Log `what` once when a chip stops answering and once when it comes back, so a chip polled from a
// timer cannot flood the console.
#define BOARD_LOG_TRANSITION(tag, failed_flag, failed_now, what)                     \
    do {                                                                             \
        if ((failed_now) && !(failed_flag)) {                                        \
            ESP_LOGE(tag, "%s does not answer", what);                               \
        } else if (!(failed_now) && (failed_flag)) {                                 \
            ESP_LOGI(tag, "%s answers again", what);                                 \
        }                                                                            \
        (failed_flag) = (failed_now);                                                \
    } while (0)

// rails.c
i2c_master_dev_handle_t board_i2c_add(uint8_t address, uint32_t speed_hz);
// Hold the panel and touch controller in reset and release them, in M5's order.
void board_expander_reset_panel(void);

// usb.c
void board_usb_restore_console(void);

// display.c: backlight off, DCS display off and sleep in. True if a panel was running and has been told;
// the caller allows it 120 ms to enter sleep.
bool board_display_prepare_restart(void);

// rtc.c: first contact from board_init(): read and clear interrupt flags, disable RTC interrupts.
void board_rtc_init(void);
// Stale flags off before a power-off, leaving an armed alarm armed.
void board_rtc_prepare_off(void);

// imu.c: first contact from board_init(): read and clear interrupt flags and unmap INT1, whatever an earlier
// boot or a motion wake left behind.
void board_imu_boot_clear(void);
// Accelerometer low power, gyro off, flags cleared, if an app has it running.
void board_imu_prepare_off(void);

// power.c
void board_power_init(void);
