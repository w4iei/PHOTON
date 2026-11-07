# Read before registering: the components this image is built from.
idf_build_get_property(build_components BUILD_COMPONENTS)
idf_component_register(SRCS "shell.c" "shell_power.c" INCLUDE_DIRS "include" REQUIRES lvgl app_core tab5_board)
# No launcher to go home to, as in the PHOTON Host only image: the Home button powers off instead.
if(NOT app_launcher IN_LIST build_components)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE SHELL_HOME_POWERS_OFF=1)
endif()
