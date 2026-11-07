# Vendored from M5Tab5-UserDemo commit fe8aa051, platforms/tab5/components/esp_lcd_st7121, with one local change in
# esp_lcd_st7121.c: the wait after display on (0x29) is 120 ms, not 800. Espressif's BSP has no ST7121 driver.
# See LICENSE (M5Stack's repository licence, MIT) and the SPDX lines in the sources (Espressif, Apache-2.0).
# M5's cu_pkg_define_version call is dropped: it needs cmake_utilities and nothing here uses it.
idf_component_register(SRCS "esp_lcd_st7121.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_lcd esp_driver_gpio)
