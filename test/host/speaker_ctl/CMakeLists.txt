# Tests for components/speaker_ctl: the protocol part (spk_proto.c), which
# has no ESP-IDF dependencies. The RFCOMM transport and the console command
# are target-only.

add_executable(test_spk_proto test_spk_proto.c)
target_link_libraries(test_spk_proto PRIVATE speaker_ctl_host)
target_compile_options(test_spk_proto PRIVATE -Wall -Wextra -Werror)

foreach(t build_requests refuses_writes parse_device_info short_payload checksum
          truncated bad_header unknown_frame rx_split_and_joined
          rx_bad_csum_and_overflow eq_helpers hex)
    add_test(NAME speaker_ctl.${t} COMMAND test_spk_proto ${t})
endforeach()
