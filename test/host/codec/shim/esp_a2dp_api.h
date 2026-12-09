/*
 * HOST TEST SHIM, not ESP-IDF.
 *
 * Mirrors the parts of ESP-IDF's
 * components/bt/host/bluedroid/api/include/api/esp_a2dp_api.h that
 * components/codec uses, so the codec logic builds and runs on the host.
 * Struct layouts are copied field for field. The firmware build checks the
 * real header against the same sizes and offsets (_Static_assert in
 * components/codec/codec_priv.h), which also run here against this shim:
 * if ESP-IDF changes a layout the firmware build fails, and this file must
 * be updated to match.
 */

#ifndef HOST_SHIM_ESP_A2DP_API_H
#define HOST_SHIM_ESP_A2DP_API_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

/* The Kconfig the firmware is built with (ESP-IDF default value length). */
#define CONFIG_BT_A2DP_ENABLE                        1
#define CONFIG_BT_A2DP_USE_EXTERNAL_CODEC            1
#define CONFIG_BT_A2DP_CODEC_VENDOR_ENABLED          1
#define CONFIG_BT_A2DP_CODEC_VENDOR_VALUE_LEN_MAX    11

#define ESP_A2D_MCT_SBC         (0)
#define ESP_A2D_MCT_M12         (0x01)
#define ESP_A2D_MCT_M24         (0x02)
#define ESP_A2D_MCT_ATRAC       (0x04)
#define ESP_A2D_MCT_NON_A2DP    (0xff)
typedef uint8_t esp_a2d_mct_t;

#define ESP_A2D_SBC_CIE_SF_16K                  (0x8)
#define ESP_A2D_SBC_CIE_SF_32K                  (0x4)
#define ESP_A2D_SBC_CIE_SF_44K                  (0x2)
#define ESP_A2D_SBC_CIE_SF_48K                  (0x1)

#define ESP_A2D_SBC_CIE_CH_MODE_MONO            (0x8)
#define ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL    (0x4)
#define ESP_A2D_SBC_CIE_CH_MODE_STEREO          (0x2)
#define ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO    (0x1)

#define ESP_A2D_SBC_CIE_BLOCK_LEN_4             (0x8)
#define ESP_A2D_SBC_CIE_BLOCK_LEN_8             (0x4)
#define ESP_A2D_SBC_CIE_BLOCK_LEN_12            (0x2)
#define ESP_A2D_SBC_CIE_BLOCK_LEN_16            (0x1)

#define ESP_A2D_SBC_CIE_NUM_SUBBANDS_4          (0x2)
#define ESP_A2D_SBC_CIE_NUM_SUBBANDS_8          (0x1)

#define ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR          (0x2)
#define ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS     (0x1)

typedef struct {
    uint8_t ch_mode         : 4;
    uint8_t samp_freq       : 4;
    uint8_t alloc_mthd      : 2;
    uint8_t num_subbands    : 2;
    uint8_t block_len       : 4;
    uint8_t min_bitpool;
    uint8_t max_bitpool;
} __attribute__((packed)) esp_a2d_cie_sbc_t;

typedef struct {
    uint8_t     ch_mode         : 4;
    uint8_t     crc             : 1;
    uint8_t     layer           : 3;
    uint8_t     samp_freq       : 6;
    uint8_t     mpf             : 1;
    uint8_t     rfu             : 1;
    uint8_t     bri1            : 7;
    uint8_t     vbr             : 1;
    uint8_t     bri2;
} __attribute__((packed)) esp_a2d_cie_m12_t;

typedef struct {
    uint8_t     drc             : 1;
    uint8_t     obj_type        : 7;
    uint8_t     samp_freq1      : 8;
    uint8_t     ch              : 4;
    uint8_t     samp_freq2      : 4;
    uint8_t     br1             : 7;
    uint8_t     vbr             : 1;
    uint8_t     br2;
    uint8_t     br3;
} __attribute__((packed)) esp_a2d_cie_m24_t;

typedef struct {
    uint8_t     rfu1            : 2;
    uint8_t     ch_mode         : 3;
    uint8_t     version         : 3;
    uint8_t     bri1            : 3;
    uint8_t     vbr             : 1;
    uint8_t     samp_freq       : 2;
    uint8_t     rfu2            : 2;
    uint8_t     bri2;
    uint8_t     bri3;
    uint16_t    max_sul;
    uint8_t     rfu3;
} __attribute__((packed)) esp_a2d_cie_atrac_t;

#define ESP_A2D_CIE_VENDOR_VALUE_LEN_MAX  CONFIG_BT_A2DP_CODEC_VENDOR_VALUE_LEN_MAX

typedef struct {
    uint8_t     vendor_id[4];
    uint8_t     codec_id[2];
    uint8_t     value_len;
    uint8_t     value[ESP_A2D_CIE_VENDOR_VALUE_LEN_MAX];
} __attribute__((packed)) esp_a2d_cie_vendor_t;

typedef struct {
    esp_a2d_mct_t type;
#define ESP_A2D_CIE_LEN_SBC          (4)
#define ESP_A2D_CIE_LEN_M12          (4)
#define ESP_A2D_CIE_LEN_M24          (6)
#define ESP_A2D_CIE_LEN_ATRAC        (7)
#define ESP_A2D_CIE_LEN_VENDOR(n)    (6 + (n))
    union {
        esp_a2d_cie_sbc_t   sbc_info;
        esp_a2d_cie_m12_t   m12_info;
        esp_a2d_cie_m24_t   m24_info;
        esp_a2d_cie_atrac_t atrac_info;
        esp_a2d_cie_vendor_t vendor_info;
    } cie;
} __attribute__((packed)) esp_a2d_mcc_t;

typedef struct {
    bool (*select_cfg)(const esp_a2d_mcc_t *local_caps, const esp_a2d_mcc_t *peer_caps, esp_a2d_mcc_t *cfg);
    bool (*cfg_in_caps)(const esp_a2d_mcc_t *local_caps, const esp_a2d_mcc_t *cfg);
    bool (*no_rtp_hdr)(const esp_a2d_mcc_t *cfg);
} esp_a2d_vendor_codec_ops_t;

#endif /* HOST_SHIM_ESP_A2DP_API_H */
