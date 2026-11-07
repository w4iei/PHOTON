// The apps in this image and what each may have powered. Everything not listed stays off.
// This image holds PHOTON Host only. The other id in app.h, the launcher's, has no start function, so the device boots
// straight into PHOTON Host and the shell's Home button powers off instead.
#include "app.h"
#include "app_host.h"
#include "tab5_board.h"

const app_t g_apps[APP_COUNT] = {
    // Half rate, since firmware cannot read what USB-C can supply. With PHOTON on USB-C the app turns charging off.
    // USB-A powers PHOTON when it is plugged in there.
    [APP_HOST] = {.title = "PHOTON Host",
                  .rails = BOARD_RAIL_USB_A,
                  .usb_c_device = true,
                  .charge = BOARD_CHARGE_HALF,
                  .start = app_host_start},
};
