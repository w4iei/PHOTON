idf_component_register(
    SRCS "app_host.c" "host_route.c" "host_model.c" "host_poll.c" "host_usbc_log.c" "host_ui.c" "host_settings.c" "host_cal_page.c" "host_cw.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "."
    REQUIRES lvgl shell midi_bridge
    PRIV_REQUIRES tab5_board app_core esp_timer esp_system espressif__esp_tinyusb nvs_flash
)
