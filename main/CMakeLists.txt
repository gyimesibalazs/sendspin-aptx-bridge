# Application, chosen at configure time (default: bridge):
#   idf.py -B build-wrover build                 Sendspin to Bluetooth bridge
#   idf.py -B build-wrover -DAPP=poc build       A2DP proof of concept (test signal)
# APP is a cache variable: it stays until set again in the same build
# directory. ESP-IDF collects component requirements before it reads the
# cache, so both applications declare the same requirements; only the
# sources differ.
if(NOT APP)
    set(APP bridge)
endif()
if(APP STREQUAL "bridge")
    set(app_srcs "app/app_main_bridge.c" "app/app_log.c" "mem_report.c")
elseif(APP STREQUAL "poc")
    set(app_srcs "main.c" "boot_wifi.c" "mem_report.c" "poc_gen.c" "poc_logtap.c")
else()
    message(FATAL_ERROR "APP='${APP}' is not one of: bridge poc")
endif()

idf_component_register(
    SRCS
        ${app_srcs}
    INCLUDE_DIRS "."
    PRIV_REQUIRES
        bt_source
        bt
        codec
        esp_coex
        audio_pipe
        config
        sendspin_player
        speaker_ctl
        nvs_flash
        esp_wifi
        esp_netif
        esp_event
        esp_timer
        esp_psram
        esp_driver_uart
        esp_ringbuf
        freertos
        log
        spi_flash)
