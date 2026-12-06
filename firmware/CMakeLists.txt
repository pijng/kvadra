# Waveshare ESP32-S3-Touch-AMOLED-2.16 firmware.
cmake_minimum_required(VERSION 3.16)

# Firmware version (shown in System, used by OTA to compare images)
set(PROJECT_VER "0.6.6")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Build only the components reachable from main.
idf_build_set_property(MINIMAL_BUILD ON)
project(amoled216)
