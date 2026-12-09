/*
 * Internals of the codec component, shared by its sources and the host tests.
 */

#ifndef CODEC_PRIV_H
#define CODEC_PRIV_H

#include <stddef.h>
#include <stdint.h>

#include "codec.h"

#ifndef CONFIG_BT_A2DP_CODEC_VENDOR_ENABLED
#error "components/codec needs CONFIG_BT_A2DP_CODEC_VENDOR_ENABLED (and CONFIG_BT_A2DP_USE_EXTERNAL_CODEC)"
#endif

/*
 * Layout of the esp_a2dp_api.h types this component relies on. The host
 * tests compile against a shim copy of these types; the same assertions in
 * the firmware build catch a layout change in ESP-IDF that the shim would
 * not follow.
 */
_Static_assert(sizeof(esp_a2d_mct_t) == 1, "esp_a2d_mct_t");
_Static_assert(sizeof(esp_a2d_cie_sbc_t) == 4, "esp_a2d_cie_sbc_t");
_Static_assert(offsetof(esp_a2d_cie_sbc_t, min_bitpool) == 2, "esp_a2d_cie_sbc_t.min_bitpool");
_Static_assert(offsetof(esp_a2d_cie_sbc_t, max_bitpool) == 3, "esp_a2d_cie_sbc_t.max_bitpool");
_Static_assert(offsetof(esp_a2d_cie_vendor_t, vendor_id) == 0, "esp_a2d_cie_vendor_t.vendor_id");
_Static_assert(offsetof(esp_a2d_cie_vendor_t, codec_id) == 4, "esp_a2d_cie_vendor_t.codec_id");
_Static_assert(offsetof(esp_a2d_cie_vendor_t, value_len) == 6, "esp_a2d_cie_vendor_t.value_len");
_Static_assert(offsetof(esp_a2d_cie_vendor_t, value) == 7, "esp_a2d_cie_vendor_t.value");
_Static_assert(sizeof(esp_a2d_cie_vendor_t) == 7 + CONFIG_BT_A2DP_CODEC_VENDOR_VALUE_LEN_MAX,
               "esp_a2d_cie_vendor_t size");
_Static_assert(offsetof(esp_a2d_mcc_t, cie) == 1, "esp_a2d_mcc_t.cie");
_Static_assert(sizeof(esp_a2d_mcc_t) == 1 + sizeof(esp_a2d_cie_vendor_t), "esp_a2d_mcc_t size");
_Static_assert(ESP_A2D_MCT_SBC == 0 && ESP_A2D_MCT_NON_A2DP == 0xff, "codec type values");
_Static_assert(ESP_A2D_SBC_CIE_SF_44K == 0x2 && ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO == 0x1 &&
               ESP_A2D_SBC_CIE_BLOCK_LEN_16 == 0x1 && ESP_A2D_SBC_CIE_NUM_SUBBANDS_8 == 0x1 &&
               ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS == 0x1, "SBC CIE bit values");

/* --- aptX ------------------------------------------------------------------ */

/* Vendor and codec ID as octets of the codec information element (LSB first). */
#define CODEC_APTX_VENDOR_ID      { 0x4F, 0x00, 0x00, 0x00 }
#define CODEC_APTX_CODEC_ID       { 0x01, 0x00 }
#define CODEC_APTX_VALUE_LEN      1

/* Value octet: high nibble sampling frequency, low nibble channel mode. */
#define CODEC_APTX_SF_MASK        0xF0
#define CODEC_APTX_SF_16000       0x80
#define CODEC_APTX_SF_32000       0x40
#define CODEC_APTX_SF_44100       0x20
#define CODEC_APTX_SF_48000       0x10
#define CODEC_APTX_CH_MASK        0x0F
#define CODEC_APTX_CH_MONO        0x01
#define CODEC_APTX_CH_STEREO      0x02

/* Reference packet sizes (octets = frames for classic aptX). 44.1 kHz: */
#define CODEC_APTX_PKT_SHORT      660
#define CODEC_APTX_PKT_LONG       672
#define CODEC_APTX_PKT_PATTERN    8    /* seven short, then one long */
/* 48 kHz: one size, 14 ms. 4 (L2CAP) + 672 fits one 2-DH5 packet (679). */
#define CODEC_APTX_PKT_48K        672

bool codec_aptx_is_aptx(const esp_a2d_mcc_t *mcc);

/* --- aptX HD --------------------------------------------------------------- */

#if CODEC_APTX_HD_ENABLED
/*
 * Same value octet layout as classic aptX, followed by four reserved octets
 * that are zero in every capability and configuration.
 */
#define CODEC_APTX_HD_VENDOR_ID   { 0xD7, 0x00, 0x00, 0x00 }
#define CODEC_APTX_HD_CODEC_ID    { 0x24, 0x00 }
#define CODEC_APTX_HD_VALUE_LEN   5

_Static_assert(CONFIG_BT_A2DP_CODEC_VENDOR_VALUE_LEN_MAX >= CODEC_APTX_HD_VALUE_LEN,
               "aptX HD needs CONFIG_BT_A2DP_CODEC_VENDOR_VALUE_LEN_MAX >= 5");

/*
 * Packet size at either rate: 110 codewords, 660 octets, 440 PCM frames. With
 * the 4-octet L2CAP header and the 12-octet RTP header that is 676 octets,
 * the largest whole-codeword packet that fits one 2-DH5 baseband packet
 * (679 octets).
 */
#define CODEC_APTX_HD_PKT         660

/* Identity only (vendor ID, codec ID, a storable value length). */
bool codec_aptx_hd_is_aptx_hd(const esp_a2d_mcc_t *mcc);
#endif

/* --- SBC ------------------------------------------------------------------- */

#define CODEC_SBC_MIN_BITPOOL      2
#define CODEC_SBC_MAX_BITPOOL      53
#define CODEC_SBC_MAX_FRAMES_PKT   15   /* 4-bit frame count in the payload header */

typedef struct {
    uint8_t  ch_mode;        /* one ESP_A2D_SBC_CIE_CH_MODE_* bit */
    uint8_t  channels;       /* 1 or 2 */
    uint8_t  blocks;         /* 4, 8, 12, 16 */
    uint8_t  subbands;       /* 4, 8 */
    uint8_t  loudness;       /* 1: loudness allocation, 0: SNR */
    uint8_t  bitpool;
    uint16_t frame_len;      /* octets per SBC frame */
    uint16_t frame_samples;  /* PCM frames per SBC frame (blocks * subbands) */
    uint32_t rate_hz;        /* 44100 or 48000 */
} codec_sbc_params_t;

/*
 * Parameters for a negotiated SBC configuration: every field single-valued,
 * 44.1 or 48 kHz, not mono. Bitpool: min(53, max_bitpool), and not below
 * min_bitpool. ESP_ERR_NOT_SUPPORTED otherwise.
 */
esp_err_t codec_sbc_params_from_cie(const esp_a2d_cie_sbc_t *cie, codec_sbc_params_t *p);

/* SBC frame length in octets (A2DP specification, section 12.9). */
uint16_t codec_sbc_frame_len(uint8_t ch_mode, uint8_t blocks, uint8_t subbands, uint8_t bitpool);

/*
 * SBC encoder library binding. Firmware: codec_sbc_esp.c (esp_audio_codec).
 * Host tests: a stub, because esp_audio_codec ships only target binaries.
 *
 * codec_sbc_lib_encode() encodes n_frames whole SBC frames from
 * n_frames * frame_samples PCM frames and returns the octets written, which
 * must be n_frames * frame_len, or -1.
 */
esp_err_t codec_sbc_lib_open(const codec_sbc_params_t *p, void **lib);
int codec_sbc_lib_encode(void *lib, const codec_sbc_params_t *p, const int16_t *pcm,
                         uint32_t n_frames, uint8_t *out, size_t out_cap);
void codec_sbc_lib_reset(void *lib);
void codec_sbc_lib_close(void *lib);

#endif /* CODEC_PRIV_H */
