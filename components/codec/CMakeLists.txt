# A2DP source encoders (aptX, aptX HD, SBC) behind one interface; see include/codec.h.
# aptX HD is optional (Kconfig CODEC_APTX_HD, default on).
# Needs CONFIG_BT_A2DP_USE_EXTERNAL_CODEC and CONFIG_BT_A2DP_CODEC_VENDOR_ENABLED.
# esp_audio_codec comes from the component manager (idf_component.yml).

idf_component_register(
    SRCS
        "codec.c"
        "codec_aptx.c"
        "codec_sbc.c"
        "codec_sbc_esp.c"
    INCLUDE_DIRS
        "include"
    REQUIRES
        bt
    PRIV_REQUIRES
        freeaptx
        esp_audio_codec
    LDFRAGMENTS
        "linker.lf")
