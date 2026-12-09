# Tests for components/codec (logic only; see the codec_host library in the
# top-level file). The aptX stream test reuses the test signal and the stock
# freeaptxenc reference produced by the freeaptx group.

set(CODEC_TEST_WARNINGS -Wall -Wextra -Werror)
set(FREEAPTX_DATA_DIR "${CMAKE_BINARY_DIR}/freeaptx/data")

# The SBC library stub, once per codec_host configuration.
foreach(cfg "" "_nohd")
    add_library(sbc_lib_stub${cfg} STATIC sbc_lib_stub.c)
    target_link_libraries(sbc_lib_stub${cfg} PUBLIC codec_host${cfg})
    target_compile_options(sbc_lib_stub${cfg} PRIVATE ${CODEC_TEST_WARNINGS})
endforeach()

foreach(t vendor plan sbc aptx_stream)
    add_executable(test_codec_${t} test_codec_${t}.c)
    target_link_libraries(test_codec_${t} PRIVATE codec_host sbc_lib_stub)
    target_compile_options(test_codec_${t} PRIVATE ${CODEC_TEST_WARNINGS})
endforeach()
target_link_libraries(test_codec_aptx_stream PRIVATE audio_pipe_host)

# The same vendor and plan tests against the build without aptX HD: HD is
# refused like any unknown vendor codec, aptX and SBC behave as with it.
foreach(t vendor plan)
    add_executable(test_codec_${t}_nohd test_codec_${t}.c)
    target_link_libraries(test_codec_${t}_nohd PRIVATE codec_host_nohd sbc_lib_stub_nohd)
    target_compile_options(test_codec_${t}_nohd PRIVATE ${CODEC_TEST_WARNINGS})
endforeach()

add_test(NAME codec.vendor_ops COMMAND test_codec_vendor)
add_test(NAME codec.vendor_ops_nohd COMMAND test_codec_vendor_nohd)
add_test(NAME codec.packet_plan COMMAND test_codec_plan)
add_test(NAME codec.packet_plan_nohd COMMAND test_codec_plan_nohd)
add_test(NAME codec.sbc COMMAND test_codec_sbc)

# Payload limits: typical L2CAP MTUs, the reference packet size and just
# below it, and a small one that forces short packets.
add_test(NAME codec.aptx_matches_stock
    COMMAND test_codec_aptx_stream
            "${FREEAPTX_DATA_DIR}/test.s16le" "${FREEAPTX_DATA_DIR}/reference.aptx"
            1005 895 672 668 339)
set_tests_properties(codec.aptx_matches_stock PROPERTIES
    FIXTURES_REQUIRED "freeaptx_audio;freeaptx_reference_aptx")

# aptX HD: payload limits as above seen through the RTP-header case
# (audio_mtu + 1), the reference packet size and just below it, and a small one.
add_test(NAME codec.aptx_hd_matches_stock
    COMMAND test_codec_aptx_stream --hd
            "${FREEAPTX_DATA_DIR}/test.s16le" "${FREEAPTX_DATA_DIR}/reference.aptxhd"
            993 883 660 659 341)
set_tests_properties(codec.aptx_hd_matches_stock PROPERTIES
    FIXTURES_REQUIRED "freeaptx_audio;freeaptx_reference_aptxhd")
