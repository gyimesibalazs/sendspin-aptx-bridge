# Speaker control channel (read-only proof of concept); see
# include/speaker_ctl.h and docs/SPEAKER_PROTOCOL.md. spk_proto.c is also
# built by the host tests (test/host/speaker_ctl).
#
# Sources are compiled only with CONFIG_SPEAKER_CTL. Requirements are listed
# unconditionally: ESP-IDF resolves them before the configuration is known.
# Without the option the component contributes nothing to the image.

set(srcs)
if(CONFIG_SPEAKER_CTL)
    list(APPEND srcs "spk_proto.c" "speaker_ctl.c")
endif()

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "include"
    PRIV_REQUIRES
        bt
        bt_source
        config
        esp_timer
        freertos
        heap
        log)
