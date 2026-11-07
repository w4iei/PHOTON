// Boot: bring up the board, set up exactly what this boot's app needs, hand it the screen.
#include "app.h"
#include "esp_err.h"
#include "esp_log.h"
#include "tab5_board.h"

static const char *TAG = "main";

void app_main(void)
{
    ESP_ERROR_CHECK(board_init());
    board_rtc_sync_system();

    const app_id_t id = app_boot_target();
    const app_t *app = &g_apps[id];
    ESP_LOGI(TAG, "starting %s", app->title);

    board_rails_set(app->rails);
    board_charge_set(app->charge);
    if (app->usb_c_device) {
        ESP_ERROR_CHECK(board_usb_c_take());
    }

    lv_display_t *display = board_display_start();
    if (display == NULL) {
        ESP_LOGE(TAG, "no display");
        return;
    }
    board_ui_lock(0);
    app->start(lv_display_get_screen_active(display));
    board_ui_unlock();
}
