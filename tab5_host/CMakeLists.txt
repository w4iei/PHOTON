cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Keep the image to what the apps ask for; ESP-IDF otherwise builds every component.
set(COMPONENTS main)
project(photon_tab5)
