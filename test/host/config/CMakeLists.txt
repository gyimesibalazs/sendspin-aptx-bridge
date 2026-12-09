# Tests for components/config: value parsing and formatting, and the
# settings store on an in-memory replacement for NVS (config_host in the
# top-level file). The console and Wi-Fi parts are target-only.

add_executable(test_config test_config.c)
target_link_libraries(test_config PRIVATE config_host)
target_compile_options(test_config PRIVATE -Wall -Wextra -Werror)

foreach(t bdaddr codec transport_values uint wifi_values names hostname quote
          defaults persist invalid_stored set_by_key secrets notify
          unchanged_no_write write_failure open_failure speaker factory_reset
          sendspin_settings bt_link_settings ring_default_board audio_format)
    add_test(NAME config.${t} COMMAND test_config ${t})
endforeach()
