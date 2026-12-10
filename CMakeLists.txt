# ESP32 aptX bridge firmware (target esp32, a board with PSRAM).
#
# Configuration: sdkconfig.defaults, plus an optional overlay; see
# tools/cmake/board.cmake and tools/README.md:
#   idf.py -B build-wrover build
#   idf.py -B build-spk-wrover -DOVERLAY=spk build
cmake_minimum_required(VERSION 3.22)

set(BOARD_ROOT "${CMAKE_CURRENT_LIST_DIR}")
include("${CMAKE_CURRENT_LIST_DIR}/tools/cmake/board.cmake")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(aptx_bridge)
board_check_config()
