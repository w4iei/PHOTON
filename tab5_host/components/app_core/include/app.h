// One application per boot. An app is a static descriptor; "closing" it is a reboot, so each
// app starts from clean hardware and a clean heap. Same rule as the Waveshare board's PHOTON
// mode, for the same reason: USB personality, audio and radio cannot leak between apps.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "lvgl.h"
#include "tab5_board.h"

// An image leaves an app out by giving it no start function, or by not listing its id.
typedef enum {
    APP_LAUNCHER,
    APP_HOST,
    APP_COUNT
} app_id_t;

typedef struct {
    const char *title;
    uint32_t rails;      // BOARD_RAIL_* bits this app needs; everything else is off.
    bool usb_c_device;   // Takes USB-C for TinyUSB (USB-Serial-JTAG console stops).
    board_charge_t charge;  // Charge rate for this app; unset means full, as the factory firmware does.
    // Called once on the LVGL task with the display locked. Build the UI, start tasks, return.
    // NULL: the app is not in this image. The launcher does not list it, and nothing boots or switches to it.
    void (*start)(lv_obj_t *screen);
} app_t;

// The apps in this image, indexed by app_id_t. Defined in main/app_table.c.
extern const app_t g_apps[APP_COUNT];

// Where cold boot, a crash and a switch to a missing app go: the launcher, or in an image without one, the
// first app that has a start function.
app_id_t app_home(void);
// Which app this boot runs. Cold boot and any crash reset give app_home(); a software reset without
// a switch, such as a console reboot, stays in the same app.
app_id_t app_boot_target(void);
// If the previous app crashed: its id, else APP_COUNT. The launcher reports it.
app_id_t app_boot_crashed(void);
// Close the current app and start `next`, or app_home() if `next` is not in this image. Does not return.
void app_switch(app_id_t next) __attribute__((noreturn));
// Close the current app as app_switch() does, then power off. On USB power the device may stay up; it then
// opens app_home(), since the panel is already off. Does not return.
void app_power_off(void) __attribute__((noreturn));
// Optional: called first in app_switch() and app_power_off(), while the rails are still up, for anything that has
// to reach the outside world before the app closes. Shutdown handlers run too late for that: the radio and USB-A
// are off by then.
void app_on_close(void (*close)(void));
