# aptX encoder for the firmware: the project's 16-bit input wrapper (aptx16)
# on top of one of two encoder implementations with the same bitstream:
#
#   fast      fast/aptx_enc_fast.c, an encoder-only derivative of libfreeaptx
#             restructured for 32-bit cores (default)
#   upstream  libfreeaptx/freeaptx.c, vendored unmodified (LGPL-2.1+)
#
# Selected by Kconfig (FREEAPTX_ENCODER_FAST / FREEAPTX_ENCODER_UPSTREAM). The
# cache variable FREEAPTX_ENCODER=fast|upstream, if set, overrides Kconfig;
# the benchmark app uses it to build both variants from one sdkconfig.
#
# Only the encoder is used by the firmware. With the upstream library the
# decoder functions are left unreferenced and the linker drops them, because
# ESP-IDF compiles with -ffunction-sections/-fdata-sections and links with
# --gc-sections; the fast implementation does not contain a decoder.

set(freeaptx_impl fast)
if(CONFIG_FREEAPTX_ENCODER_UPSTREAM)
    set(freeaptx_impl upstream)
endif()
if(FREEAPTX_ENCODER)
    set(freeaptx_impl "${FREEAPTX_ENCODER}")
endif()

if(freeaptx_impl STREQUAL "fast")
    set(freeaptx_srcs "fast/aptx_enc_fast.c" "aptx16.c")
elseif(freeaptx_impl STREQUAL "upstream")
    set(freeaptx_srcs "libfreeaptx/freeaptx.c" "aptx16.c")
else()
    message(FATAL_ERROR "FREEAPTX_ENCODER='${freeaptx_impl}' is not one of: fast upstream")
endif()

idf_component_register(
    SRCS ${freeaptx_srcs}
    INCLUDE_DIRS
        "include"
        "libfreeaptx"
    PRIV_INCLUDE_DIRS
        "fast")

if(freeaptx_impl STREQUAL "fast")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE APTX16_FAST_ENCODER=1)
    # The encoder's stages are inlined into one function per variant. GCC's
    # scheduling before register allocation hoists the loads of many filter
    # taps ahead of their use and spills them to the stack, a store and a
    # reload per tap, so it is switched off. Register renaming lets the
    # scheduling after allocation separate loads and multiplies from the
    # instructions that use their results, which otherwise stall.
    set_source_files_properties("fast/aptx_enc_fast.c" PROPERTIES COMPILE_OPTIONS
        "-fno-schedule-insns;-frename-registers")
endif()

# The encoder is the per-sample hot path and is compute-bound on the ESP32.
# Build it at -O3 whatever the project level is (size, debug or -O2). Target
# options come after the build-wide ones on the compiler command line, so
# this -O3 wins.
target_compile_options(${COMPONENT_LIB} PRIVATE -O3)
