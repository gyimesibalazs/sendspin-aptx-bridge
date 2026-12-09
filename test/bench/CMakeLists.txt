# On-device aptX encoder benchmark (gate G1). Uses the firmware's freeaptx
# component and the same board configurations as the firmware:
#   idf.py -B build-wrover build          idf.py -B build-wroom build
#
# Variants (cache variables, set at first configure of a build directory):
#   -DFREEAPTX_ENCODER=upstream   unmodified libfreeaptx instead of the default
#                                 fast encoder (read by components/freeaptx)
#   -DBENCH_OPT=-O2        compile freeaptx with this flag (list) instead of its own -O3
#   -DBENCH_IRAM=ON        place the freeaptx code in IRAM (tables stay in flash)
#   -DBENCH_PROFILE=ON     fast encoder only: count CPU cycles per encoder stage
#                          and print a PROFILE line per phase (the counting
#                          adds a little overhead of its own)
# Give each variant its own build directory ending in the board name, for
# example: idf.py -B build-O2-wrover -DBENCH_OPT=-O2 build
cmake_minimum_required(VERSION 3.22)

set(BOARD_ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")
include("${BOARD_ROOT}/tools/cmake/board.cmake")

set(BENCH_OPT "" CACHE STRING "Optimisation flag for freeaptx in the benchmark (empty: component default)")
option(BENCH_IRAM "Place freeaptx code in IRAM" OFF)
option(BENCH_PROFILE "Per-stage cycle counts in the fast encoder" OFF)
set(FREEAPTX_ENCODER "fast" CACHE STRING "aptX encoder: fast or upstream")
if(BENCH_PROFILE AND NOT FREEAPTX_ENCODER STREQUAL "fast")
    message(FATAL_ERROR "BENCH_PROFILE needs FREEAPTX_ENCODER=fast")
endif()

set(EXTRA_COMPONENT_DIRS "${BOARD_ROOT}/components/freeaptx")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(aptx_bench)
board_check_config()

idf_component_get_property(freeaptx_lib freeaptx COMPONENT_LIB)
if(BENCH_OPT)
    # Appended after the component's own -O3; GCC uses the last -O option.
    target_compile_options(${freeaptx_lib} PRIVATE ${BENCH_OPT})
endif()
if(BENCH_PROFILE)
    target_compile_definitions(${freeaptx_lib} PRIVATE APTX_FAST_PROFILE)
endif()
