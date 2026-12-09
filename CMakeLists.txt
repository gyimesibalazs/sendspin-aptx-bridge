# ESP32 aptX bridge firmware (target esp32).
#
# Board configuration: build directory name or -DBOARD selects the sdkconfig
# defaults, see tools/cmake/board.cmake and tools/README.md:
#   idf.py -B build-wrover build      (WROVER, PSRAM used)
#   idf.py -B build-wroom  build      (WROOM, no PSRAM)
cmake_minimum_required(VERSION 3.22)

set(BOARD_ROOT "${CMAKE_CURRENT_LIST_DIR}")
include("${CMAKE_CURRENT_LIST_DIR}/tools/cmake/board.cmake")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(aptx_bridge)
board_check_config()
