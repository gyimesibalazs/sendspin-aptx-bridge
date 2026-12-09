# Bluetooth A2DP source (aptX / SBC), AVRCP and connection manager; see
# include/bt_source.h.

idf_component_register(
    SRCS
        "bt_source.c"
        "bt_stream.c"
        "bt_source_nvs.c"
        "bt_logtap.c"
        "bt_link.c"
    INCLUDE_DIRS
        "include"
    REQUIRES
        audio_pipe
        bt
    PRIV_REQUIRES
        esp_coex
        codec
        nvs_flash
        esp_timer
        freertos
        log
        heap)

# Master role on the audio link. Bluedroid's role table (bta_dm_cfg.c) only
# prefers the master role for A2DP when several links exist; with one
# speaker the speaker decides, and many speakers make themselves master.
# Then the speaker schedules the piconet and the AFH channel map without
# knowing when Wi-Fi/Bluetooth coexistence has taken this device's radio
# away: its polls and packets in those moments are lost, every loss costs
# a retransmission, and the audio link loses the air time it needs (the
# stack's transmit queue overflows and audio packets are dropped). As
# master, the controller schedules the link around the coexistence slices.
# "Master only" makes the stack request the role switch itself, in its own
# task, when the link opens and at each stream start; bt_link.c retries a
# few times when the link still stays slave.
idf_component_get_property(bt_lib bt COMPONENT_LIB)
target_compile_definitions(${bt_lib} PRIVATE BTA_AV_ROLE=BTA_MASTER_ROLE_ONLY)
