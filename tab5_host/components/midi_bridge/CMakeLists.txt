idf_component_register(
    SRCS "midi_bridge.c" "photon_usb.c" "photon_usb_parse.c" "usbc_midi.c" "usbc_log.c" "ble_midi_out.c" "ble_midi.c"
    INCLUDE_DIRS "include"
    # NimBLE's private headers for one number, packets the controller still holds. See packets_in_controller().
    PRIV_INCLUDE_DIRS "." "$ENV{IDF_PATH}/components/bt/host/nimble/nimble/nimble/host/src"
    PRIV_REQUIRES tab5_board usb esp_timer esp_system
                  espressif__usb_host_cdc_acm espressif__esp_tinyusb
                  bt nvs_flash espressif__esp_hosted
)

# esp_hosted 1.4.7 starts itself from a static constructor, ahead of app_main: in every app it would claim GPIO8-13 for
# SDMMC beside an unpowered C6, allocate, and start its tasks. That constructor is all its esp_hosted_host_init.c holds,
# and nothing refers to that file, so without whole-archive linking the object is simply not in the image. esp_hosted is
# processed before this file because it is a requirement above, so this setting is the one that stands.
idf_component_set_property(espressif__esp_hosted WHOLE_ARCHIVE FALSE)
# And with a radio failure it would reboot or abort; see ble_hosted_guard.h and __wrap_hosted_sdio_card_init().
idf_component_get_property(hosted_lib espressif__esp_hosted COMPONENT_LIB)
target_compile_options(${hosted_lib} PRIVATE -include "${CMAKE_CURRENT_LIST_DIR}/ble_hosted_guard.h")
target_link_libraries(${hosted_lib} PRIVATE ${COMPONENT_LIB})
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=hosted_sdio_card_init")
