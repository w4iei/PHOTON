// Who owns full-speed PHY 0 (USB-C, GPIO24/25). The selection lives in LP_SYS, which a software reset
// may not clear, so every boot restores the default instead of trusting the reset.
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_private/periph_ctrl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/usb_serial_jtag_ll.h"
#include "hal/usb_utmi_ll.h"
#include "hal/usb_wrap_ll.h"
#include "soc/lp_system_struct.h"
#include "soc/usb_wrap_struct.h"
#include "tab5_board.h"

static const char *TAG = "usb";

// USB_FSLS PHY 0's pads. IDF's usb_new_phy() sets drive strength on OTG1.1's default pads (GPIO26/27), which
// are the I2S lines on this board, so it has to be done here for the pads actually in use.
#define PHY0_DM_GPIO GPIO_NUM_24
#define PHY0_DP_GPIO GPIO_NUM_25

// How long D+ stays released so the host sees the old device go, well above any host's debounce.
#define USB_DISCONNECT_MS 100

void board_usb_restore_console(void)
{
    // esp_restart() does not reset USB either way. After PHOTON Host the high-speed controller would otherwise keep
    // its transfers armed and its clock running in whichever app comes next. usb_host_install() starts it again.
    PERIPH_RCC_ATOMIC() {
        usb_utmi_ll_enable_bus_clock(true);
        usb_utmi_ll_reset_register();
        usb_utmi_ll_enable_bus_clock(false);
    }

    // A software reset leaves OTG1.1 and its D+ pull-up running. After an app that held USB-C, the host would
    // never see a disconnect, would keep talking to a device that has gone, and could not reach the console or
    // flash until the cable was replugged. This also covers a crash in that app, which never runs a close path.
    if (LP_SYS.usb_ctrl.sw_hw_usb_phy_sel && LP_SYS.usb_ctrl.sw_usb_phy_sel) {
        usb_serial_jtag_ll_phy_enable_pad(false);
        PERIPH_RCC_ATOMIC() {
            usb_wrap_ll_enable_bus_clock(true);
            usb_wrap_ll_reset_register();
            usb_wrap_ll_enable_bus_clock(false);
        }
        vTaskDelay(pdMS_TO_TICKS(USB_DISCONNECT_MS));
    }
    usb_serial_jtag_ll_phy_select(0);
    usb_serial_jtag_ll_phy_enable_pad(true);
}

esp_err_t board_usb_c_take(void)
{
    ESP_LOGI(TAG, "USB-C to OTG1.1, console stops");
    vTaskDelay(pdMS_TO_TICKS(20));  // Let that line leave the USB-Serial-JTAG FIFO.

    // Order matters: selecting PHY 0 for OTG1.1 moves USB-Serial-JTAG onto PHY 1, whose pads are GPIO26/27.
    // With its pad enable off first, it never drives those I2S lines.
    usb_serial_jtag_ll_phy_enable_pad(false);
    usb_wrap_ll_phy_select(&USB_WRAP, 0);

    // tinyusb_driver_install() -> usb_new_phy() -> usb_wrap_hal_init() enables the USB_WRAP pad and sets
    // pull overrides, and neither touches the LP_SYS selection, so this choice survives it.
    gpio_set_drive_capability(PHY0_DM_GPIO, GPIO_DRIVE_CAP_3);
    gpio_set_drive_capability(PHY0_DP_GPIO, GPIO_DRIVE_CAP_3);
    return ESP_OK;
}
