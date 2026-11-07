idf_component_register(
    SRCS "rails.c" "usb.c" "display.c" "rtc.c" "imu.c" "power.c" "mic.c"
         "bmi270/bmi2.c" "bmi270/bmi270.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "." "bmi270"
    REQUIRES lvgl esp_driver_i2c
    PRIV_REQUIRES esp_system esp_lvgl_port esp_lcd esp_lcd_st7121 esp_lcd_st7123 esp_lcd_ili9881c
                  esp_lcd_touch esp_lcd_touch_gt911 esp_lcd_touch_st7123 esp_codec_dev
                  esp_driver_ledc esp_driver_gpio esp_driver_i2s esp_hw_support esp_timer hal soc
)
