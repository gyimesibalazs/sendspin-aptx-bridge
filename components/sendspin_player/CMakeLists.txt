# Sendspin player on sendspin-cpp, behind the C façade in
# include/sendspin_player.h; see README.md. The library and mDNS come from
# the component registry (idf_component.yml); the library's roles are chosen
# in sdkconfig (SENDSPIN_ENABLE_*).

idf_component_register(
    SRCS
        "sendspin_player.cpp"
    INCLUDE_DIRS
        "include"
    REQUIRES
        audio_pipe
        bt_source
    PRIV_REQUIRES
        config
        esp_netif
        esp_timer
        heap
        log
        nvs_flash
        freertos)

# sendspin-cpp 0.10.0 initialises esp_http_server's httpd_uri_t field by
# field; the ESP-IDF this project is pinned to has a newer last member
# (ws_control_handler) that it leaves out. Left out means zero, which keeps
# the previous behaviour, but -Wextra turns the omission into an error.
idf_component_get_property(sendspin_lib sendspin__sendspin-cpp COMPONENT_LIB)
target_compile_options(${sendspin_lib} PRIVATE -Wno-error=missing-field-initializers)
