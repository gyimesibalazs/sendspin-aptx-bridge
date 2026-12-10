# Configuration and ESP-IDF pin check, shared by the firmware project and
# the on-device benchmark (test/bench). Include it before project.cmake.
#
#   BOARD_ROOT  directory holding sdkconfig.defaults and tools/ci/idf-version
#               (the repository root)
#
# There is one board configuration: an ESP32 with PSRAM (WROVER class),
# described by sdkconfig.defaults. Boards without PSRAM are not supported.
# Each build directory keeps its own sdkconfig, so several builds (firmware,
# overlays, benchmark variants) can live side by side without one
# overwriting the configuration of another:
#   idf.py -B build-wrover build
#   idf.py -B build-spk-wrover -DOVERLAY=spk build

if(NOT BOARD_ROOT)
    message(FATAL_ERROR "board.cmake: set BOARD_ROOT before including it")
endif()

# BOARD used to choose between a PSRAM and a no-PSRAM configuration. Only
# the PSRAM one is left; stop on an old command line instead of silently
# building something other than what was asked for.
if(DEFINED BOARD AND NOT BOARD STREQUAL "wrover")
    message(FATAL_ERROR "BOARD='${BOARD}' is not supported: the firmware requires an ESP32 with PSRAM "
                        "(WROVER class). Leave BOARD unset.")
endif()

# Optional configuration overlay: -DOVERLAY=<name> applies
# tools/sdkconfig.overlay.<name> after sdkconfig.defaults (e.g. "spk" turns
# on the speaker control channel). The overlay is fixed for a build
# directory, since its sdkconfig was seeded with it.
if(OVERLAY)
    set(_overlay_file "${BOARD_ROOT}/tools/sdkconfig.overlay.${OVERLAY}")
    if(NOT EXISTS "${_overlay_file}")
        message(FATAL_ERROR "OVERLAY='${OVERLAY}': ${_overlay_file} does not exist")
    endif()
endif()
if(DEFINED CACHE{_OVERLAY_OF_BUILD_DIR} AND NOT "${_OVERLAY_OF_BUILD_DIR}" STREQUAL "${OVERLAY}")
    message(FATAL_ERROR "This build directory was configured with OVERLAY='${_OVERLAY_OF_BUILD_DIR}'; "
                        "use a separate build directory for OVERLAY='${OVERLAY}'.")
endif()
set(_OVERLAY_OF_BUILD_DIR "${OVERLAY}" CACHE INTERNAL "")

set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig")
if(NOT DEFINED SDKCONFIG_DEFAULTS)
    set(SDKCONFIG_DEFAULTS "${BOARD_ROOT}/sdkconfig.defaults")
    # A project other than the firmware (test/bench) adds its own defaults on
    # top; applied after the repository's, so they win.
    if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL BOARD_ROOT
       AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.defaults.project")
        list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.defaults.project")
    endif()
    if(OVERLAY)
        list(APPEND SDKCONFIG_DEFAULTS "${_overlay_file}")
    endif()
endif()
message(STATUS "Overlay: ${OVERLAY}; sdkconfig: ${SDKCONFIG}")

# The A2DP vendor codec API exists only on ESP-IDF master, so the project is
# pinned to one master commit, recorded in tools/ci/idf-version (the CI build
# installs exactly that commit). Another commit may change that API or the
# Bluetooth stack behaviour the firmware depends on; warn loudly instead of
# failing, so a deliberate upgrade is still possible.
file(STRINGS "${BOARD_ROOT}/tools/ci/idf-version" PINNED_IDF_COMMIT LIMIT_COUNT 1 REGEX "^[0-9a-f]+$")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${BOARD_ROOT}/tools/ci/idf-version")
string(LENGTH "${PINNED_IDF_COMMIT}" _pin_len)
if(NOT _pin_len EQUAL 40)
    message(FATAL_ERROR "tools/ci/idf-version must hold one full ESP-IDF commit hash")
endif()
find_package(Git QUIET)
set(_idf_head "")
if(GIT_FOUND AND EXISTS "$ENV{IDF_PATH}")
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "$ENV{IDF_PATH}" rev-parse HEAD
                    OUTPUT_VARIABLE _idf_head OUTPUT_STRIP_TRAILING_WHITESPACE
                    ERROR_QUIET RESULT_VARIABLE _git_rc)
    if(NOT _git_rc EQUAL 0)
        set(_idf_head "")
    endif()
endif()
if(_idf_head STREQUAL "")
    message(WARNING "Cannot determine the ESP-IDF commit at '$ENV{IDF_PATH}'. "
                    "This project is pinned to ESP-IDF ${PINNED_IDF_COMMIT} (tools/ci/idf-version).")
elseif(NOT _idf_head STREQUAL PINNED_IDF_COMMIT)
    message(WARNING "\n"
        "*****************************************************************\n"
        " ESP-IDF at $ENV{IDF_PATH} is at commit\n"
        "   ${_idf_head}\n"
        " but this project is pinned to\n"
        "   ${PINNED_IDF_COMMIT}\n"
        " (tools/ci/idf-version). The A2DP vendor codec API is not part of\n"
        " any ESP-IDF release and may differ between master commits.\n"
        " See docs/DECISIONS.md.\n"
        "*****************************************************************")
else()
    message(STATUS "ESP-IDF is at the pinned commit ${PINNED_IDF_COMMIT}")
endif()

# Build only main, esp_psram and what they require, not every component in
# ESP-IDF and components/. esp_psram is listed explicitly: a component that is
# not part of the build has no Kconfig, and the PSRAM settings in the
# defaults would then be dropped without an error.
if(NOT DEFINED COMPONENTS)
    set(COMPONENTS main esp_psram)
endif()

# Call after project(): stop if PSRAM support did not survive configuration
# (for example a defaults file that was not applied, or an sdkconfig edited
# by hand). The firmware does not fit in internal RAM alone.
function(board_check_config)
    if(NOT CONFIG_SPIRAM)
        message(FATAL_ERROR "CONFIG_SPIRAM is off in ${SDKCONFIG}; this firmware requires PSRAM")
    endif()
    if(CONFIG_SPIRAM_IGNORE_NOTFOUND)
        message(FATAL_ERROR "CONFIG_SPIRAM_IGNORE_NOTFOUND is on in ${SDKCONFIG}; a board without "
                            "working PSRAM must stop at boot, not run on without it")
    endif()
endfunction()
