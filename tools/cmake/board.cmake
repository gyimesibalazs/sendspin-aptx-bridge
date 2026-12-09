# Board selection and ESP-IDF pin check, shared by the firmware project and
# the on-device benchmark (test/bench). Include it before project.cmake.
#
#   BOARD_ROOT  directory holding sdkconfig.defaults and sdkconfig.defaults.<board>
#               (the repository root)
#
# The board is chosen by BOARD (wrover | wroom). If BOARD is not given it is
# taken from the build directory name (build-wrover, build-bench-wroom, ...),
# so "idf.py -B build-wroom build" is enough. Each board gets its own sdkconfig
# file (sdkconfig.<board>) next to the project's CMakeLists.txt, so both
# configurations can be built side by side without one overwriting the other.
#
# Building into the default "build" directory without BOARD falls back to
# wrover, with a notice.

set(PINNED_IDF_COMMIT "cdac4ae79ef57e1fdf687468f907ef855bc3ad1e")
set(BOARDS_SUPPORTED wrover wroom)

if(NOT BOARD_ROOT)
    message(FATAL_ERROR "board.cmake: set BOARD_ROOT before including it")
endif()

if(NOT BOARD)
    get_filename_component(_build_dir_name "${CMAKE_BINARY_DIR}" NAME)
    foreach(_b ${BOARDS_SUPPORTED})
        if(_build_dir_name MATCHES "(^|-)${_b}$")
            set(BOARD ${_b})
        endif()
    endforeach()
    if(NOT BOARD)
        set(BOARD wrover)
        message(NOTICE "BOARD not set and not implied by the build directory name; using BOARD=wrover. "
                       "Use 'idf.py -B build-wrover ...' or 'idf.py -B build-wroom ...'.")
    endif()
endif()
set(BOARD "${BOARD}" CACHE STRING "Board configuration: wrover (PSRAM) or wroom (no PSRAM)" FORCE)

if(NOT BOARD IN_LIST BOARDS_SUPPORTED)
    message(FATAL_ERROR "BOARD='${BOARD}' is not one of: ${BOARDS_SUPPORTED}")
endif()

# A build directory holds one board configuration only. Reconfiguring an
# existing directory for the other board would mix the two sdkconfig files.
if(DEFINED CACHE{_BOARD_OF_BUILD_DIR} AND NOT _BOARD_OF_BUILD_DIR STREQUAL BOARD)
    message(FATAL_ERROR "This build directory was configured for BOARD=${_BOARD_OF_BUILD_DIR}; "
                        "use a separate build directory for BOARD=${BOARD}.")
endif()
set(_BOARD_OF_BUILD_DIR "${BOARD}" CACHE INTERNAL "")

set(SDKCONFIG "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.${BOARD}")
if(NOT DEFINED SDKCONFIG_DEFAULTS)
    set(SDKCONFIG_DEFAULTS
        "${BOARD_ROOT}/sdkconfig.defaults"
        "${BOARD_ROOT}/sdkconfig.defaults.${BOARD}")
    # A project other than the firmware (test/bench) adds its own defaults on
    # top; applied last, so they win.
    if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL BOARD_ROOT
       AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.defaults.project")
        list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.defaults.project")
    endif()
endif()
message(STATUS "Board: ${BOARD}; sdkconfig: ${SDKCONFIG}")

# The A2DP vendor codec API exists only on ESP-IDF master, so the project is
# pinned to one master commit. Another commit may change that API or the
# Bluetooth stack behaviour the firmware depends on; warn loudly instead of
# failing, so a deliberate upgrade is still possible.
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
                    "This project is pinned to ESP-IDF ${PINNED_IDF_COMMIT} (see docs/DECISIONS.md).")
elseif(NOT _idf_head STREQUAL PINNED_IDF_COMMIT)
    message(WARNING "\n"
        "*****************************************************************\n"
        " ESP-IDF at $ENV{IDF_PATH} is at commit\n"
        "   ${_idf_head}\n"
        " but this project is pinned to\n"
        "   ${PINNED_IDF_COMMIT}\n"
        " The A2DP vendor codec API is not part of any ESP-IDF release and\n"
        " may differ between master commits. See docs/DECISIONS.md.\n"
        "*****************************************************************")
else()
    message(STATUS "ESP-IDF is at the pinned commit ${PINNED_IDF_COMMIT}")
endif()

# Build only main, esp_psram and what they require, not every component in
# ESP-IDF and components/. esp_psram is listed explicitly: a component that is
# not part of the build has no Kconfig, and the PSRAM settings in the board
# defaults would then be dropped without an error.
if(NOT DEFINED COMPONENTS)
    set(COMPONENTS main esp_psram)
endif()

# Call after project(): stop if the board's key setting did not survive
# configuration (for example a defaults file that was not applied).
function(board_check_config)
    if(BOARD STREQUAL "wrover" AND NOT CONFIG_SPIRAM)
        message(FATAL_ERROR "BOARD=wrover but CONFIG_SPIRAM is off in ${SDKCONFIG}")
    elseif(BOARD STREQUAL "wroom" AND CONFIG_SPIRAM)
        message(FATAL_ERROR "BOARD=wroom but CONFIG_SPIRAM is on in ${SDKCONFIG}")
    endif()
endfunction()
