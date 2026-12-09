/*
 * Back-end lookup and the generic packet pacer.
 */

#include <stdint.h>
#include <string.h>

#include "codec_priv.h"

const codec_ops_t *codec_for_mcc(const esp_a2d_mcc_t *mcc)
{
    if (mcc == NULL) {
        return NULL;
    }
    if (mcc->type == ESP_A2D_MCT_SBC) {
        return &codec_sbc_ops;
    }
    if (codec_aptx_is_aptx(mcc)) {
        return &codec_aptx_ops;
    }
#if CODEC_APTX_HD_ENABLED
    if (codec_aptx_hd_is_aptx_hd(mcc)) {
        return &codec_aptx_hd_ops;
    }
#endif
    return NULL;
}

uint32_t codec_plan_next(codec_plan_t *plan, uint32_t *deadline_inc_us)
{
    uint32_t frames = plan->pattern[plan->pos];

    if (++plan->pos >= plan->len) {
        plan->pos = 0;
    }

    /*
     * Time covered by `frames` at rate_hz, in microseconds, with the
     * fractional part carried to the next packet: the running sum of the
     * increments never drifts from frames_sent / rate_hz.
     */
    uint64_t num = (uint64_t)frames * 1000000u + plan->us_rem;
    *deadline_inc_us = (uint32_t)(num / plan->rate_hz);
    plan->us_rem = (uint32_t)(num % plan->rate_hz);
    return frames;
}

void codec_plan_restart(codec_plan_t *plan)
{
    plan->pos = 0;
    plan->us_rem = 0;
}

uint32_t codec_cfg_rate(const esp_a2d_mcc_t *cfg)
{
    if (cfg == NULL) {
        return 0;
    }
    if (cfg->type == ESP_A2D_MCT_SBC) {
        switch (cfg->cie.sbc_info.samp_freq) {
        case ESP_A2D_SBC_CIE_SF_44K: return CODEC_RATE_44K;
        case ESP_A2D_SBC_CIE_SF_48K: return CODEC_RATE_48K;
        default: return 0;
        }
    }
    bool aptx = codec_aptx_is_aptx(cfg);
#if CODEC_APTX_HD_ENABLED
    aptx = aptx || codec_aptx_hd_is_aptx_hd(cfg);
#endif
    if (!aptx) {
        return 0;
    }
    switch (cfg->cie.vendor_info.value[0] & CODEC_APTX_SF_MASK) {
    case CODEC_APTX_SF_44100: return CODEC_RATE_44K;
    case CODEC_APTX_SF_48000: return CODEC_RATE_48K;
    default: return 0;
    }
}

void codec_pcm_s24_to_s16(void *buf, size_t samples)
{
    /* Front to back: sample i is written at byte 2i after it was read from 4i. */
    const int32_t *in = (const int32_t *)buf;
    int16_t *out = (int16_t *)buf;
    for (size_t i = 0; i < samples; i++) {
        int32_t v = (in[i] + 128) >> 8;
        out[i] = (int16_t)(v > INT16_MAX ? INT16_MAX : v);
    }
}
