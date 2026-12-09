# Tests for components/freeaptx.
#
# The reference encoder is the stock freeaptxenc, built from a pristine
# upstream checkout at the commit the component vendors. FetchContent clones
# it into the build directory at configure time; nothing of it is committed.
# For an offline build, point FETCHCONTENT_SOURCE_DIR_LIBFREEAPTX_UPSTREAM at
# a local checkout of that commit.

include(FetchContent)

set(LIBFREEAPTX_UPSTREAM_URL "https://github.com/iamthehorker/libfreeaptx.git")
# Must match the commit recorded in components/freeaptx/README.md.
set(LIBFREEAPTX_UPSTREAM_COMMIT "476e2d56b0374c643c50bc37ab5cfee3012e2144")

FetchContent_Declare(libfreeaptx_upstream
    GIT_REPOSITORY "${LIBFREEAPTX_UPSTREAM_URL}"
    GIT_TAG        "${LIBFREEAPTX_UPSTREAM_COMMIT}"
    # Upstream has no CMakeLists.txt; only populate the sources.
    SOURCE_SUBDIR  "no-cmake-project-here")
FetchContent_MakeAvailable(libfreeaptx_upstream)
set(UPSTREAM_DIR "${libfreeaptx_upstream_SOURCE_DIR}")

# Stock encoder utility, built from the untouched upstream sources with the
# upstream Makefile's flags.
add_executable(freeaptxenc_stock
    "${UPSTREAM_DIR}/freeaptxenc.c"
    "${UPSTREAM_DIR}/freeaptx.c")
target_include_directories(freeaptxenc_stock PRIVATE "${UPSTREAM_DIR}")
target_compile_options(freeaptxenc_stock PRIVATE -W -Wall -O3)

add_library(testaudio STATIC testaudio.c)
target_include_directories(testaudio PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(testaudio PUBLIC m)
target_compile_options(testaudio PRIVATE ${HOST_COMPONENT_WARNINGS})

add_library(advaudio STATIC advaudio.c)
target_include_directories(advaudio PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(advaudio PUBLIC m)
target_compile_options(advaudio PRIVATE ${HOST_COMPONENT_WARNINGS})

# The unmodified library once more, with its public symbols renamed to
# ref_*, so a program can run it side by side with the fast encoder.
set(REF_RENAMES)
foreach(sym aptx_major aptx_minor aptx_patch aptx_init aptx_reset aptx_finish
            aptx_encode aptx_encode_finish aptx_decode aptx_decode_sync aptx_decode_sync_finish)
    list(APPEND REF_RENAMES "${sym}=ref_${sym}")
endforeach()
add_library(freeaptx_ref_renamed STATIC "${FREEAPTX_DIR}/libfreeaptx/freeaptx.c")
target_include_directories(freeaptx_ref_renamed PRIVATE "${FREEAPTX_DIR}/libfreeaptx")
target_compile_definitions(freeaptx_ref_renamed PRIVATE ${REF_RENAMES})
target_compile_options(freeaptx_ref_renamed PRIVATE ${HOST_COMPONENT_WARNINGS} -O2)

add_executable(gen_audio gen_audio.c)
target_link_libraries(gen_audio PRIVATE testaudio)

add_executable(gen_adversarial gen_adversarial.c)
target_link_libraries(gen_adversarial PRIVATE advaudio)
target_compile_options(gen_adversarial PRIVATE ${HOST_COMPONENT_WARNINGS})

# aptx16_compare / aptx16_bench for each encoder configuration: the default
# (fast) and the unmodified library (suffix _upstream).
foreach(cfg "" "_upstream")
    add_executable(aptx16_compare${cfg} aptx16_compare.c)
    target_link_libraries(aptx16_compare${cfg} PRIVATE freeaptx_host${cfg})
    target_compile_options(aptx16_compare${cfg} PRIVATE ${HOST_COMPONENT_WARNINGS})

    add_executable(aptx16_bench${cfg} aptx16_bench.c)
    target_link_libraries(aptx16_bench${cfg} PRIVATE freeaptx_host${cfg} testaudio)
    target_compile_options(aptx16_bench${cfg} PRIVATE ${HOST_COMPONENT_WARNINGS})
    target_link_options(aptx16_bench${cfg} PRIVATE -Wl,--gc-sections)
endforeach()

# Stage-level comparison: the fast encoder's and the library's static
# functions, each source included into a wrapper file (unit_fast.c,
# unit_ref.c); the library's public symbols renamed as above.
add_executable(aptx_fast_unit aptx_fast_unit.c unit_fast.c unit_ref.c)
target_include_directories(aptx_fast_unit PRIVATE
    "${FREEAPTX_DIR}/fast" "${FREEAPTX_DIR}/libfreeaptx" "${FREEAPTX_DIR}/include")
set_source_files_properties(unit_ref.c PROPERTIES COMPILE_DEFINITIONS "${REF_RENAMES}")
target_compile_options(aptx_fast_unit PRIVATE ${HOST_COMPONENT_WARNINGS} -O2 -Wno-unused-function)

add_executable(aptx_fast_stream aptx_fast_stream.c)
target_link_libraries(aptx_fast_stream PRIVATE freeaptx_host freeaptx_ref_renamed advaudio)
target_compile_options(aptx_fast_stream PRIVATE ${HOST_COMPONENT_WARNINGS})

# --- Tests ---------------------------------------------------------------------

set(DATA_DIR "${CMAKE_CURRENT_BINARY_DIR}/data")
file(MAKE_DIRECTORY "${DATA_DIR}")

# The vendored library files are byte-identical to the pinned upstream commit.
foreach(f freeaptx.c freeaptx.h COPYING)
    add_test(NAME freeaptx.vendored_matches_upstream.${f}
        COMMAND ${CMAKE_COMMAND} -E compare_files
                "${FIRMWARE_COMPONENTS_DIR}/freeaptx/libfreeaptx/${f}"
                "${UPSTREAM_DIR}/${f}")
endforeach()

add_test(NAME freeaptx.gen_audio
    COMMAND gen_audio "${DATA_DIR}/test.s16le" "${DATA_DIR}/test.s24le")
set_tests_properties(freeaptx.gen_audio PROPERTIES FIXTURES_SETUP freeaptx_audio)

# Adversarial signal: 90 s as 16-bit (and zero-padded 24-bit), 40 s of true
# 24-bit audio.
add_test(NAME freeaptx.gen_adversarial
    COMMAND gen_adversarial 90 40 "${DATA_DIR}/adv.s16le" "${DATA_DIR}/adv.s24le" "${DATA_DIR}/adv_wide.s24le")
set_tests_properties(freeaptx.gen_adversarial PROPERTIES FIXTURES_SETUP freeaptx_adv_audio)

foreach(variant aptx aptxhd)
    if(variant STREQUAL "aptxhd")
        set(hd_arg "--hd")
    else()
        set(hd_arg "")
    endif()

    # Stock freeaptxenc on each 24-bit input file.
    foreach(sig test adv adv_wide)
        if(sig STREQUAL "test")
            set(fixture freeaptx_audio)
            set(ref_name "reference.${variant}")
        else()
            set(fixture freeaptx_adv_audio)
            set(ref_name "reference_${sig}.${variant}")
        endif()
        if(sig STREQUAL "test")
            set(test_name freeaptx.reference_encode.${variant})
        else()
            set(test_name freeaptx.reference_encode_${sig}.${variant})
        endif()
        add_test(NAME ${test_name}
            COMMAND ${CMAKE_COMMAND}
                    -DPROGRAM=$<TARGET_FILE:freeaptxenc_stock>
                    -DARGS=${hd_arg}
                    -DINPUT=${DATA_DIR}/${sig}.s24le
                    -DOUTPUT=${DATA_DIR}/${ref_name}
                    -P "${HOST_TEST_CMAKE_DIR}/run_stdio.cmake")
        set_tests_properties(${test_name} PROPERTIES
            FIXTURES_REQUIRED ${fixture}
            FIXTURES_SETUP freeaptx_reference_${sig}_${variant})
    endforeach()
    # Name kept for the codec tests that depend on it.
    set_tests_properties(freeaptx.reference_encode.${variant} PROPERTIES
        FIXTURES_SETUP "freeaptx_reference_test_${variant};freeaptx_reference_${variant}")

    # aptx16_encode() (default fast encoder, and the unmodified library) on
    # the 16-bit files, in irregular chunks, against the stock encoder.
    foreach(cfg "" "_upstream")
        add_test(NAME freeaptx.aptx16${cfg}_matches_stock.${variant}
            COMMAND aptx16_compare${cfg} ${hd_arg} "${DATA_DIR}/test.s16le" "${DATA_DIR}/reference.${variant}")
        set_tests_properties(freeaptx.aptx16${cfg}_matches_stock.${variant} PROPERTIES
            FIXTURES_REQUIRED "freeaptx_audio;freeaptx_reference_test_${variant}")
    endforeach()

    add_test(NAME freeaptx.fast_matches_stock_adversarial.${variant}
        COMMAND aptx16_compare ${hd_arg} "${DATA_DIR}/adv.s16le" "${DATA_DIR}/reference_adv.${variant}")
    set_tests_properties(freeaptx.fast_matches_stock_adversarial.${variant} PROPERTIES
        FIXTURES_REQUIRED "freeaptx_adv_audio;freeaptx_reference_adv_${variant}")

    # The fast encoder's 24-bit byte API (aptx_encode) on true 24-bit audio.
    add_test(NAME freeaptx.fast_matches_stock_24bit.${variant}
        COMMAND aptx16_compare ${hd_arg} --s24 "${DATA_DIR}/adv_wide.s24le" "${DATA_DIR}/reference_adv_wide.${variant}")
    set_tests_properties(freeaptx.fast_matches_stock_24bit.${variant} PROPERTIES
        FIXTURES_REQUIRED "freeaptx_adv_audio;freeaptx_reference_adv_wide_${variant}")

    # aptx24_encode() (int32 samples holding 24-bit values, the bridge's
    # 24-bit pipe format) on true 24-bit audio, fast encoder and the
    # unmodified library, against the stock encoder.
    foreach(cfg "" "_upstream")
        foreach(sig test adv_wide)
            if(sig STREQUAL "test")
                set(ref_name "reference.${variant}")
            else()
                set(ref_name "reference_${sig}.${variant}")
            endif()
            add_test(NAME freeaptx.aptx24${cfg}_matches_stock_${sig}.${variant}
                COMMAND aptx16_compare${cfg} ${hd_arg} --s32 "${DATA_DIR}/${sig}.s24le" "${DATA_DIR}/${ref_name}")
            if(sig STREQUAL "test")
                set_tests_properties(freeaptx.aptx24${cfg}_matches_stock_${sig}.${variant} PROPERTIES
                    FIXTURES_REQUIRED "freeaptx_audio;freeaptx_reference_test_${variant}")
            else()
                set_tests_properties(freeaptx.aptx24${cfg}_matches_stock_${sig}.${variant} PROPERTIES
                    FIXTURES_REQUIRED "freeaptx_adv_audio;freeaptx_reference_${sig}_${variant}")
            endif()
        endforeach()
    endforeach()

    # Five minutes of one continuous stream, fast encoder and libfreeaptx side by side.
    add_test(NAME freeaptx.fast_matches_upstream_stream.${variant}
        COMMAND aptx_fast_stream ${hd_arg} 300)
endforeach()

add_test(NAME freeaptx.fast_stages_match_upstream COMMAND aptx_fast_unit 2000000)

# An encoder-only program linked with --gc-sections contains no decoder
# (unmodified library; the fast encoder has no decoder at all).
add_test(NAME freeaptx.decoder_dropped_by_gc_sections
    COMMAND ${CMAKE_COMMAND}
            -DNM=${CMAKE_NM}
            -DBINARY=$<TARGET_FILE:aptx16_bench_upstream>
            -DPRESENT=aptx_encode,aptx16_encode
            -DABSENT=aptx_decode,aptx_decode_sync,aptx_decode_sync_finish
            -P "${HOST_TEST_CMAKE_DIR}/check_symbols.cmake")
add_test(NAME freeaptx.fast_has_no_decoder
    COMMAND ${CMAKE_COMMAND}
            -DNM=${CMAKE_NM}
            -DBINARY=$<TARGET_FILE:aptx16_bench>
            -DPRESENT=aptx_fast_encode16,aptx16_encode
            -DABSENT=aptx_decode,aptx_decode_sync,aptx_decode_sync_finish,aptx_encode
            -P "${HOST_TEST_CMAKE_DIR}/check_symbols.cmake")

add_test(NAME freeaptx.bench COMMAND aptx16_bench 1.0)
add_test(NAME freeaptx.bench_upstream COMMAND aptx16_bench_upstream 1.0)
set_tests_properties(freeaptx.bench freeaptx.bench_upstream PROPERTIES LABELS bench)
