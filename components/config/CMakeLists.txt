# Settings store (NVS), serial console and Wi-Fi station bring-up; see the
# headers in include/ and README.md. cfg_values.c and cfg_settings.c are
# also built by the host tests (test/host/config) against an in-memory
# replacement for cfg_port_esp.c.

idf_component_register(
    SRCS
        "cfg_values.c"
        "cfg_settings.c"
        "cfg_port_esp.c"
        "cfg_console.c"
        "cfg_wifi.c"
    INCLUDE_DIRS
        "include"
    REQUIRES
        console
    PRIV_REQUIRES
        esp_wifi
        nvs_flash
        esp_netif
        esp_event
        esp_timer
        esp_hw_support
        heap
        log)
