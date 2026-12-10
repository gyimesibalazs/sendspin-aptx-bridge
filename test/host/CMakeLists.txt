# Host-side tests for the firmware components. Plain CMake, system compiler,
# no ESP-IDF. Each group of tests lives in its own subdirectory; add new
# groups with add_subdirectory() below and, if they need a firmware
# component, a host library for it in the "Host builds of firmware
# components" section.

cmake_minimum_required(VERSION 3.16)
project(esp32_aptx_bridge_host_tests C)

enable_testing()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

get_filename_component(FIRMWARE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(FIRMWARE_COMPONENTS_DIR "${FIRMWARE_ROOT}/components")

# Warning set close to what ESP-IDF applies to components, so code that
# builds cleanly here does not break the firmware build on warnings.
set(HOST_COMPONENT_WARNINGS
    -Wall -Wextra -Werror
    -Wno-unused-parameter -Wno-sign-compare)

# Helper scripts shared by all test groups.
set(HOST_TEST_CMAKE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# --- Host builds of firmware components --------------------------------------

# components/freeaptx, in both encoder configurations of the ESP-IDF
# component; section flags match ESP-IDF so --gc-sections behaves the same
# way in host links.
#   freeaptx_host           the default: fast/aptx_enc_fast.c + aptx16.c
#   freeaptx_host_upstream  the unmodified libfreeaptx + aptx16.c
set(FREEAPTX_DIR "${FIRMWARE_COMPONENTS_DIR}/freeaptx")
add_library(freeaptx_host STATIC
    "${FREEAPTX_DIR}/fast/aptx_enc_fast.c"
    "${FREEAPTX_DIR}/aptx16.c")
target_compile_definitions(freeaptx_host PRIVATE APTX16_FAST_ENCODER=1)
target_include_directories(freeaptx_host
    PUBLIC "${FREEAPTX_DIR}/include" "${FREEAPTX_DIR}/libfreeaptx"
    PRIVATE "${FREEAPTX_DIR}/fast")

add_library(freeaptx_host_upstream STATIC
    "${FREEAPTX_DIR}/libfreeaptx/freeaptx.c"
    "${FREEAPTX_DIR}/aptx16.c")
target_include_directories(freeaptx_host_upstream PUBLIC
    "${FREEAPTX_DIR}/include" "${FREEAPTX_DIR}/libfreeaptx")

foreach(lib freeaptx_host freeaptx_host_upstream)
    target_compile_options(${lib} PRIVATE
        ${HOST_COMPONENT_WARNINGS} -ffunction-sections -fdata-sections -O2)
endforeach()

# components/codec: the codec logic. esp_a2dp_api.h and esp_err.h come from
# a test shim (codec/shim); the SBC encoder library binding
# (codec_sbc_esp.c) is target-only, the tests link a stub instead
# (codec/sbc_lib_stub.c). Built with all of -Wall -Wextra.
#   codec_host       with aptX HD (Kconfig CODEC_APTX_HD=y, the default)
#   codec_host_nohd  without it (CODEC_APTX_HD=n)
foreach(lib codec_host codec_host_nohd)
    add_library(${lib} STATIC
        "${FIRMWARE_COMPONENTS_DIR}/codec/codec.c"
        "${FIRMWARE_COMPONENTS_DIR}/codec/codec_aptx.c"
        "${FIRMWARE_COMPONENTS_DIR}/codec/codec_sbc.c")
    target_include_directories(${lib} PUBLIC
        "${FIRMWARE_COMPONENTS_DIR}/codec/include"
        "${FIRMWARE_COMPONENTS_DIR}/codec"
        "${CMAKE_CURRENT_SOURCE_DIR}/codec/shim")
    target_link_libraries(${lib} PUBLIC freeaptx_host)
    target_compile_options(${lib} PRIVATE -Wall -Wextra -Werror)
endforeach()
target_compile_definitions(codec_host PUBLIC CONFIG_CODEC_APTX_HD=1)

# components/audio_pipe with its POSIX platform layer.
find_package(Threads REQUIRED)
add_library(audio_pipe_host STATIC
    "${FIRMWARE_COMPONENTS_DIR}/audio_pipe/audio_pipe.c"
    "${FIRMWARE_COMPONENTS_DIR}/audio_pipe/port/audio_pipe_port_posix.c")
target_include_directories(audio_pipe_host
    PUBLIC "${FIRMWARE_COMPONENTS_DIR}/audio_pipe/include"
    PRIVATE "${FIRMWARE_COMPONENTS_DIR}/audio_pipe/port")
target_link_libraries(audio_pipe_host PUBLIC Threads::Threads)
target_compile_options(audio_pipe_host PRIVATE -Wall -Wextra -Werror)

# components/config: value parsing and the settings store. The NVS/FreeRTOS
# port (cfg_port_esp.c), the console and Wi-Fi are target-only; the tests
# link an in-memory port (config/fake_port.c) and an esp_err.h shim
# (config/shim). CFG_HOST_TEST enables the store's reset hook for the tests.
add_library(config_host STATIC
    "${FIRMWARE_COMPONENTS_DIR}/config/cfg_values.c"
    "${FIRMWARE_COMPONENTS_DIR}/config/cfg_settings.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/config/fake_port.c")
target_include_directories(config_host PUBLIC
    "${FIRMWARE_COMPONENTS_DIR}/config/include"
    "${FIRMWARE_COMPONENTS_DIR}/config"
    "${CMAKE_CURRENT_SOURCE_DIR}/config"
    "${CMAKE_CURRENT_SOURCE_DIR}/config/shim")
target_compile_definitions(config_host PUBLIC CFG_HOST_TEST)
target_compile_options(config_host PRIVATE -Wall -Wextra -Werror)

# components/speaker_ctl: the protocol part only (frame building, parsing,
# decoding); the RFCOMM transport is target-only.
add_library(speaker_ctl_host STATIC
    "${FIRMWARE_COMPONENTS_DIR}/speaker_ctl/spk_proto.c")
target_include_directories(speaker_ctl_host PUBLIC
    "${FIRMWARE_COMPONENTS_DIR}/speaker_ctl/include")
target_compile_options(speaker_ctl_host PRIVATE -Wall -Wextra -Werror)

# --- Test groups --------------------------------------------------------------

add_subdirectory(freeaptx)
add_subdirectory(codec)
add_subdirectory(audio_pipe)
add_subdirectory(config)
add_subdirectory(speaker_ctl)
